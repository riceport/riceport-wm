#include <algorithm>
#include <mutex>
#include <unordered_map>
#include "util.hpp"
#include "key_input.hpp"
#include "elevated_helper/client.hpp"

#include <atomic>
#include <cmath>

#include <qbytearray.h>
#include <qguiapplication.h>
#include <qpointer.h>
#include <qpoint.h>
#include <qrect.h>
#include <qscreen.h>
#include <qscreen_platform.h>
#include <qthreadpool.h>
#include <qtypes.h>
#include <qwindow.h>

#include <dwmapi.h>
#include <shellapi.h>
#include <objbase.h>

namespace qs::windows {

HMONITOR monitorForScreen(QScreen* screen) {
	if (screen == nullptr) return nullptr;
	auto* native = screen->nativeInterface<QNativeInterface::QWindowsScreen>();
	return native == nullptr ? nullptr : native->handle();
}

QScreen* screenForMonitor(HMONITOR monitor) {
	if (monitor == nullptr) return nullptr;

	for (auto* screen: QGuiApplication::screens()) {
		if (monitorForScreen(screen) == monitor) return screen;
	}

	return nullptr;
}

namespace {
QPointer<QScreen> gFocusedScreen; // NOLINT
}

QScreen* focusedScreen() { return gFocusedScreen.data(); }
void setFocusedScreen(QScreen* screen) { gFocusedScreen = screen; }

namespace {
struct ExpectedWork {
	QRect work;
	qint64 until = 0;
};
bool gRiceportWorkArea = false;
std::mutex gExpectedMutex;                              // NOLINT
std::unordered_map<HMONITOR, ExpectedWork> gExpectedWork; // NOLINT
}

void setRiceportWorkArea(bool enabled) {
	auto lock = std::lock_guard(gExpectedMutex);
	if (gRiceportWorkArea == enabled) return;
	gRiceportWorkArea = enabled;
	gExpectedWork.clear();
}

void invalidateExpectedWorkAreas() {
	auto lock = std::lock_guard(gExpectedMutex);
	gExpectedWork.clear();
}

bool riceportWorkArea() {
	auto lock = std::lock_guard(gExpectedMutex);
	return gRiceportWorkArea;
}

void expectWorkArea(HMONITOR monitor, const QRect& work, int ms) {
	auto lock = std::lock_guard(gExpectedMutex);
	gExpectedWork[monitor] = {.work = work, .until = static_cast<qint64>(GetTickCount64()) + ms};
}

struct OwnReservation {
	QRect monitor;
	UINT edge = 0;
	QRect reserved;
};
std::unordered_map<HWND, OwnReservation> gOwnReservations; // NOLINT

bool setOwnReservation(HWND hwnd, const QRect& monitor, UINT edge, const QRect& reserved) {
	auto lock = std::lock_guard(gExpectedMutex);
	auto& own = gOwnReservations[hwnd];
	auto changed = own.monitor != monitor || own.edge != edge || own.reserved != reserved;
	own = {.monitor = monitor, .edge = edge, .reserved = reserved};
	return changed;
}

bool ownReservationMatches(HWND hwnd, UINT edge, const QRect& reserved) {
	auto lock = std::lock_guard(gExpectedMutex);
	auto found = gOwnReservations.find(hwnd);
	return found != gOwnReservations.end() && found->second.edge == edge && found->second.reserved == reserved;
}

void clearOwnReservation(HWND hwnd) {
	auto lock = std::lock_guard(gExpectedMutex);
	gOwnReservations.erase(hwnd);
}

QRect panelReservation(HWND hwnd, const QRect& monitor, UINT edge, const QRect& native) {
	auto lock = std::lock_guard(gExpectedMutex);
	if (!gRiceportWorkArea) return native;
	const bool horizontal = edge == ABE_TOP || edge == ABE_BOTTOM;
	auto distance = [&](const QRect& rect) {
		switch (edge) {
		case ABE_TOP: return rect.top() - monitor.top();
		case ABE_BOTTOM: return monitor.bottom() - rect.bottom();
		case ABE_LEFT: return rect.left() - monitor.left();
		default: return monitor.right() - rect.right();
		}
	};
	int offset = 0;
	for (const auto& [other, own]: gOwnReservations) {
		if (other == hwnd || own.monitor != monitor || own.edge != edge || !IsWindow(other)) continue;
		if (distance(own.reserved) < distance(native))
			offset += horizontal ? own.reserved.height() : own.reserved.width();
	}
	const int size = horizontal ? native.height() : native.width();
	auto result = monitor;
	switch (edge) {
	case ABE_TOP: result.setTop(monitor.top() + offset); result.setHeight(size); break;
	case ABE_BOTTOM: result.setBottom(monitor.bottom() - offset); result.setTop(result.bottom() - size + 1); break;
	case ABE_LEFT: result.setLeft(monitor.left() + offset); result.setWidth(size); break;
	case ABE_RIGHT: result.setRight(monitor.right() - offset); result.setLeft(result.right() - size + 1); break;
	default: return native;
	}
	return result.intersected(monitor);
}

MonitorRects monitorRects(HMONITOR monitor) {
	MonitorRects rects;
	if (monitor == nullptr) return rects;

	MONITORINFO info {};
	info.cbSize = sizeof(info);
	if (!GetMonitorInfoW(monitor, &info)) return rects;

	rects.monitor = toQRect(info.rcMonitor);
	rects.work = toQRect(info.rcWork);
	rects.valid = true;

	auto lock = std::lock_guard(gExpectedMutex);
	if (gRiceportWorkArea) rects.work = rects.monitor;
	for (const auto& [hwnd, own]: gOwnReservations) {
		if (own.monitor != rects.monitor || !IsWindow(hwnd)) continue;
		if (gRiceportWorkArea) {
			switch (own.edge) {
			case ABE_TOP: rects.work.setTop(std::min(rects.work.bottom(), rects.work.top() + own.reserved.height())); break;
			case ABE_BOTTOM: rects.work.setBottom(std::max(rects.work.top(), rects.work.bottom() - own.reserved.height())); break;
			case ABE_LEFT: rects.work.setLeft(std::min(rects.work.right(), rects.work.left() + own.reserved.width())); break;
			case ABE_RIGHT: rects.work.setRight(std::max(rects.work.left(), rects.work.right() - own.reserved.width())); break;
			default: break;
			}
			continue;
		}
		if (!rects.work.intersects(own.reserved)) continue;
		switch (own.edge) {
		case ABE_TOP: rects.work.setTop(std::max(rects.work.top(), own.reserved.bottom() + 1)); break;
		case ABE_BOTTOM: rects.work.setBottom(std::min(rects.work.bottom(), own.reserved.top() - 1)); break;
		case ABE_LEFT: rects.work.setLeft(std::max(rects.work.left(), own.reserved.right() + 1)); break;
		case ABE_RIGHT: rects.work.setRight(std::min(rects.work.right(), own.reserved.left() - 1)); break;
		default: break;
		}
	}
	auto found = gExpectedWork.find(monitor);
	if (found != gExpectedWork.end()) {
		if (rects.work == found->second.work || static_cast<qint64>(GetTickCount64()) > found->second.until) {
			gExpectedWork.erase(found);
		} else {
			rects.work = found->second.work;
		}
	}
	return rects;
}

QPoint ScreenMapper::toLogical(const QPoint& physical) const {
	auto delta = physical - this->physicalOrigin;
	return this->logicalOrigin
	     + QPoint(
	           static_cast<int>(std::lround(delta.x() / this->dpr)),
	           static_cast<int>(std::lround(delta.y() / this->dpr))
	       );
}

QRect ScreenMapper::toLogical(const QRect& physical) const {
	auto topLeft = this->toLogical(physical.topLeft());
	auto bottomRight = this->toLogical(physical.topLeft() + QPoint(physical.width(), physical.height()));
	return QRect(topLeft, QSize(bottomRight.x() - topLeft.x(), bottomRight.y() - topLeft.y()));
}

QPoint ScreenMapper::toPhysical(const QPoint& logical) const {
	auto delta = logical - this->logicalOrigin;
	return this->physicalOrigin
	     + QPoint(
	           static_cast<int>(std::lround(delta.x() * this->dpr)),
	           static_cast<int>(std::lround(delta.y() * this->dpr))
	       );
}

QRect ScreenMapper::toPhysical(const QRect& logical) const {
	auto topLeft = this->toPhysical(logical.topLeft());
	auto bottomRight = this->toPhysical(logical.topLeft() + QPoint(logical.width(), logical.height()));
	return QRect(topLeft, QSize(bottomRight.x() - topLeft.x(), bottomRight.y() - topLeft.y()));
}

qint32 ScreenMapper::toPhysical(qint32 logicalLength) const {
	return static_cast<qint32>(std::lround(logicalLength * this->dpr));
}

HWND hwndOf(const QWindow* window) {
	if (window == nullptr || window->handle() == nullptr) return nullptr;
	return reinterpret_cast<HWND>(window->winId()); // NOLINT(performance-no-int-to-ptr)
}

QRect toQRect(const RECT& rect) {
	return QRect(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top);
}

RECT toRECT(const QRect& rect) {
	return RECT {
	    .left = rect.left(),
	    .top = rect.top(),
	    .right = rect.left() + rect.width(),
	    .bottom = rect.top() + rect.height(),
	};
}

DWORD windowsBuild() {
	static const DWORD build = []() -> DWORD {
		using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
		auto* ntdll = GetModuleHandleW(L"ntdll.dll");
		auto rtlGetVersion = ntdll == nullptr
		                       ? nullptr
		                       : reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
		if (rtlGetVersion == nullptr) return 0;

		OSVERSIONINFOW info {};
		info.dwOSVersionInfoSize = sizeof(info);
		return rtlGetVersion(&info) == 0 ? info.dwBuildNumber : 0;
	}();

	return build;
}

void runLauncher(std::function<void()> task) {
	static auto* pool = [] {
		auto* pool = new QThreadPool();
		pool->setMaxThreadCount(2);
		pool->setExpiryTimeout(30000);
		return pool;
	}();

	pool->start([task = std::move(task)]() {
		auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
		task();
		if (SUCCEEDED(com)) CoUninitialize();
	});
}

namespace {
std::atomic<HWND> gRequestHwnd = nullptr; // NOLINT
std::atomic<ULONGLONG> gRequestAt = 0;    // NOLINT
} // namespace

ForegroundRequest lastForegroundRequest() { return {.hwnd = gRequestHwnd.load(), .at = gRequestAt.load()}; }

bool forceForegroundWindow(HWND hwnd) {
	if (hwnd == nullptr) return false;
	gRequestHwnd.store(GetAncestor(hwnd, GA_ROOT));
	gRequestAt.store(GetTickCount64());
	if (GetForegroundWindow() == hwnd) return true;
	if (SetForegroundWindow(hwnd)) return true;
	if (keys::sendKey(keys::MASK_KEY) && SetForegroundWindow(hwnd)) return true;

	INPUT input {};
	input.type = INPUT_MOUSE;
	input.mi.dwFlags = MOUSEEVENTF_MOVE;
	if (SendInput(1, &input, sizeof(input)) == 1 && SetForegroundWindow(hwnd)) return true;

	auto* foreground = GetForegroundWindow();
	// Windows blocks all of the above while a more elevated window is in front; the elevated helper can do it.
	if (foreground != nullptr && isMoreElevated(foreground)
	    && elevated::setForeground(hwnd, keys::MASK_KEY, keys::INJECTION_MARKER))
	{
		return true;
	}
	auto foregroundThread =
	    foreground == nullptr ? 0 : GetWindowThreadProcessId(foreground, nullptr);
	auto ownThread = GetCurrentThreadId();

	if (foregroundThread == 0 || foregroundThread == ownThread) return false;
	if (IsHungAppWindow(foreground)) return false;

	if (!AttachThreadInput(ownThread, foregroundThread, TRUE)) return false;
	auto ok = SetForegroundWindow(hwnd) != FALSE;
	AttachThreadInput(ownThread, foregroundThread, FALSE);

	if (ok) {
		SetFocus(hwnd);
	}

	return ok;
}

namespace {

std::atomic<DWORD> shellProcess = 0; // NOLINT
constexpr int MAX_CRASH_RESTORERS = 8;
std::atomic<void (*)()> crashRestorers[MAX_CRASH_RESTORERS] {}; // NOLINT

}

void addCrashRestorer(void (*restore)()) {
	for (auto& slot: crashRestorers) {
		void (*empty)() = nullptr;
		if (slot.load() == restore || slot.compare_exchange_strong(empty, restore)) return;
	}
}

void runCrashRestorers() {
	for (auto& slot: crashRestorers) {
		if (auto* restore = slot.load()) restore();
	}
}

void setShellProcess(DWORD pid) { shellProcess.store(pid); }

namespace {

std::wstring moduleDirectory(HMODULE module) {
	std::wstring path(MAX_PATH, L'\0');
	for (;;) {
		const auto length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
		if (length == 0) return {};
		if (length < path.size()) {
			path.resize(length);
			break;
		}
		path.resize(path.size() * 2);
	}
	return path.substr(0, path.find_last_of(L"\\/") + 1);
}

bool runsShellExecutable(DWORD pid) {
	static const auto directory = moduleDirectory(nullptr);
	auto* process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (process == nullptr) return false;
	std::wstring path(MAX_PATH, L'\0');
	auto length = static_cast<DWORD>(path.size());
	const auto ok = QueryFullProcessImageNameW(process, 0, path.data(), &length);
	CloseHandle(process);
	if (!ok) return false;
	path.resize(length);
	if (directory.empty() || path.size() <= directory.size() || _wcsnicmp(path.c_str(), directory.c_str(), directory.size()) != 0) {
		return false;
	}
	const auto name = path.substr(directory.size());
	return _wcsicmp(name.c_str(), L"qs.exe") == 0 || _wcsicmp(name.c_str(), L"qsw.exe") == 0;
}

std::mutex shellExecutableMutex;
std::unordered_map<DWORD, bool> shellExecutables;
constexpr size_t SHELL_EXECUTABLE_CACHE = 256;

}

bool isRiceportProcess(DWORD pid) {
	if (pid == 0) return false;
	if (pid == GetCurrentProcessId() || pid == shellProcess.load()) return true;
	std::lock_guard lock(shellExecutableMutex);
	if (auto found = shellExecutables.find(pid); found != shellExecutables.end()) return found->second;
	if (shellExecutables.size() >= SHELL_EXECUTABLE_CACHE) shellExecutables.clear();
	return shellExecutables[pid] = runsShellExecutable(pid);
}

LONG_PTR appStyle(HWND hwnd) {
	const auto removed = reinterpret_cast<LONG_PTR>(GetPropW(hwnd, NO_TITLE_PROP)) & (WS_CAPTION | WS_THICKFRAME); // NOLINT
	return GetWindowLongPtrW(hwnd, GWL_STYLE) | removed;
}

bool captioned(HWND hwnd) { return (appStyle(hwnd) & WS_CAPTION) == WS_CAPTION; }

bool isOwnProcessWindow(HWND hwnd) {
	if (hwnd == nullptr) return false;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	return isRiceportProcess(pid);
}

bool isShellAppWindow(HWND hwnd) {
	if (!isOwnProcessWindow(hwnd)) return false;
	const auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	return (appStyle(hwnd) & WS_THICKFRAME) != 0 && captioned(hwnd)
	    && (exStyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) == 0;
}

namespace {

DWORD tokenIntegrity(HANDLE token) {
	DWORD size = 0;
	GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
	if (size == 0) return 0;

	auto buffer = QByteArray(static_cast<qsizetype>(size), '\0');
	auto* label = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer.data());
	if (!GetTokenInformation(token, TokenIntegrityLevel, label, size, &size)) return 0;

