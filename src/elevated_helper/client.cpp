#include "client.hpp"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include <qlogging.h>
#include <qloggingcategory.h>
#include <windows.h>
#include <dwmapi.h>
#include <sddl.h>

#include "../title_style.hpp"
#include "../util.hpp"
#include "protocol.hpp"

namespace qs::windows::elevated {

namespace {
Q_LOGGING_CATEGORY(logElevated, "quickshell.windows.elevated", QtInfoMsg);

constexpr DWORD RETRY_MS = 2000;
constexpr DWORD START_RETRY_MS = 30000;
constexpr DWORD REPLY_TIMEOUT_MS = 250;
constexpr DWORD ELEVATION_TTL_MS = 30000;

struct Cached {
	bool elevated = false;
	DWORD checkedAt = 0;
};

struct State {
	std::recursive_mutex mutex;
	HANDLE pipe = INVALID_HANDLE_VALUE;
	HANDLE event = nullptr;
	DWORD lastAttempt = 0;
	DWORD lastStart = 0;
	bool attempted = false;
	bool started = false;
	bool announced = false;
	std::unordered_map<DWORD, Cached> elevation;
};

State& state() {
	static State instance;
	return instance;
}

void disconnect(State& s) {
	if (s.pipe != INVALID_HANDLE_VALUE) {
		CloseHandle(s.pipe);
		s.pipe = INVALID_HANDLE_VALUE;
		qCInfo(logElevated) << "Lost the elevated window helper.";
	}
}

std::wstring taskName() {
	HANDLE token = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
	DWORD size = 0;
	GetTokenInformation(token, TokenUser, nullptr, 0, &size);
	std::wstring name;
	if (size != 0) {
		auto* buffer = static_cast<BYTE*>(LocalAlloc(LPTR, size));
		LPWSTR sid = nullptr;
		if (buffer != nullptr && GetTokenInformation(token, TokenUser, buffer, size, &size)
		    && ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid, &sid))
		{
			name = std::wstring(L"" RICEPORT_HELPER_TASK_PREFIX "-helper-") + sid;
			LocalFree(sid);
		}
		LocalFree(buffer);
	}
	CloseHandle(token);
	return name;
}

void startTask(State& s) {
	auto now = GetTickCount();
	if (s.started && now - s.lastStart < START_RETRY_MS) return;
	s.started = true;
	s.lastStart = now;

	auto name = taskName();
	if (name.empty()) return;

	wchar_t system[MAX_PATH] {};
	if (GetSystemDirectoryW(system, MAX_PATH) == 0) return;
	auto exe = std::wstring(system) + L"\\schtasks.exe";
	auto command = L"\"" + exe + L"\" /Run /TN \"" + name + L"\"";

	STARTUPINFOW startup {};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process {};
	if (CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);
	}
}

bool transact(State& s, const Request& request, Reply& reply) {
	if (s.pipe == INVALID_HANDLE_VALUE) return false;
	if (s.event == nullptr) s.event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (s.event == nullptr) return false;

	OVERLAPPED overlapped {};
	overlapped.hEvent = s.event;
	ResetEvent(s.event);
	DWORD read = 0;
	auto ok = TransactNamedPipe(
	    s.pipe,
	    const_cast<Request*>(&request), // NOLINT
	    sizeof(Request),
	    &reply,
	    sizeof(Reply),
	    &read,
	    &overlapped
	);

	if (!ok && GetLastError() == ERROR_IO_PENDING) {
		if (WaitForSingleObject(s.event, REPLY_TIMEOUT_MS) != WAIT_OBJECT_0) {
			CancelIoEx(s.pipe, &overlapped);
			GetOverlappedResult(s.pipe, &overlapped, &read, TRUE);
			qCWarning(logElevated) << "The elevated window helper didn't answer in time.";
			disconnect(s);
			return false;
		}
		ok = GetOverlappedResult(s.pipe, &overlapped, &read, FALSE);
	}

	if (!ok || read != sizeof(Reply) || reply.magic != MAGIC) {
		disconnect(s);
		return false;
	}
	return true;
}

