#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <windows.h>
#include <dwmapi.h>
#include <objbase.h>
#include <sddl.h>

#include "protocol.hpp"
#include "../title_style.hpp"

namespace {

using qs::windows::elevated::Op;
using qs::windows::elevated::Reply;
using qs::windows::elevated::Request;

struct Handle {
	HANDLE h = nullptr;
	Handle() = default;
	explicit Handle(HANDLE handle): h(handle) {}
	~Handle() {
		if (this->h != nullptr && this->h != INVALID_HANDLE_VALUE) CloseHandle(this->h);
	}
	Handle(const Handle&) = delete;
	Handle& operator=(const Handle&) = delete;
};

std::vector<BYTE> tokenUser(HANDLE token) {
	DWORD size = 0;
	GetTokenInformation(token, TokenUser, nullptr, 0, &size);
	std::vector<BYTE> buffer(size);
	if (size == 0 || !GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) return {};
	return buffer;
}

PSID sidOf(std::vector<BYTE>& user) {
	return user.empty() ? nullptr : reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
}

bool selfElevated() {
	Handle token;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.h)) return false;
	TOKEN_ELEVATION elevation {};
	DWORD size = 0;
	return GetTokenInformation(token.h, TokenElevation, &elevation, sizeof(elevation), &size)
	    && elevation.TokenIsElevated != 0;
}

std::vector<BYTE> gUser;
DWORD gSession = 0;

DWORD sessionOf(DWORD pid) {
	DWORD session = MAXDWORD;
	if (!ProcessIdToSessionId(pid, &session)) return MAXDWORD;
	return session;
}

bool sameUser(DWORD pid) {
	if (pid == 0 || sessionOf(pid) != gSession) return false;
	Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
	if (process.h == nullptr) return false;
	Handle token;
	if (!OpenProcessToken(process.h, TOKEN_QUERY, &token.h)) return false;
	auto user = tokenUser(token.h);
	auto* sid = sidOf(user);
	return sid != nullptr && EqualSid(sid, sidOf(gUser)) != FALSE;
}

bool launchDwmClip(bool enabled, DWORD owner) {
	wchar_t self[MAX_PATH] {};
	const auto length = GetModuleFileNameW(nullptr, self, MAX_PATH);
	if (length == 0 || length >= MAX_PATH) return false;
	std::wstring path(self, length);
	path = path.substr(0, path.find_last_of(L'\\') + 1) + L"qs-dwm-clip-host.exe";
	if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
	std::wstring command = L"\"" + path + (enabled ? L"\" --start " + std::to_wstring(owner)
	                                                      : L"\" --stop");
	STARTUPINFOW startup {};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process {};
	if (!CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE,
	                    CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) return false;
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return true;
}

bool validTarget(HWND hwnd) {
	if (hwnd == nullptr || !IsWindow(hwnd)) return false;
	if (GetAncestor(hwnd, GA_ROOT) != hwnd) return false;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid == 0 || pid == GetCurrentProcessId()) return false;
	return sessionOf(pid) == gSession;
}

bool validAfter(HWND after) {
	if (after == HWND_TOP || after == HWND_BOTTOM || after == HWND_TOPMOST || after == HWND_NOTOPMOST) return true;
	return IsWindow(after) && GetAncestor(after, GA_ROOT) == after;
}

using AccessorWindowFn = int (*)(HWND);
using AccessorMoveFn = int (*)(HWND, int);

struct Accessor {
	HMODULE module = nullptr;
	AccessorWindowFn pin = nullptr;
	AccessorWindowFn unpin = nullptr;
	AccessorMoveFn move = nullptr;
};