	auto* sid = label->Label.Sid;
	auto count = *GetSidSubAuthorityCount(sid);
	if (count == 0) return 0;
	return *GetSidSubAuthority(sid, count - 1);
}

DWORD ownIntegrity() {
	static const DWORD level = []() -> DWORD {
		HANDLE token = nullptr;
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
			return SECURITY_MANDATORY_MEDIUM_RID;
		}
		auto level = tokenIntegrity(token);
		CloseHandle(token);
		return level == 0 ? SECURITY_MANDATORY_MEDIUM_RID : level;
	}();

	return level;
}

} // namespace

bool isMoreElevated(HWND hwnd) {
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	auto own = ownIntegrity();

	auto* process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (process == nullptr) return own < SECURITY_MANDATORY_HIGH_RID;

	HANDLE token = nullptr;
	auto opened = OpenProcessToken(process, TOKEN_QUERY, &token) != FALSE;
	CloseHandle(process);
	if (!opened) return own < SECURITY_MANDATORY_HIGH_RID;

	auto level = tokenIntegrity(token);
	CloseHandle(token);
	return level > own;
}

bool isProcessElevated(DWORD pid) {
	auto* process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (process == nullptr) return false;

	HANDLE token = nullptr;
	auto opened = OpenProcessToken(process, TOKEN_QUERY, &token) != FALSE;
	CloseHandle(process);
	if (!opened) return false;

	TOKEN_ELEVATION elevation {};
	DWORD size = 0;
	auto ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) != FALSE;
	CloseHandle(token);
	return ok && elevation.TokenIsElevated != 0;
}

