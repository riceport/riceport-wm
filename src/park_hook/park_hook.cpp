#include <windows.h>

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
using DefWindowProcFn = LRESULT(WINAPI*)(HWND, UINT, WPARAM, LPARAM);

SetWindowPosFn gSetWindowPos = nullptr;             // NOLINT
MoveWindowFn gMoveWindow = nullptr;                 // NOLINT
SetWindowPlacementFn gSetWindowPlacement = nullptr; // NOLINT
DeferWindowPosFn gDeferWindowPos = nullptr;         // NOLINT
DefWindowProcFn gDefWindowProcW = nullptr;          // NOLINT
DefWindowProcFn gDefWindowProcA = nullptr;          // NOLINT
DefWindowProcFn gDefDlgProcW = nullptr;             // NOLINT
DefWindowProcFn gDefDlgProcA = nullptr;             // NOLINT
constexpr const wchar_t* PROP_NO_TITLE = L"qs.notitle";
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

bool untitled(HWND hwnd) {
	if (GetPropW(hwnd, PROP_NO_TITLE) == nullptr) return false;
	const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
	return (style & WS_CAPTION) == WS_CAPTION && (style & WS_CHILD) == 0 && GetMenu(hwnd) == nullptr;
}

int maximizedInset(HWND hwnd) {
	const auto dpi = GetDpiForWindow(hwnd);
	if ((GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_THICKFRAME) == 0) return GetSystemMetricsForDpi(SM_CYFIXEDFRAME, dpi);
	return GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}

LRESULT dropTitle(DefWindowProcFn original, HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	auto* rect = wParam != FALSE ? &reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam)->rgrc[0] // NOLINT
	                             : reinterpret_cast<RECT*>(lParam);                         // NOLINT
	const auto top = rect->top;
	const auto result = original(hwnd, message, wParam, lParam);
	rect->top = top + (IsZoomed(hwnd) != FALSE ? maximizedInset(hwnd) : 0);
	return result;
}

LRESULT WINAPI hookDefWindowProcW(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	if (message == WM_NCCALCSIZE && lParam != 0 && untitled(hwnd)) {
		return dropTitle(gDefWindowProcW, hwnd, message, wParam, lParam);
	}
	return gDefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT WINAPI hookDefWindowProcA(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	if (message == WM_NCCALCSIZE && lParam != 0 && untitled(hwnd)) {
		return dropTitle(gDefWindowProcA, hwnd, message, wParam, lParam);
	}
	return gDefWindowProcA(hwnd, message, wParam, lParam);
}

LRESULT WINAPI hookDefDlgProcW(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	if (message == WM_NCCALCSIZE && lParam != 0 && untitled(hwnd)) {
		return dropTitle(gDefDlgProcW, hwnd, message, wParam, lParam);
	}
	return gDefDlgProcW(hwnd, message, wParam, lParam);
}

LRESULT WINAPI hookDefDlgProcA(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	if (message == WM_NCCALCSIZE && lParam != 0 && untitled(hwnd)) {
		return dropTitle(gDefDlgProcA, hwnd, message, wParam, lParam);
	}
	return gDefDlgProcA(hwnd, message, wParam, lParam);
}

BOOL CALLBACK restoreTitle(HWND hwnd, LPARAM process) {
	DWORD owner = 0;
	GetWindowThreadProcessId(hwnd, &owner);
	if (owner == static_cast<DWORD>(process) && GetPropW(hwnd, PROP_NO_TITLE) != nullptr) {
		SetWindowPos(
		    hwnd, nullptr, 0, 0, 0, 0,
		    SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED
		        | SWP_ASYNCWINDOWPOS
		);
	}
	return TRUE;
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
	EnumWindows(&restoreTitle, static_cast<LPARAM>(GetCurrentProcessId()));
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
	hookApi("DefWindowProcW", &hookDefWindowProcW, &gDefWindowProcW);
	hookApi("DefWindowProcA", &hookDefWindowProcA, &gDefWindowProcA);
	hookApi("DefDlgProcW", &hookDefDlgProcW, &gDefDlgProcW);
	hookApi("DefDlgProcA", &hookDefDlgProcA, &gDefDlgProcA);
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