Accessor& accessor() {
	static Accessor instance = [] {
		Accessor a;
		wchar_t path[MAX_PATH] {};
		auto length = GetModuleFileNameW(nullptr, path, MAX_PATH);
		if (length == 0 || length >= MAX_PATH) return a;
		std::wstring dll(path, length);
		dll = dll.substr(0, dll.find_last_of(L'\\') + 1) + L"VirtualDesktopAccessor.dll";
		a.module = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (a.module == nullptr) return a;
		a.pin = reinterpret_cast<AccessorWindowFn>(GetProcAddress(a.module, "PinWindow")); // NOLINT
		a.unpin = reinterpret_cast<AccessorWindowFn>(GetProcAddress(a.module, "UnPinWindow")); // NOLINT
		a.move = reinterpret_cast<AccessorMoveFn>(GetProcAddress(a.module, "MoveWindowToDesktopNumber")); // NOLINT
		return a;
	}();
	return instance;
}

int guardedWindowCall(AccessorWindowFn fn, HWND hwnd) {
	__try {
		return fn(hwnd);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return -1;
	}
}

int guardedMoveCall(AccessorMoveFn fn, HWND hwnd, int index) {
	__try {
		return fn(hwnd, index);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return -1;
	}
}

INPUT markedKey(BYTE vk, bool up, WORD scan, bool extended, ULONG_PTR marker);
bool hookTrayMenu(HWND hwnd, DWORD client);