bool connect(State& s) {
	if (s.pipe != INVALID_HANDLE_VALUE) return true;
	auto now = GetTickCount();
	if (s.attempted && now - s.lastAttempt < RETRY_MS) return false;
	s.attempted = true;
	s.lastAttempt = now;

	auto name = pipeName();
	auto* pipe = CreateFileW(
	    name.c_str(),
	    GENERIC_READ | GENERIC_WRITE,
	    0,
	    nullptr,
	    OPEN_EXISTING,
	    FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
	    nullptr
	);
	if (pipe == INVALID_HANDLE_VALUE) {
		if (GetLastError() == ERROR_FILE_NOT_FOUND) startTask(s);
		return false;
	}

	DWORD mode = PIPE_READMODE_MESSAGE;
	if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) {
		CloseHandle(pipe);
		return false;
	}

	ULONG server = 0;
	if (!GetNamedPipeServerProcessId(pipe, &server) || !isProcessElevated(server)) {
		qCWarning(logElevated) << "The process behind the helper pipe isn't elevated; not using it.";
		CloseHandle(pipe);
		return false;
	}

	s.pipe = pipe;
	Reply reply;
	if (!transact(s, Request {}, reply) || reply.ok == 0) return false;

	qCInfo(logElevated) << "Connected to the elevated window helper (pid" << server << ").";
	return true;
}

} // namespace

bool available() {
	auto& s = state();
	std::scoped_lock lock(s.mutex);
	return connect(s);
}

bool needsHelper(HWND hwnd) {
	if (hwnd == nullptr) return false;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid == 0 || pid == GetCurrentProcessId()) return false;

	auto& s = state();
	std::scoped_lock lock(s.mutex);
	auto now = GetTickCount();
	auto& cached = s.elevation[pid];
	if (cached.checkedAt == 0 || now - cached.checkedAt > ELEVATION_TTL_MS) {
		cached.elevated = isMoreElevated(hwnd);
		cached.checkedAt = now == 0 ? 1 : now;
	}
	return cached.elevated;
}

bool canMove(HWND hwnd) { return !needsHelper(hwnd) || available(); }

namespace {

BOOL send(HWND hwnd, Request request) {
	auto& s = state();
	std::scoped_lock lock(s.mutex);
	if (!connect(s)) {
		SetLastError(ERROR_ACCESS_DENIED);
		return FALSE;
	}
	request.hwnd = reinterpret_cast<std::uintptr_t>(hwnd);
	Reply reply;
	if (!transact(s, request, reply)) {
		SetLastError(ERROR_PIPE_NOT_CONNECTED);
		return FALSE;
	}
	if (reply.ok == 0) SetLastError(reply.error);
	return reply.ok != 0 ? TRUE : FALSE;
}

} // namespace

namespace {

std::function<void(HWND, bool)>& orderWatcher() {
	static std::function<void(HWND, bool)> watcher;
	return watcher;
}

} // namespace

void onOrder(std::function<void(HWND hwnd, bool lowered)> watcher) { orderWatcher() = std::move(watcher); }

BOOL setWindowPos(HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags) {
	if ((flags & SWP_NOZORDER) == 0 && orderWatcher()) orderWatcher()(hwnd, after == HWND_NOTOPMOST);
	if (!needsHelper(hwnd)) return SetWindowPos(hwnd, after, x, y, cx, cy, flags);
	Request request;
	request.op = Op::SetWindowPos;
	request.after = reinterpret_cast<std::uintptr_t>(after);
	request.x = x;
	request.y = y;
	request.cx = cx;
	request.cy = cy;
	request.flags = flags & ALLOWED_SWP;
	return send(hwnd, request);
}

BOOL showWindow(HWND hwnd, int command) {
	if (!needsHelper(hwnd)) return ShowWindow(hwnd, command);
	Request request;
	request.op = Op::ShowWindow;
	request.command = command;
	return send(hwnd, request);
}

