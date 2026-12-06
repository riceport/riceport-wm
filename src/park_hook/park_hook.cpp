#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>

#ifdef QS_PARK_HAS_MINHOOK
#include <MinHook.h>
#endif

#include "game_rules.hpp"
#include "park_rules.hpp"

constexpr int MAX_EXCLUDED = 64;
constexpr int MAX_NAME = 64;

#pragma section(".qsshared", read, write, shared)
__declspec(allocate(".qsshared")) volatile LONG gEnabled = 0;                      // NOLINT
__declspec(allocate(".qsshared")) volatile DWORD gShellPid = 0;                    // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gShutdown = 0;                   // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gShutdownEpoch = 0;              // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gExcludedCount = 0;                // NOLINT
__declspec(allocate(".qsshared")) wchar_t gExcluded[MAX_EXCLUDED][MAX_NAME] = {}; // NOLINT
__declspec(allocate(".qsshared")) volatile LONG64 gMenuSink = 0;                   // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gMenuSinkPid = 0;                  // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gMenuTrace = 0;                    // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gMenuTracePid = 0;                 // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gMenuTraceTick = 0;                // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gMenuWantPid = 0;                  // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gMenuWantTick = 0;                 // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gMenuSeq = 0;                      // NOLINT
__declspec(allocate(".qsshared")) volatile LONG64 gMenuOwner = 0;                  // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gMenuThread = 0;                   // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gMenuAnswerSeq = 0;                // NOLINT
__declspec(allocate(".qsshared")) volatile LONG64 gMenuAnswerMenu = 0;             // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gMenuAnswerPos = 0;                // NOLINT
__declspec(allocate(".qsshared")) volatile LONG gMenuAnswerId = 0;                 // NOLINT

namespace {

constexpr const wchar_t* PROP_PARKED = L"qs.parked";
constexpr const wchar_t* PROP_X = L"qs.px";
constexpr const wchar_t* PROP_Y = L"qs.py";
constexpr const wchar_t* PROP_SET = L"qs.pset";
constexpr DWORD GIVE_UP_MS = 5000;

enum class Here : LONG { Unknown, Active, Inert };
volatile LONG gHere = static_cast<LONG>(Here::Unknown); // NOLINT

#ifdef QS_PARK_HAS_MINHOOK
constexpr const wchar_t* PROP_TILED = L"qs.nomin";

using SetWindowPosFn = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
using MoveWindowFn = BOOL(WINAPI*)(HWND, int, int, int, int, BOOL);
using SetWindowPlacementFn = BOOL(WINAPI*)(HWND, const WINDOWPLACEMENT*);
using DeferWindowPosFn = HDWP(WINAPI*)(HDWP, HWND, HWND, int, int, int, int, UINT);

SetWindowPosFn gSetWindowPos = nullptr;             // NOLINT
MoveWindowFn gMoveWindow = nullptr;                 // NOLINT
SetWindowPlacementFn gSetWindowPlacement = nullptr; // NOLINT
DeferWindowPosFn gDeferWindowPos = nullptr;         // NOLINT
#endif
thread_local bool gOwnCall = false;                 // NOLINT

bool excludedByUser(const wchar_t* name) {
	const auto count = InterlockedCompareExchange(&gExcludedCount, 0, 0);
	for (LONG i = 0; i < count && i < MAX_EXCLUDED; i++) {
		if (_wcsicmp(gExcluded[i], name) == 0) return true;
	}
	return false;
}

bool riceportProgram(const wchar_t* path, DWORD length) {
	HMODULE self = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                        reinterpret_cast<LPCWSTR>(&riceportProgram), &self)) { // NOLINT
		return false;
	}
	wchar_t own[MAX_PATH * 2] {};
	const auto ownLength = GetModuleFileNameW(self, own, static_cast<DWORD>(std::size(own)));
	const wchar_t* slash = std::wcsrchr(own, L'\\');
	if (ownLength == 0 || slash == nullptr) return false;
	auto directory = static_cast<size_t>(slash - own + 1);
	if (directory > 6 && own[directory - 6] == L'\\' && _wcsnicmp(own + directory - 5, L"park\\", 5) == 0) directory -= 5;
	return length > directory && _wcsnicmp(path, own, directory) == 0 && std::wcschr(path + directory, L'\\') == nullptr;
}