Reply handle(const Request& request, DWORD client) {
	Reply reply;
	auto* hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(request.hwnd)); // NOLINT
	if (request.magic != qs::windows::elevated::MAGIC || request.version != qs::windows::elevated::VERSION) {
		reply.error = ERROR_INVALID_DATA;
		return reply;
	}

	switch (request.op) {
	case Op::Hello: reply.ok = 1; return reply;
	case Op::SetWindowPos: {
		auto* after = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(request.after)); // NOLINT
		if (!validTarget(hwnd) || (request.flags & ~qs::windows::elevated::ALLOWED_SWP) != 0
		    || ((request.flags & SWP_NOZORDER) == 0 && !validAfter(after)))
		{
			reply.error = ERROR_ACCESS_DENIED;
			return reply;
		}
		reply.ok = SetWindowPos(hwnd, after, request.x, request.y, request.cx, request.cy, request.flags) ? 1 : 0;
		break;
	}
	case Op::ShowWindow:
		if (!validTarget(hwnd) || !qs::windows::elevated::allowedShowCommand(request.command)) {
			reply.error = ERROR_ACCESS_DENIED;
			return reply;
		}
		reply.ok = ShowWindowAsync(hwnd, request.command) || IsWindow(hwnd) ? 1 : 0;
		break;
	case Op::SetWindowPlacement: {
		auto placement = request.placement;
		if (!validTarget(hwnd) || placement.length != sizeof(WINDOWPLACEMENT)
		    || !qs::windows::elevated::allowedShowCommand(static_cast<int>(placement.showCmd)))
		{
			reply.error = ERROR_ACCESS_DENIED;
			return reply;
		}
		reply.ok = SetWindowPlacement(hwnd, &placement) ? 1 : 0;
		break;
	}
	case Op::PinWindow: {
		auto& a = accessor();
		auto fn = request.command != 0 ? a.pin : a.unpin;
		if (!validTarget(hwnd) || fn == nullptr) {
			reply.error = fn == nullptr ? ERROR_MOD_NOT_FOUND : ERROR_ACCESS_DENIED;
			return reply;
		}
		reply.ok = guardedWindowCall(fn, hwnd) != -1 ? 1 : 0;
		if (reply.ok == 0) reply.error = ERROR_GEN_FAILURE;
		return reply;
	}
	case Op::MoveToDesktop: {
		auto& a = accessor();
		if (!validTarget(hwnd) || a.move == nullptr || request.command < 0) {
			reply.error = a.move == nullptr ? ERROR_MOD_NOT_FOUND : ERROR_ACCESS_DENIED;
			return reply;
		}
		reply.ok = guardedMoveCall(a.move, hwnd, request.command) != -1 ? 1 : 0;
		if (reply.ok == 0) reply.error = ERROR_GEN_FAILURE;
		return reply;
	}
	case Op::SetProp: {
		const auto index = request.command;
		if (!validTarget(hwnd) || index < 0
		    || index >= static_cast<int>(std::size(qs::windows::elevated::PROP_NAMES)))
		{
			reply.error = ERROR_ACCESS_DENIED;
			return reply;
		}
		const auto* name = qs::windows::elevated::PROP_NAMES[index];
		if (request.flags != 0) {
			reply.ok = SetPropW(hwnd, name, reinterpret_cast<HANDLE>(static_cast<INT_PTR>(request.x))) ? 1 : 0; // NOLINT
		} else {
			reply.ok = RemovePropW(hwnd, name) != nullptr ? 1 : 0;
			if (reply.ok == 0) reply.error = ERROR_NOT_FOUND;
			return reply;
		}
		break;
	}
	case Op::DwmClip: {
		const auto owner = static_cast<DWORD>(request.hwnd);
		if (request.hwnd != owner || !sameUser(owner) ||
		    (request.command != 0 && request.command != 1))
		{
			reply.error = ERROR_ACCESS_DENIED;
			return reply;
		}
		reply.ok = launchDwmClip(request.command != 0, owner) ? 1 : 0;
		if (!reply.ok) reply.error = GetLastError();
		return reply;
	}
	case Op::Layered: {
		const auto alpha = request.command;
		if (!validTarget(hwnd) || alpha < 0 || alpha > 255 || request.flags > qs::windows::elevated::LayeredRestore) {
			reply.error = ERROR_ACCESS_DENIED;
			return reply;
		}
		const auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
		const auto* mark = qs::windows::elevated::LAYERED_MARK;
		if (request.flags == qs::windows::elevated::LayeredRestore) {
			if (GetPropW(hwnd, mark) == nullptr) {
				reply.error = ERROR_NOT_FOUND;
				return reply;
			}
			SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
			SetWindowLongPtrW(hwnd, GWL_EXSTYLE, exStyle & ~WS_EX_LAYERED);
			RemovePropW(hwnd, mark);
			RedrawWindow(hwnd, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
			reply.ok = 1;
			return reply;
		}
		if (request.flags == qs::windows::elevated::LayeredAdd && (exStyle & WS_EX_LAYERED) == 0) {
			SetWindowLongPtrW(hwnd, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
			if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED) == 0) break;
			SetPropW(hwnd, mark, reinterpret_cast<HANDLE>(1)); // NOLINT(performance-no-int-to-ptr)
		}
		// Only touch the alpha of a layered style we added ourselves.
		if (GetPropW(hwnd, mark) == nullptr) {
			reply.error = ERROR_ACCESS_DENIED;
			return reply;
		}
		reply.ok = SetLayeredWindowAttributes(hwnd, 0, static_cast<BYTE>(alpha), LWA_ALPHA) ? 1 : 0;
		break;
	}
	case Op::Foreground: {
		// The manager can't move the foreground away from an elevated window: Windows blocks its injected key and
		// thread attach. Do the same steps from here.
		if (!validTarget(hwnd) || request.command <= 0 || request.command > 0xFF) {
			reply.error = ERROR_ACCESS_DENIED;
			return reply;
		}
		auto ok = SetForegroundWindow(hwnd) != FALSE;
		if (!ok) {
			const auto marker = static_cast<ULONG_PTR>(request.after);
			const auto key = static_cast<BYTE>(request.command);
			INPUT inputs[2] = {markedKey(key, false, 0, false, marker), markedKey(key, true, 0, false, marker)};
			SendInput(2, inputs, sizeof(INPUT));
			ok = SetForegroundWindow(hwnd) != FALSE;
		}
		if (!ok) {
			auto* foreground = GetForegroundWindow();
			const auto foregroundThread = foreground == nullptr ? 0 : GetWindowThreadProcessId(foreground, nullptr);
			const auto own = GetCurrentThreadId();
			if (foregroundThread != 0 && foregroundThread != own && !IsHungAppWindow(foreground)
			    && AttachThreadInput(own, foregroundThread, TRUE))
			{
				ok = SetForegroundWindow(hwnd) != FALSE;
				AttachThreadInput(own, foregroundThread, FALSE);
			}
		}
		reply.ok = ok ? 1 : 0;
		if (!ok) reply.error = ERROR_ACCESS_DENIED;
		return reply;
	}
	case Op::Title: {
		if (!validTarget(hwnd) || request.flags > qs::windows::elevated::TitleRestore) {
			reply.error = ERROR_ACCESS_DENIED;
			return reply;
		}
		if (request.flags == qs::windows::elevated::TitleRestore) qs::windows::titles::giveTitleBack(hwnd);
		else qs::windows::titles::stripTitle(hwnd);
		reply.ok = 1;
		return reply;
	}
	case Op::DwmAttribute: {
		if (!validTarget(hwnd) || !qs::windows::elevated::allowedDwmAttribute(request.command)) {
			reply.error = ERROR_ACCESS_DENIED;
			return reply;
		}
		auto value = static_cast<DWORD>(request.x);
		const auto hr = DwmSetWindowAttribute(hwnd, static_cast<DWORD>(request.command), &value, sizeof(value));
		reply.ok = SUCCEEDED(hr) ? 1 : 0;
		if (!reply.ok) reply.error = static_cast<std::uint32_t>(hr);
		return reply;
	}
	case Op::TrayMenuHook:
		if (!validTarget(hwnd)) {
			reply.error = ERROR_ACCESS_DENIED;
			return reply;
		}
		reply.ok = hookTrayMenu(hwnd, client) ? 1 : 0;
		break;
	default: reply.error = ERROR_NOT_SUPPORTED; return reply;
	}

	if (reply.ok == 0) reply.error = GetLastError();
	return reply;
}