BOOL showWindowAsync(HWND hwnd, int command) {
	if (!needsHelper(hwnd)) return ShowWindowAsync(hwnd, command);
	return showWindow(hwnd, command);
}

BOOL setWindowPlacement(HWND hwnd, const WINDOWPLACEMENT* placement) {
	if (!needsHelper(hwnd)) return SetWindowPlacement(hwnd, placement);
	if (placement == nullptr) return FALSE;
	Request request;
	request.op = Op::SetWindowPlacement;
	request.placement = *placement;
	return send(hwnd, request);
}

bool pinWindow(HWND hwnd, bool pinned) {
	Request request;
	request.op = Op::PinWindow;
	request.command = pinned ? 1 : 0;
	return send(hwnd, request) != FALSE;
}

bool moveToDesktop(HWND hwnd, int index) {
	Request request;
	request.op = Op::MoveToDesktop;
	request.command = index;
	return send(hwnd, request) != FALSE;
}

bool controlDwmClip(bool enabled) {
	Request request;
	request.op = Op::DwmClip;
	request.command = enabled ? 1 : 0;
	return send(reinterpret_cast<HWND>(static_cast<std::uintptr_t>(GetCurrentProcessId())), request) != FALSE; // NOLINT
}

bool hookTrayMenu(HWND hwnd) {
	Request request;
	request.op = Op::TrayMenuHook;
	return send(hwnd, request) != FALSE;
}

BOOL setProp(HWND hwnd, const wchar_t* name, HANDLE value) {
	if (!needsHelper(hwnd)) return SetPropW(hwnd, name, value);
	const auto index = propIndex(name);
	if (index < 0) return SetPropW(hwnd, name, value);
	Request request;
	request.op = Op::SetProp;
	request.command = index;
	request.flags = 1;
	request.x = static_cast<std::int32_t>(reinterpret_cast<INT_PTR>(value)); // NOLINT
	return send(hwnd, request);
}

bool addLayered(HWND hwnd) {
	if (!needsHelper(hwnd)) {
		SetWindowLongPtrW(hwnd, GWL_EXSTYLE, GetWindowLongPtrW(hwnd, GWL_EXSTYLE) | WS_EX_LAYERED);
		if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED) == 0) return false;
		SetPropW(hwnd, LAYERED_MARK, reinterpret_cast<HANDLE>(1)); // NOLINT(performance-no-int-to-ptr)
		return true;
	}
	Request request;
	request.op = Op::Layered;
	request.flags = LayeredAdd;
	request.command = 255;
	return send(hwnd, request) != FALSE;
}

BOOL setLayeredAlpha(HWND hwnd, BYTE alpha) {
	if (!needsHelper(hwnd)) return SetLayeredWindowAttributes(hwnd, 0, alpha, LWA_ALPHA);
	Request request;
	request.op = Op::Layered;
	request.flags = LayeredAlpha;
	request.command = alpha;
	return send(hwnd, request);
}

bool setForeground(HWND hwnd, std::uint8_t maskKey, ULONG_PTR marker) {
	if (!available()) return false;
	Request request;
	request.op = Op::Foreground;
	request.command = maskKey;
	request.after = static_cast<std::uint64_t>(marker);
	return send(hwnd, request) != FALSE;
}