bool inertHere() {
	auto here = static_cast<Here>(InterlockedCompareExchange(&gHere, 0, 0));
	if (here == Here::Unknown) {
		wchar_t path[MAX_PATH * 2] {};
		const auto length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
		const auto inert = GetCurrentProcessId() == gShellPid || length == 0 || riceportProgram(path, length)
		                || qs::windows::games::inGameLibrary(path)
		                || excludedByUser(qs::windows::games::fileName(path))
		                || qs::windows::games::knownToGameBar(path);
		here = inert ? Here::Inert : Here::Active;
		InterlockedExchange(&gHere, static_cast<LONG>(here));
	}
	return here == Here::Inert;
}

#ifdef QS_PARK_HAS_MINHOOK
bool tiled(HWND hwnd) {
	return !gOwnCall && hwnd != nullptr && GetPropW(hwnd, PROP_TILED) != nullptr && GetAncestor(hwnd, GA_ROOT) == hwnd
	    && IsIconic(hwnd) == FALSE && IsZoomed(hwnd) == FALSE;
}

bool coversMonitor(HWND hwnd, const RECT& rect) {
	MONITORINFO info {.cbSize = sizeof(MONITORINFO)};
	if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info)) return false;
	const auto& monitor = info.rcMonitor;
	return rect.left <= monitor.left && rect.top <= monitor.top && rect.right >= monitor.right
	    && rect.bottom >= monitor.bottom;
}

bool locked(HWND hwnd, int x, int y, int cx, int cy, UINT flags) {
	if ((flags & SWP_NOMOVE) != 0 && (flags & SWP_NOSIZE) != 0) return false;
	if (!tiled(hwnd)) return false;

	RECT current {};
	if (!GetWindowRect(hwnd, &current)) return false;
	if (coversMonitor(hwnd, current)) return false;

	auto wanted = current;
	if ((flags & SWP_NOMOVE) == 0) OffsetRect(&wanted, x - current.left, y - current.top);
	if ((flags & SWP_NOSIZE) == 0) {
		wanted.right = wanted.left + cx;
		wanted.bottom = wanted.top + cy;
	}
	return !coversMonitor(hwnd, wanted);
}

BOOL WINAPI hookSetWindowPos(HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags) {
	if (locked(hwnd, x, y, cx, cy, flags)) flags |= SWP_NOMOVE | SWP_NOSIZE;
	return gSetWindowPos(hwnd, after, x, y, cx, cy, flags);
}

BOOL WINAPI hookMoveWindow(HWND hwnd, int x, int y, int cx, int cy, BOOL repaint) {
	if (locked(hwnd, x, y, cx, cy, 0)) {
		if (repaint != FALSE) RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
		return TRUE;
	}
	return gMoveWindow(hwnd, x, y, cx, cy, repaint);
}

BOOL WINAPI hookSetWindowPlacement(HWND hwnd, const WINDOWPLACEMENT* placement) {
	if (placement == nullptr || placement->length != sizeof(WINDOWPLACEMENT) || !tiled(hwnd)) {
		return gSetWindowPlacement(hwnd, placement);
	}
	WINDOWPLACEMENT current {.length = sizeof(WINDOWPLACEMENT)};
	if (!GetWindowPlacement(hwnd, &current)) return gSetWindowPlacement(hwnd, placement);
	auto adjusted = *placement;
	adjusted.rcNormalPosition = current.rcNormalPosition;
	return gSetWindowPlacement(hwnd, &adjusted);
}

HDWP WINAPI hookDeferWindowPos(HDWP batch, HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags) {
	if (locked(hwnd, x, y, cx, cy, flags)) flags |= SWP_NOMOVE | SWP_NOSIZE;
	return gDeferWindowPos(batch, hwnd, after, x, y, cx, cy, flags);
}

using TrackPopupMenuFn = BOOL(WINAPI*)(HMENU, UINT, int, int, int, HWND, const RECT*);
using TrackPopupMenuExFn = BOOL(WINAPI*)(HMENU, UINT, int, int, HWND, LPTPMPARAMS);

TrackPopupMenuFn gTrackPopupMenu = nullptr;     // NOLINT
TrackPopupMenuExFn gTrackPopupMenuEx = nullptr; // NOLINT
constexpr DWORD MENU_WANT_MS = 2000;
constexpr DWORD MENU_POLL_MS = 250;
constexpr int MENU_INIT_DEPTH = 8;