bool pipeIo(HANDLE pipe, bool write, void* data, DWORD size, DWORD timeout, DWORD* done) {
	Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
	if (event.h == nullptr) return false;
	OVERLAPPED overlapped {};
	overlapped.hEvent = event.h;
	DWORD count = 0;
	auto ok = write ? WriteFile(pipe, data, size, nullptr, &overlapped) : ReadFile(pipe, data, size, nullptr, &overlapped);
	if (!ok && GetLastError() != ERROR_IO_PENDING) return false;
	if (WaitForSingleObject(event.h, timeout) != WAIT_OBJECT_0) {
		CancelIoEx(pipe, &overlapped);
		GetOverlappedResult(pipe, &overlapped, &count, TRUE);
		return false;
	}
	if (!GetOverlappedResult(pipe, &overlapped, &count, FALSE)) return false;
	if (done != nullptr) *done = count;
	return true;
}

using qs::windows::elevated::KeyEvent;
using qs::windows::elevated::KeyVerdict;

constexpr DWORD KEY_SEND_TIMEOUT_MS = 100;
constexpr DWORD KEY_VERDICT_TIMEOUT_MS = 150;

struct KeyChannel {
	std::recursive_mutex mutex;
	HANDLE pipe = nullptr;
	HANDLE closed = nullptr;
	ULONG_PTR marker = 0;
	BYTE maskKey = 0;
};

KeyChannel gKeys;

void dropKeyChannel() {
	if (gKeys.closed != nullptr) SetEvent(gKeys.closed);
	gKeys.pipe = nullptr;
	gKeys.closed = nullptr;
}