bool restoreLayered(HWND hwnd) {
	if (!needsHelper(hwnd)) {
		SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
		SetWindowLongPtrW(hwnd, GWL_EXSTYLE, GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & ~WS_EX_LAYERED);
		RedrawWindow(hwnd, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
		RemovePropW(hwnd, LAYERED_MARK);
		return true;
	}
	Request request;
	request.op = Op::Layered;
	request.flags = LayeredRestore;
	request.command = 255;
	return send(hwnd, request) != FALSE;
}

void stripTitle(HWND hwnd) {
	if (!needsHelper(hwnd)) {
		titles::stripTitle(hwnd);
		return;
	}
	Request request;
	request.op = Op::Title;
	request.flags = TitleStrip;
	send(hwnd, request);
}

void giveTitleBack(HWND hwnd) {
	if (!needsHelper(hwnd)) {
		titles::giveTitleBack(hwnd);
		return;
	}
	Request request;
	request.op = Op::Title;
	request.flags = TitleRestore;
	send(hwnd, request);
}

bool setDwmAttribute(HWND hwnd, DWORD attribute, DWORD value) {
	if (!needsHelper(hwnd)) return SUCCEEDED(DwmSetWindowAttribute(hwnd, attribute, &value, sizeof(value)));
	Request request;
	request.op = Op::DwmAttribute;
	request.command = static_cast<std::int32_t>(attribute);
	request.x = static_cast<std::int32_t>(value);
	return send(hwnd, request) != FALSE;
}

HANDLE removeProp(HWND hwnd, const wchar_t* name) {
	if (!needsHelper(hwnd)) return RemovePropW(hwnd, name);
	const auto index = propIndex(name);
	if (index < 0) return RemovePropW(hwnd, name);
	Request request;
	request.op = Op::SetProp;
	request.command = index;
	request.flags = 0;
	return send(hwnd, request) != FALSE ? reinterpret_cast<HANDLE>(1) : nullptr; // NOLINT
}

namespace {

std::atomic<bool> gForwarding = false; // NOLINT
std::atomic<bool> gForwardStarted = false; // NOLINT

HANDLE openKeyChannel(ULONG_PTR marker, std::uint8_t maskKey) {
	auto name = pipeName();
	auto* pipe = CreateFileW(
	    name.c_str(),
	    GENERIC_READ | GENERIC_WRITE,
	    0,
	    nullptr,
	    OPEN_EXISTING,
	    SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
	    nullptr
	);
	if (pipe == INVALID_HANDLE_VALUE) return nullptr;

	DWORD mode = PIPE_READMODE_MESSAGE;
	ULONG server = 0;
	if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr) || !GetNamedPipeServerProcessId(pipe, &server)
	    || !isProcessElevated(server))
	{
		CloseHandle(pipe);
		return nullptr;
	}

	Request request;
	request.op = Op::KeyListen;
	request.after = marker;
	request.command = maskKey;
	Reply reply;
	DWORD done = 0;
	if (!WriteFile(pipe, &request, sizeof(request), &done, nullptr)
	    || !ReadFile(pipe, &reply, sizeof(reply), &done, nullptr) || done != sizeof(reply) || reply.ok == 0)
	{
		CloseHandle(pipe);
		return nullptr;
	}
	return pipe;
}

void forwardKeys(KeyHandler handler, ULONG_PTR marker, std::uint8_t maskKey) {
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
	for (;;) {
		auto* pipe = openKeyChannel(marker, maskKey);
		if (pipe == nullptr) {
			Sleep(RETRY_MS);
			continue;
		}

		gForwarding.store(true);
		qCInfo(logElevated) << "Keys for elevated windows now come through the helper.";
		for (;;) {
			KeyEvent event;
			DWORD done = 0;
			if (!ReadFile(pipe, &event, sizeof(event), &done, nullptr) || done != sizeof(event) || event.magic != MAGIC) break;
			KeyVerdict verdict;
			verdict.swallow = handler(event, verdict.actions) ? 1 : 0;
			if (!WriteFile(pipe, &verdict, sizeof(verdict), &done, nullptr)) break;
		}
		gForwarding.store(false);
		CloseHandle(pipe);
		qCInfo(logElevated) << "Lost the helper's key channel.";
		Sleep(RETRY_MS);
	}
}

} // namespace

void startKeyForwarding(KeyHandler handler, ULONG_PTR marker, std::uint8_t maskKey) {
	if (gForwardStarted.exchange(true)) return;
	std::thread(forwardKeys, handler, marker, maskKey).detach();
}

bool forwardingKeys() { return gForwarding.load(); }

} // namespace qs::windows::elevated