bool menuWantedHere() {
	const auto pid = static_cast<DWORD>(InterlockedCompareExchange(&gMenuWantPid, 0, 0));
	if (pid == 0 || pid != GetCurrentProcessId()) return false;
	const auto at = static_cast<DWORD>(InterlockedCompareExchange(&gMenuWantTick, 0, 0));
	if (GetTickCount() - at > MENU_WANT_MS) return false;
	auto* sink = reinterpret_cast<HWND>(InterlockedCompareExchange64(&gMenuSink, 0, 0)); // NOLINT
	if (sink == nullptr || IsWindow(sink) == FALSE) return false;
	return static_cast<DWORD>(InterlockedCompareExchange(&gMenuWantPid, 0, static_cast<LONG>(pid))) == pid;
}

void initPopups(HWND owner, HMENU menu, UINT index, int depth) {
	if (depth > MENU_INIT_DEPTH || IsMenu(menu) == FALSE) return;
	SendMessageW(owner, WM_INITMENUPOPUP, reinterpret_cast<WPARAM>(menu), MAKELPARAM(index, FALSE)); // NOLINT
	const auto count = GetMenuItemCount(menu);
	for (int i = 0; i < count; i++) {
		auto* sub = GetSubMenu(menu, i);
		if (sub != nullptr) initPopups(owner, sub, static_cast<UINT>(i), depth + 1);
	}
}

void uninitPopups(HWND owner, HMENU menu, int depth) {
	if (depth > MENU_INIT_DEPTH || IsMenu(menu) == FALSE) return;
	const auto count = GetMenuItemCount(menu);
	for (int i = 0; i < count; i++) {
		auto* sub = GetSubMenu(menu, i);
		if (sub != nullptr) uninitPopups(owner, sub, depth + 1);
	}
	SendMessageW(owner, WM_UNINITMENUPOPUP, reinterpret_cast<WPARAM>(menu), 0); // NOLINT
}

void trace(const char* format, ...);

void noticeOwnMenu(HWND hwnd, const WINDOWPOS* pos) {
	if ((pos->flags & SWP_SHOWWINDOW) == 0 || IsWindowVisible(hwnd) != FALSE) return;
	if (static_cast<DWORD>(InterlockedCompareExchange(&gMenuTracePid, 0, 0)) != GetCurrentProcessId()) return;
	if (GetTickCount() - static_cast<DWORD>(InterlockedCompareExchange(&gMenuTraceTick, 0, 0)) > MENU_WANT_MS) return;
	const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
	if ((style & WS_CHILD) != 0 || (style & WS_POPUP) == 0 || (style & WS_CAPTION) == WS_CAPTION) return;
	auto* sink = reinterpret_cast<HWND>(InterlockedCompareExchange64(&gMenuSink, 0, 0)); // NOLINT
	if (sink == nullptr) return;
	if (static_cast<DWORD>(InterlockedCompareExchange(&gMenuTracePid, 0, static_cast<LONG>(GetCurrentProcessId())))
	    != GetCurrentProcessId())
	{
		return;
	}
	static const UINT ownMenuMessage = RegisterWindowMessageW(L"RiceportTrayMenuOwnWindow");
	trace("shows its own menu window %p", static_cast<void*>(hwnd));
	PostMessageW(sink, ownMenuMessage, static_cast<WPARAM>(GetCurrentProcessId()), 0);
}

struct MenuAnswer {
	HMENU menu = nullptr;
	int pos = -1;
	UINT id = 0;
};

void trace(const char* format, ...) {
	if (InterlockedCompareExchange(&gMenuTrace, 0, 0) == 0) return;
	char line[512] {};
	SYSTEMTIME now {};
	GetLocalTime(&now);
	auto used = std::snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d pid %lu tid %lu ", now.wHour, now.wMinute,
	                          now.wSecond, now.wMilliseconds, GetCurrentProcessId(), GetCurrentThreadId());
	if (used < 0) return;
	va_list args;
	va_start(args, format);
	auto more = std::vsnprintf(line + used, sizeof(line) - static_cast<size_t>(used) - 2, format, args);
	va_end(args);
	if (more < 0) return;
	auto length = std::strlen(line);
	line[length++] = '\n';
	wchar_t path[MAX_PATH] {};
	if (ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Riceport\\logs\\traymenu-dll.log", path, MAX_PATH) == 0) return;
	auto* file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
	                         FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) return;
	DWORD written = 0;
	WriteFile(file, line, static_cast<DWORD>(length), &written, nullptr);
	CloseHandle(file);
}