bool isTrayHookWindow(HWND hwnd) {
	return hwnd != nullptr && GetPropW(hwnd, TRAY_HOOK_PROP) != nullptr;
}

namespace {
std::atomic<int> gTrayHookYields = 0; // NOLINT
} // namespace

bool trayHookYielding() { return gTrayHookYields.load() > 0; }

TrayHookYield::TrayHookYield() {
	if (gTrayHookYields.fetch_add(1) != 0) return;

	auto* first = FindWindowW(L"Shell_TrayWnd", nullptr);
	if (!isTrayHookWindow(first)) return;

	auto* explorer = explorerTaskbarWindow();
	if (explorer == nullptr) return;

	SetWindowPos(first, explorer, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

TrayHookYield::~TrayHookYield() { gTrayHookYields.fetch_sub(1); }

HWND explorerTaskbarWindow() {
	HWND hwnd = nullptr;
	while ((hwnd = FindWindowExW(nullptr, hwnd, L"Shell_TrayWnd", nullptr)) != nullptr) {
		if (!isTrayHookWindow(hwnd)) return hwnd;
	}
	return nullptr;
}

void applyPanelDwmAttributes(HWND hwnd) {
	if (hwnd == nullptr) return;

	auto corner = static_cast<DWM_WINDOW_CORNER_PREFERENCE>(DWMWCP_DONOTROUND);
	DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

	COLORREF border = DWMWA_COLOR_NONE;
	DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &border, sizeof(border));

	BOOL enabled = TRUE;
	DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &enabled, sizeof(enabled));
	DwmSetWindowAttribute(hwnd, DWMWA_EXCLUDED_FROM_PEEK, &enabled, sizeof(enabled));

	auto policy = static_cast<DWMNCRENDERINGPOLICY>(DWMNCRP_DISABLED);
	DwmSetWindowAttribute(hwnd, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy));

	markNonRude(hwnd);
}

void markNonRude(HWND hwnd) {
	SetPropW(hwnd, L"NonRudeHWND", reinterpret_cast<HANDLE>(TRUE)); // NOLINT
}

void setExStyleBits(HWND hwnd, LONG_PTR bits, bool enabled) {
	if (hwnd == nullptr) return;
	auto style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	auto newStyle = enabled ? (style | bits) : (style & ~bits);
	if (newStyle != style) SetWindowLongPtrW(hwnd, GWL_EXSTYLE, newStyle);
}

void prioritizeInputThread(int priority) {
	SetThreadPriority(GetCurrentThread(), priority);

	THREAD_POWER_THROTTLING_STATE state {};
	state.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
	state.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
	state.StateMask = 0;
	SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &state, sizeof(state));
}

void optOutOfProcessPowerThrottling() {
	PROCESS_POWER_THROTTLING_STATE state {};
	state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
	state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
	state.StateMask = 0;
	SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
}

} // namespace qs::windows