DWORD integrityOf(DWORD pid) {
	Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
	if (process.h == nullptr) return SECURITY_MANDATORY_SYSTEM_RID;
	Handle token;
	if (!OpenProcessToken(process.h, TOKEN_QUERY, &token.h)) return SECURITY_MANDATORY_SYSTEM_RID;
	DWORD size = 0;
	GetTokenInformation(token.h, TokenIntegrityLevel, nullptr, 0, &size);
	std::vector<BYTE> buffer(size);
	if (size == 0 || !GetTokenInformation(token.h, TokenIntegrityLevel, buffer.data(), size, &size)) {
		return SECURITY_MANDATORY_SYSTEM_RID;
	}
	auto* sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer.data())->Label.Sid;
	auto count = *GetSidSubAuthorityCount(sid);
	return count == 0 ? SECURITY_MANDATORY_SYSTEM_RID : *GetSidSubAuthority(sid, count - 1);
}

bool foregroundHiddenFromShell() {
	static HWND lastWindow = nullptr;
	static DWORD lastPid = 0;
	static bool lastHidden = false;

	auto* hwnd = GetForegroundWindow();
	if (hwnd == nullptr) return false;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (hwnd != lastWindow || pid != lastPid) {
		lastWindow = hwnd;
		lastPid = pid;
		lastHidden = pid != 0 && integrityOf(pid) > SECURITY_MANDATORY_MEDIUM_RID;
	}
	return lastHidden;
}

INPUT markedKey(BYTE vk, bool up, WORD scan, bool extended, ULONG_PTR marker) {
	INPUT input {};
	input.type = INPUT_KEYBOARD;
	input.ki.wVk = vk;
	input.ki.wScan = scan;
	input.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | (extended ? KEYEVENTF_EXTENDEDKEY : 0);
	input.ki.dwExtraInfo = marker;
	return input;
}

void runKeyActions(std::uint32_t actions, const KBDLLHOOKSTRUCT* info, BYTE maskKey, ULONG_PTR marker) {
	using qs::windows::elevated::KeyActionMask;
	using qs::windows::elevated::KeyActionMaskedRelease;
	if ((actions & (KeyActionMask | KeyActionMaskedRelease)) == 0) return;

	INPUT inputs[3] = {markedKey(maskKey, false, 0, false, marker), markedKey(maskKey, true, 0, false, marker), {}};
	UINT count = 2;
	if ((actions & KeyActionMaskedRelease) != 0) {
		inputs[2] = markedKey(
		    static_cast<BYTE>(info->vkCode),
		    true,
		    static_cast<WORD>(info->scanCode),
		    (info->flags & LLKHF_EXTENDED) != 0,
		    marker
		);
		count = 3;
	}
	SendInput(count, inputs, sizeof(INPUT));
}

LRESULT CALLBACK keyHook(int code, WPARAM wParam, LPARAM lParam) {
	if (code != HC_ACTION) return CallNextHookEx(nullptr, code, wParam, lParam);
	auto* info = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam); // NOLINT

	std::scoped_lock lock(gKeys.mutex);
	if (gKeys.pipe == nullptr || info->vkCode > 0xFF) return CallNextHookEx(nullptr, code, wParam, lParam);
	if ((info->flags & LLKHF_INJECTED) != 0 && info->dwExtraInfo == gKeys.marker) {
		return CallNextHookEx(nullptr, code, wParam, lParam);
	}
	if (!foregroundHiddenFromShell()) return CallNextHookEx(nullptr, code, wParam, lParam);

	KeyEvent event;
	event.vk = info->vkCode;
	event.scan = info->scanCode;
	event.flags = info->flags;
	event.time = info->time;
	event.extraInfo = info->dwExtraInfo;
	for (int vk = 1; vk < 256; vk++) {
		if ((GetAsyncKeyState(vk) & 0x8000) != 0) event.keys[vk / 8] |= static_cast<std::uint8_t>(1u << (vk % 8));
	}

	KeyVerdict verdict;
	DWORD read = 0;
	if (!pipeIo(gKeys.pipe, true, &event, sizeof(event), KEY_SEND_TIMEOUT_MS, nullptr)
	    || !pipeIo(gKeys.pipe, false, &verdict, sizeof(verdict), KEY_VERDICT_TIMEOUT_MS, &read)
	    || read != sizeof(verdict) || verdict.magic != qs::windows::elevated::MAGIC)
	{
		dropKeyChannel();
		return CallNextHookEx(nullptr, code, wParam, lParam);
	}

	runKeyActions(verdict.actions, info, gKeys.maskKey, gKeys.marker);
	if (verdict.swallow != 0) return 1;
	return CallNextHookEx(nullptr, code, wParam, lParam);
}