MenuAnswer waitForAnswer(LONG seq, UINT doneMessage) {
	auto* shell = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(InterlockedCompareExchange(&gMenuSinkPid, 0, 0)));
	MenuAnswer answer;
	for (;;) {
		if (InterlockedCompareExchange(&gMenuAnswerSeq, 0, 0) == seq) {
			answer.menu = reinterpret_cast<HMENU>(InterlockedCompareExchange64(&gMenuAnswerMenu, 0, 0)); // NOLINT
			answer.pos = static_cast<int>(InterlockedCompareExchange(&gMenuAnswerPos, 0, 0));
			answer.id = static_cast<UINT>(InterlockedCompareExchange(&gMenuAnswerId, 0, 0));
			break;
		}
		if (InterlockedCompareExchange(&gMenuSeq, 0, 0) != seq) break;
		if (InterlockedCompareExchange(&gShutdown, 0, 0) != 0) break;
		const DWORD handles = shell != nullptr ? 1 : 0;
		const auto woke = MsgWaitForMultipleObjectsEx(handles, &shell, MENU_POLL_MS, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
		if (shell != nullptr && woke == WAIT_OBJECT_0) break;
		MSG msg {};
		auto quit = false;
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
			if (msg.message == doneMessage && msg.hwnd == nullptr) continue;
			if (msg.message == WM_QUIT) {
				PostQuitMessage(static_cast<int>(msg.wParam));
				quit = true;
				break;
			}
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		if (quit) break;
	}
	if (shell != nullptr) CloseHandle(shell);
	return answer;
}

BOOL handOverMenu(HMENU menu, UINT flags, HWND owner) {
	static const UINT reportMessage = RegisterWindowMessageW(L"RiceportTrayMenuReport");
	static const UINT doneMessage = RegisterWindowMessageW(L"RiceportTrayMenuDone");
	auto* sink = reinterpret_cast<HWND>(InterlockedCompareExchange64(&gMenuSink, 0, 0)); // NOLINT

	SendMessageW(owner, WM_ENTERMENULOOP, TRUE, 0);
	SendMessageW(owner, WM_INITMENU, reinterpret_cast<WPARAM>(menu), 0); // NOLINT
	initPopups(owner, menu, 0, 0);

	const auto seq = InterlockedIncrement(&gMenuSeq);
	InterlockedExchange64(&gMenuOwner, reinterpret_cast<LONG64>(owner)); // NOLINT
	InterlockedExchange(&gMenuThread, static_cast<LONG>(GetCurrentThreadId()));
	PostMessageW(sink, reportMessage, static_cast<WPARAM>(seq), reinterpret_cast<LPARAM>(menu)); // NOLINT

	trace("handed over menu %p of %p flags %#x as seq %ld", static_cast<void*>(menu), static_cast<void*>(owner), flags, seq);
	const auto answer = waitForAnswer(seq, doneMessage);
	trace("seq %ld answered id %u pos %d", seq, answer.id, answer.pos);

	uninitPopups(owner, menu, 0);
	SendMessageW(owner, WM_MENUSELECT, MAKEWPARAM(0, 0xFFFF), 0);
	SendMessageW(owner, WM_EXITMENULOOP, TRUE, 0);

	if ((flags & TPM_RETURNCMD) != 0) return static_cast<BOOL>(answer.id);
	if (answer.id != 0 && (flags & TPM_NONOTIFY) == 0) {
		MENUINFO info {.cbSize = sizeof(MENUINFO), .fMask = MIM_STYLE};
		auto* chosen = answer.menu != nullptr ? answer.menu : menu;
		if (GetMenuInfo(chosen, &info) != FALSE && (info.dwStyle & MNS_NOTIFYBYPOS) != 0 && answer.pos >= 0) {
			PostMessageW(owner, WM_MENUCOMMAND, static_cast<WPARAM>(answer.pos), reinterpret_cast<LPARAM>(chosen)); // NOLINT
		} else {
			PostMessageW(owner, WM_COMMAND, MAKEWPARAM(answer.id, 0), 0);
		}
	}
	return TRUE;
}

BOOL WINAPI hookTrackPopupMenu(HMENU menu, UINT flags, int x, int y, int reserved, HWND owner, const RECT* rect) {
	if (static_cast<DWORD>(InterlockedCompareExchange(&gMenuWantPid, 0, 0)) == GetCurrentProcessId()) {
		trace("TrackPopupMenu menu %p owner %p flags %#x", static_cast<void*>(menu), static_cast<void*>(owner), flags);
	}
	if (owner == nullptr || IsMenu(menu) == FALSE || !menuWantedHere()) {
		return gTrackPopupMenu(menu, flags, x, y, reserved, owner, rect);
	}
	return handOverMenu(menu, flags, owner);
}

BOOL WINAPI hookTrackPopupMenuEx(HMENU menu, UINT flags, int x, int y, HWND owner, LPTPMPARAMS params) {
	if (static_cast<DWORD>(InterlockedCompareExchange(&gMenuWantPid, 0, 0)) == GetCurrentProcessId()) {
		trace("TrackPopupMenuEx menu %p owner %p flags %#x", static_cast<void*>(menu), static_cast<void*>(owner), flags);
	}
	if (owner == nullptr || IsMenu(menu) == FALSE || !menuWantedHere()) {
		return gTrackPopupMenuEx(menu, flags, x, y, owner, params);
	}
	return handOverMenu(menu, flags, owner);
}

DWORD WINAPI superviseHooks(void* parameter) {
	auto* self = static_cast<HMODULE>(parameter);
	const DWORD shellPid = gShellPid;
	const LONG generation = InterlockedCompareExchange(&gShutdownEpoch, 0, 0);
	auto* shell = OpenProcess(SYNCHRONIZE, FALSE, shellPid);
	for (;;) {
		if (InterlockedCompareExchange(&gShutdown, 0, 0) != 0) break;
		if (InterlockedCompareExchange(&gShutdownEpoch, 0, 0) != generation) break;
		if (shell != nullptr) {
			if (WaitForSingleObject(shell, 100) != WAIT_TIMEOUT) break;
		} else {
			auto* probe = OpenProcess(SYNCHRONIZE, FALSE, shellPid);
			if (probe == nullptr) break;
			shell = probe;
		}
	}
	if (shell != nullptr) CloseHandle(shell);
	InterlockedExchange(&gHere, static_cast<LONG>(Here::Inert));
	MH_DisableHook(MH_ALL_HOOKS);
	MH_Uninitialize();
	FreeLibraryAndExitThread(self, 0);
}

template <typename Fn>
void hookApi(const char* name, Fn detour, Fn* original) {
	if (MH_CreateHookApi(L"user32", name, reinterpret_cast<LPVOID>(detour), reinterpret_cast<LPVOID*>(original)) // NOLINT
	    == MH_OK)
	{
		MH_EnableHook(reinterpret_cast<LPVOID>(GetProcAddress(GetModuleHandleW(L"user32"), name))); // NOLINT
	}
}

void hookHere() {
	static volatile LONG started = 0;
	if (InterlockedExchange(&started, 1) != 0) return;
	if (InterlockedCompareExchange(&gShutdown, 0, 0) != 0) return;
	HMODULE self = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
	                        reinterpret_cast<LPCWSTR>(&hookSetWindowPos), &self)) return; // NOLINT
	if (MH_Initialize() != MH_OK) { FreeLibrary(self); return; }
	hookApi("SetWindowPos", &hookSetWindowPos, &gSetWindowPos);
	hookApi("MoveWindow", &hookMoveWindow, &gMoveWindow);
	hookApi("SetWindowPlacement", &hookSetWindowPlacement, &gSetWindowPlacement);
	hookApi("DeferWindowPos", &hookDeferWindowPos, &gDeferWindowPos);
	hookApi("TrackPopupMenu", &hookTrackPopupMenu, &gTrackPopupMenu);
	hookApi("TrackPopupMenuEx", &hookTrackPopupMenuEx, &gTrackPopupMenuEx);
	trace("hooks in place, TrackPopupMenu %s, TrackPopupMenuEx %s", gTrackPopupMenu != nullptr ? "taken" : "missed",
	      gTrackPopupMenuEx != nullptr ? "taken" : "missed");
	auto* worker = CreateThread(nullptr, 0, &superviseHooks, self, 0, nullptr);
	if (worker == nullptr) { MH_DisableHook(MH_ALL_HOOKS); MH_Uninitialize(); FreeLibrary(self); return; }
	CloseHandle(worker);
}