DWORD WINAPI hookThread(LPVOID /*param*/) {
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	auto* hook = SetWindowsHookExW(WH_KEYBOARD_LL, &keyHook, GetModuleHandleW(nullptr), 0);
	if (hook == nullptr) return 1;
	MSG msg {};
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	UnhookWindowsHookEx(hook);
	return 0;
}

void listenForKeys(HANDLE pipe, const Request& request) {
	Reply reply;
	reply.ok = 1;
	Handle closed(CreateEventW(nullptr, TRUE, FALSE, nullptr));
	if (closed.h == nullptr) return;
	{
		std::scoped_lock lock(gKeys.mutex);
		dropKeyChannel();
		if (!pipeIo(pipe, true, &reply, sizeof(reply), KEY_SEND_TIMEOUT_MS, nullptr)) return;
		gKeys.pipe = pipe;
		gKeys.closed = closed.h;
		gKeys.marker = static_cast<ULONG_PTR>(request.after);
		gKeys.maskKey = static_cast<BYTE>(request.command);
	}
	WaitForSingleObject(closed.h, INFINITE);
}

DWORD WINAPI serve(LPVOID param) {
	Handle pipe(static_cast<HANDLE>(param));
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	DWORD client = 0;
	if (!GetNamedPipeClientProcessId(pipe.h, &client) || !sameUser(client)) {
		DisconnectNamedPipe(pipe.h);
		return 0;
	}

	for (;;) {
		Request request;
		DWORD read = 0;
		if (!pipeIo(pipe.h, false, &request, sizeof(request), INFINITE, &read) || read != sizeof(request)) break;
		if (request.op == Op::KeyListen && request.magic == qs::windows::elevated::MAGIC
		    && request.version == qs::windows::elevated::VERSION)
		{
			listenForKeys(pipe.h, request);
			break;
		}
		auto reply = handle(request, client);
		if (!pipeIo(pipe.h, true, &reply, sizeof(reply), INFINITE, nullptr)) break;
	}

	DisconnectNamedPipe(pipe.h);
	return 0;
}

bool hookTrayMenu(HWND hwnd, DWORD client) {
	using SetEnabledFn = void (*)(BOOL, DWORD);
	struct Park {
		HMODULE module = nullptr;
		HOOKPROC proc = nullptr;
		SetEnabledFn setEnabled = nullptr;
	};
	static Park park = [] {
		Park p;
		wchar_t path[MAX_PATH] {};
		const auto length = GetModuleFileNameW(nullptr, path, MAX_PATH);
		if (length == 0 || length >= MAX_PATH) return p;
		std::wstring dll(path, length);
		dll = dll.substr(0, dll.find_last_of(L'\\') + 1) + L"qs-window-park.dll";
		p.module = LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (p.module == nullptr) return p;
		p.proc = reinterpret_cast<HOOKPROC>(GetProcAddress(p.module, "qsParkCallWndProc"));             // NOLINT
		p.setEnabled = reinterpret_cast<SetEnabledFn>(GetProcAddress(p.module, "qsParkSetEnabled")); // NOLINT
		return p;
	}();
	static std::mutex mutex;
	static std::vector<std::pair<DWORD, HHOOK>> hooks;

	if (park.proc == nullptr || park.setEnabled == nullptr) {
		SetLastError(ERROR_MOD_NOT_FOUND);
		return false;
	}
	DWORD pid = 0;
	const auto thread = GetWindowThreadProcessId(hwnd, &pid);
	if (thread == 0 || !sameUser(pid) || integrityOf(pid) <= SECURITY_MANDATORY_MEDIUM_RID) {
		SetLastError(ERROR_ACCESS_DENIED);
		return false;
	}

	std::scoped_lock lock(mutex);
	park.setEnabled(FALSE, client);
	std::erase_if(hooks, [](const std::pair<DWORD, HHOOK>& entry) {
		Handle alive(OpenThread(SYNCHRONIZE, FALSE, entry.first));
		if (alive.h != nullptr && WaitForSingleObject(alive.h, 0) == WAIT_TIMEOUT) return false;
		UnhookWindowsHookEx(entry.second);
		return true;
	});
	for (const auto& entry: hooks) {
		if (entry.first == thread) return true;
	}
	auto* hook = SetWindowsHookExW(WH_CALLWNDPROC, park.proc, park.module, thread);
	if (hook == nullptr) return false;
	hooks.emplace_back(thread, hook);
	return true;
}