#endif

int parkedTop() { return GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN) + 100; }

bool qualifies(HWND hwnd) { return qs::windows::parking::parkable(hwnd); }

void remember(HWND hwnd, int x, int y) {
	SetPropW(hwnd, PROP_X, reinterpret_cast<HANDLE>(static_cast<INT_PTR>(x))); // NOLINT
	SetPropW(hwnd, PROP_Y, reinterpret_cast<HANDLE>(static_cast<INT_PTR>(y))); // NOLINT
	SetPropW(hwnd, PROP_SET, reinterpret_cast<HANDLE>(1));                      // NOLINT
}

void forget(HWND hwnd) {
	RemovePropW(hwnd, PROP_PARKED);
	RemovePropW(hwnd, PROP_X);
	RemovePropW(hwnd, PROP_Y);
	RemovePropW(hwnd, PROP_SET);
}

void park(HWND hwnd, int x) {
	gOwnCall = true;
	SetWindowPos(hwnd, nullptr, x, parkedTop(), 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
	gOwnCall = false;
}

bool givenUp(HWND hwnd, ULONG_PTR parkedAt) {
	if (GetTickCount() - static_cast<DWORD>(parkedAt) <= GIVE_UP_MS) return false;
	forget(hwnd);
	return true;
}

void onPosChanging(HWND hwnd, const WINDOWPOS* pos) {
	if ((pos->flags & SWP_SHOWWINDOW) == 0 || IsWindowVisible(hwnd)) return;
	if (GetPropW(hwnd, PROP_PARKED) != nullptr || !qualifies(hwnd)) return;

	RECT rect {};
	GetWindowRect(hwnd, &rect);
	auto x = (pos->flags & SWP_NOMOVE) == 0 ? pos->x : rect.left;
	auto y = (pos->flags & SWP_NOMOVE) == 0 ? pos->y : rect.top;
	SetPropW(hwnd, PROP_PARKED, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(GetTickCount() | 1))); // NOLINT
	if (y < parkedTop() - 50) remember(hwnd, x, y);
	park(hwnd, x);
}

void onPosChanged(HWND hwnd, const WINDOWPOS* pos) {
	if ((pos->flags & SWP_NOMOVE) != 0) return;
	auto parkedAt = reinterpret_cast<ULONG_PTR>(GetPropW(hwnd, PROP_PARKED)); // NOLINT
	if (parkedAt == 0 || givenUp(hwnd, parkedAt)) return;
	if (pos->y >= parkedTop() - 50) return;
	remember(hwnd, pos->x, pos->y);
	park(hwnd, pos->x);
}

} // namespace

extern "C" {

__declspec(dllexport) LRESULT CALLBACK qsParkCallWndProc(int code, WPARAM wParam, LPARAM lParam) {
	if (code == HC_ACTION && InterlockedCompareExchange(&gShutdown, 0, 0) == 0 && !inertHere()) {
#ifdef QS_PARK_HAS_MINHOOK
		hookHere();
#endif
		const auto* cwp = reinterpret_cast<const CWPSTRUCT*>(lParam); // NOLINT
#ifdef QS_PARK_HAS_MINHOOK
		if (InterlockedCompareExchange(&gMenuTrace, 0, 0) != 0
		    && static_cast<DWORD>(InterlockedCompareExchange(&gMenuTracePid, 0, 0)) == GetCurrentProcessId()
		    && GetTickCount() - static_cast<DWORD>(InterlockedCompareExchange(&gMenuTraceTick, 0, 0)) < 2000)
		{
			trace("message %#x to %p wParam %#llx lParam %#llx", cwp->message, static_cast<void*>(cwp->hwnd),
			      static_cast<unsigned long long>(cwp->wParam), static_cast<unsigned long long>(cwp->lParam));
		}
#endif
#ifdef QS_PARK_HAS_MINHOOK
		if (cwp->message == WM_WINDOWPOSCHANGING && cwp->lParam != 0) noticeOwnMenu(cwp->hwnd, reinterpret_cast<const WINDOWPOS*>(cwp->lParam)); // NOLINT
#endif
		if (gEnabled != 0 && cwp->lParam != 0) {
			const auto* pos = reinterpret_cast<const WINDOWPOS*>(cwp->lParam); // NOLINT
			if (cwp->message == WM_WINDOWPOSCHANGING) onPosChanging(cwp->hwnd, pos);
			else if (cwp->message == WM_WINDOWPOSCHANGED) onPosChanged(cwp->hwnd, pos);
		}
	}
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

__declspec(dllexport) void qsParkSetEnabled(BOOL enabled, DWORD shellPid) {
	gShellPid = shellPid;
	if (shellPid != 0) InterlockedExchange(&gShutdown, 0);
	InterlockedExchange(&gEnabled, enabled != FALSE ? 1 : 0);
}

__declspec(dllexport) void qsParkShutdown() {
	InterlockedExchange(&gEnabled, 0);
	InterlockedExchange(&gShutdown, 1);
	InterlockedIncrement(&gShutdownEpoch);
}

__declspec(dllexport) void qsTrayMenuSetTrace(BOOL enabled) { InterlockedExchange(&gMenuTrace, enabled != FALSE ? 1 : 0); }

__declspec(dllexport) void qsTrayMenuSetSink(HWND sink) {
	InterlockedExchange(&gMenuSinkPid, sink != nullptr ? static_cast<LONG>(GetCurrentProcessId()) : 0);
	InterlockedExchange64(&gMenuSink, reinterpret_cast<LONG64>(sink)); // NOLINT
}

__declspec(dllexport) void qsTrayMenuWant(DWORD pid) {
	InterlockedExchange(&gMenuTraceTick, static_cast<LONG>(GetTickCount()));
	InterlockedExchange(&gMenuTracePid, static_cast<LONG>(pid));
	InterlockedExchange(&gMenuWantTick, static_cast<LONG>(GetTickCount()));
	InterlockedExchange(&gMenuWantPid, static_cast<LONG>(pid));
}

__declspec(dllexport) BOOL qsTrayMenuActive(LONG seq, HWND* owner, DWORD* thread) {
	if (InterlockedCompareExchange(&gMenuSeq, 0, 0) != seq) return FALSE;
	if (owner != nullptr) *owner = reinterpret_cast<HWND>(InterlockedCompareExchange64(&gMenuOwner, 0, 0)); // NOLINT
	if (thread != nullptr) *thread = static_cast<DWORD>(InterlockedCompareExchange(&gMenuThread, 0, 0));
	return TRUE;
}

__declspec(dllexport) void qsTrayMenuAnswer(LONG seq, HMENU menu, int pos, UINT id) {
	InterlockedExchange64(&gMenuAnswerMenu, reinterpret_cast<LONG64>(menu)); // NOLINT
	InterlockedExchange(&gMenuAnswerPos, pos);
	InterlockedExchange(&gMenuAnswerId, static_cast<LONG>(id));
	InterlockedExchange(&gMenuAnswerSeq, seq);
	const auto thread = static_cast<DWORD>(InterlockedCompareExchange(&gMenuThread, 0, 0));
	if (thread != 0 && InterlockedCompareExchange(&gMenuSeq, 0, 0) == seq) {
		static const UINT doneMessage = RegisterWindowMessageW(L"RiceportTrayMenuDone");
		PostThreadMessageW(thread, doneMessage, static_cast<WPARAM>(seq), 0);
	}
}

__declspec(dllexport) void qsParkSetExcluded(const wchar_t* const* names, int count) {
	InterlockedExchange(&gExcludedCount, 0);
	auto stored = 0;
	for (auto i = 0; i < count && stored < MAX_EXCLUDED; i++) {
		if (names[i] == nullptr || std::wcslen(names[i]) >= MAX_NAME) continue;
		wcscpy_s(gExcluded[stored], MAX_NAME, names[i]);
		stored++;
	}
	InterlockedExchange(&gExcludedCount, stored);
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE /*instance*/, DWORD /*reason*/, LPVOID /*reserved*/) { return TRUE; }