std::wstring securityDescriptor() {
	LPWSTR sid = nullptr;
	if (!ConvertSidToStringSidW(sidOf(gUser), &sid)) return {};
	std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;";
	sddl += sid;
	sddl += L")S:(ML;;NW;;;ME)";
	LocalFree(sid);
	return sddl;
}

} // namespace

int WINAPI wWinMain(HINSTANCE /*instance*/, HINSTANCE /*previous*/, PWSTR /*command*/, int /*show*/) {
	if (!selfElevated()) return 2;

	{
		Handle token;
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.h)) return 3;
		gUser = tokenUser(token.h);
	}
	if (sidOf(gUser) == nullptr || !ProcessIdToSessionId(GetCurrentProcessId(), &gSession)) return 3;

	auto sddl = securityDescriptor();
	PSECURITY_DESCRIPTOR descriptor = nullptr;
	if (sddl.empty()
	    || !ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
	{
		return 4;
	}
	SECURITY_ATTRIBUTES attributes {sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};

	auto name = qs::windows::elevated::pipeName();
	auto first = true;
	Handle connected(CreateEventW(nullptr, TRUE, FALSE, nullptr));
	if (connected.h == nullptr) return 6;

	for (;;) {
		auto openMode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
		auto* pipe = CreateNamedPipeW(
		    name.c_str(),
		    openMode,
		    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
		    PIPE_UNLIMITED_INSTANCES,
		    sizeof(Reply) + sizeof(KeyEvent),
		    sizeof(Request) + sizeof(KeyVerdict),
		    0,
		    &attributes
		);
		if (pipe == INVALID_HANDLE_VALUE) {
			if (first) return 5;
			Sleep(500);
			continue;
		}
		if (first) {
			first = false;
			auto* thread = CreateThread(nullptr, 0, hookThread, nullptr, 0, nullptr);
			if (thread != nullptr) CloseHandle(thread);
		}

		OVERLAPPED overlapped {};
		overlapped.hEvent = connected.h;
		ResetEvent(connected.h);
		auto ok = ConnectNamedPipe(pipe, &overlapped);
		auto error = GetLastError();
		if (!ok && error == ERROR_IO_PENDING) {
			DWORD ignored = 0;
			ok = GetOverlappedResult(pipe, &overlapped, &ignored, TRUE);
		} else if (!ok && error == ERROR_PIPE_CONNECTED) {
			ok = TRUE;
		}
		if (!ok) {
			CloseHandle(pipe);
			continue;
		}

		auto* thread = CreateThread(nullptr, 0, serve, pipe, 0, nullptr);
		if (thread == nullptr) {
			DisconnectNamedPipe(pipe);
			CloseHandle(pipe);
			continue;
		}
		CloseHandle(thread);
	}
}
