#include "super_drag.hpp"
#include "elevated_helper/client.hpp"

#include "blur_layer.hpp"
#include "drag_stage.hpp"
#include "dwindle_scene.hpp"
#include <algorithm>
#include <chrono>
#include <array>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <optional>
#include <memory>
#include <future>
#include <thread>

#include <qcoreapplication.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qobject.h>
#include <qpoint.h>
#include <qpointer.h>
#include <qtimer.h>

#include "key_input.hpp"
#include "mouse_hook.hpp"
#include "scratchpad.hpp"
#include "tiling.hpp"
#include "window_motion.hpp"
#include "virtual_desktops.hpp"
#include "util.hpp"
#include "window_snap.hpp"
#include "window_tracker.hpp"

#include <dwmapi.h>

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logSuperDrag, "quickshell.windows.superdrag", QtWarningMsg);

constexpr auto MESSAGE_WINDOW_CLASS = L"QuickshellSuperDrag";

constexpr UINT WM_SD_BEGIN_MOVE = WM_APP + 1;
constexpr UINT WM_SD_BEGIN_RESIZE = WM_APP + 2;
constexpr UINT WM_SD_MOVE = WM_APP + 3;
constexpr UINT WM_SD_END = WM_APP + 4;

constexpr UINT WM_SD_STARTED = WM_APP + 1;
constexpr UINT WM_SD_TILED_RESIZE = WM_APP + 2;
constexpr UINT WM_SD_ENDED = WM_APP + 3;
constexpr UINT WM_SD_WHEEL = WM_APP + 4;
constexpr UINT WM_SD_SPECIAL = WM_APP + 20;
constexpr UINT WM_SD_MEDIA = WM_APP + 21;
constexpr UINT WM_SD_WORKSPACE_WHEEL = WM_APP + 5;
constexpr UINT WM_SD_HOVER = WM_APP + 6;
constexpr UINT WM_SD_STAGE = WM_APP + 7;
constexpr UINT WM_SD_UNSTAGE = WM_APP + 8;
constexpr UINT WM_SD_ASK = WM_APP + 22;
constexpr int REFOCUS_AFTER_CLOSE_MS = 100;

constexpr LPARAM FLAG_RESIZE = 1;
constexpr LPARAM FLAG_LEFT = 2;
constexpr LPARAM FLAG_TOP = 4;

constexpr LRESULT STARTED_TILED_RESIZE = 1;
constexpr LRESULT STARTED_WATCHED = 2;
constexpr LRESULT STARTED_TILED_MOVE = 4;
constexpr LRESULT STARTED_CENTER = 8;
// The window is already raised, as high as it goes: right under the shell's panels.
constexpr LRESULT STARTED_RAISED = 1 << 6;
// How long the copy waits at most for the scene after a drop.
constexpr int UNSTAGE_LIMIT_MS = 200;
constexpr int UNSTAGE_EVERY_MS = 4;
constexpr double CENTER_MS = 300;
constexpr DWORD CENTER_STEP_MS = 7;

double emphasizedDecel(double x) {
	if (x <= 0) return 0;
	if (x >= 1) return 1;
	auto axis = [](double a, double b, double t) {
		auto u = 1.0 - t;
		return 3 * u * u * t * a + 3 * u * t * t * b + t * t * t;
	};
	auto low = 0.0;
	auto high = 1.0;
	for (auto i = 0; i < 30; i++) {
		auto mid = (low + high) / 2;
		if (axis(0.05, 0.1, mid) < x) low = mid;
		else high = mid;
	}
	return axis(0.7, 1.0, (low + high) / 2);
}

constexpr UINT GUI_TIMEOUT_MS = 250;
constexpr DWORD IN_FLIGHT_TIMEOUT_MS = 50;
constexpr DWORD RETRY_MS = 4;
constexpr DWORD SETTLE_TIMEOUT_MS = 150;
constexpr DWORD SETTLE_STEP_MS = 5;
constexpr DWORD STAGED_ARRIVAL_MS = 1000;
constexpr LONG CLAMP_SLACK = 32;
constexpr DWORD ELEVATION_CACHE_MS = 2000;
constexpr DWORD WHEEL_RESET_MS = 400;

constexpr UINT POS_FLAGS = SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;

static_assert(sizeof(LPARAM) >= sizeof(uint64_t));

std::atomic<bool> gEnabled = false;      // NOLINT
std::atomic<bool> gSuspended = false;    // NOLINT
std::atomic<DWORD> gWorkerId = 0;        // NOLINT
std::atomic<bool> gWorkerStop = false;   // NOLINT
std::atomic<HWND> gGuiWindow = nullptr;  // NOLINT
std::atomic<uint64_t> gCursor = 0;       // NOLINT
std::atomic<bool> gMovePending = false;  // NOLINT
std::atomic<uint64_t> gTiledDelta = 0;   // NOLINT
std::atomic<bool> gTiledPending = false; // NOLINT
std::atomic<bool> gWheelColumns = false; // NOLINT
std::atomic<bool> gWheelWorkspaces = false; // NOLINT
std::atomic<bool> gFocusFollows = false;    // NOLINT
std::atomic<bool> gHoverPending = false;    // NOLINT
std::atomic<int> gSnapGapsIn = 0;           // NOLINT
std::atomic<int> gSnapGapsOut = 0;          // NOLINT

struct HookState {
	bool active = false;
	bool resize = false;
	WPARAM down = WM_LBUTTONDOWN;
	WPARAM up = WM_LBUTTONUP;
	WORD side = 0;
	DWORD elevationPid = 0;
	DWORD elevationTime = 0;
	bool elevated = false;
	qint32 wheel = 0;
	DWORD wheelTime = 0;
};

HookState gHook; // NOLINT

uint64_t pack(LONG x, LONG y) {
	return (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) | static_cast<uint32_t>(y);
}

uint64_t pack(POINT point) { return pack(point.x, point.y); }

POINT unpack(uint64_t value) {
	return POINT {
	    .x = static_cast<LONG>(static_cast<int32_t>(static_cast<uint32_t>(value >> 32))),
	    .y = static_cast<LONG>(static_cast<int32_t>(static_cast<uint32_t>(value))),
	};
}

LONG widthOf(const RECT& rect) { return rect.right - rect.left; }
LONG heightOf(const RECT& rect) { return rect.bottom - rect.top; }

bool isDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

bool superAlone() {
	if (!isDown(VK_LWIN) && !isDown(VK_RWIN)) return false;
	return !isDown(VK_CONTROL) && !isDown(VK_MENU) && !isDown(VK_SHIFT);
}

bool isShellWindow(HWND hwnd) {
	static constexpr std::array<const wchar_t*, 13> CLASSES {
	    L"Progman",
	    L"WorkerW",
	    L"Shell_TrayWnd",
	    L"Shell_SecondaryTrayWnd",
	    L"NotifyIconOverflowWindow",
	    L"TopLevelWindowForOverflowXamlIsland",
	    L"Windows.UI.Core.CoreWindow",
	    L"XamlExplorerHostIslandWindow",
	    L"Windows.Internal.Shell.TabProxyWindow",
	    L"MultitaskingViewFrame",
	    L"TaskListThumbnailWnd",
	    L"Shell_InputSwitchTopLevelWindow",
	    L"#32768",
	};

	std::array<wchar_t, 128> name {};
	if (GetClassNameW(hwnd, name.data(), static_cast<int>(name.size())) == 0) return true;

	return std::ranges::any_of(CLASSES, [&name](const wchar_t* cls) {
		return std::wcscmp(name.data(), cls) == 0;
	});
}

bool coversMonitor(HWND hwnd) {
	RECT rect {};
	if (!GetWindowRect(hwnd, &rect)) return false;

	MONITORINFO info {};
	info.cbSize = sizeof(info);
	if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info)) return false;

	const auto& monitor = info.rcMonitor;
	return rect.left <= monitor.left && rect.top <= monitor.top && rect.right >= monitor.right
	    && rect.bottom >= monitor.bottom;
}

bool isElevatedCached(HWND hwnd) {
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	auto now = GetTickCount();

	if (pid != 0 && pid == gHook.elevationPid && now - gHook.elevationTime < ELEVATION_CACHE_MS) {
		return gHook.elevated;
	}

	gHook.elevated = isMoreElevated(hwnd);
	gHook.elevationPid = pid;
	gHook.elevationTime = now;
	return gHook.elevated;
}

HWND dragTarget(POINT point) {
	auto* hit = WindowFromPhysicalPoint(point);
	auto* nativeWindow = hit == nullptr ? nullptr : GetAncestor(hit, GA_ROOT);
	const auto sceneWindow = DwindleScene::windowAt(point, nativeWindow);
	auto* hwnd = sceneWindow.has_value() ? *sceneWindow : WindowMotion::instance()->windowAt(point);
	if (!sceneWindow.has_value() && hwnd == nullptr) hwnd = nativeWindow;
	if (hwnd == nullptr) return nullptr;
	if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return nullptr;

	auto style = appStyle(hwnd);
	auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	if ((style & WS_CHILD) != 0) return nullptr;
	if (isOwnProcessWindow(hwnd) && (exStyle & WS_EX_NOACTIVATE) != 0) return nullptr;

	auto caption = captioned(hwnd);
	if (!caption && (style & WS_THICKFRAME) == 0) return nullptr;
	if ((exStyle & WS_EX_TOOLWINDOW) != 0 && (exStyle & WS_EX_APPWINDOW) == 0) return nullptr;

	auto maximized = IsZoomed(hwnd) != FALSE;
	if (isShellWindow(hwnd)) return nullptr;

	DWORD cloaked = 0;
	DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
	if (cloaked != 0) return nullptr;

	if (!maximized && coversMonitor(hwnd)) return nullptr;
	if (isElevatedCached(hwnd) && !elevated::available()) return nullptr;

	return hwnd;
}

bool postWorker(UINT message, WPARAM wParam, LPARAM lParam) {
	auto id = gWorkerId.load();
	return id != 0 && PostThreadMessageW(id, message, wParam, lParam) != FALSE;
}

struct Drag {
	HWND hwnd = nullptr;
	bool alive = false;
	bool notified = false;
	bool resize = false;
	bool tiled = false;
	bool watched = false;
	bool snaps = false;
	bool held = false;
	bool left = false;
	bool top = false;
	bool inFlight = false;
	bool dirty = false;
	bool centering = false;
	// The window is a copy on the drag stage while it moves; the real one moves on release.
	bool staged = false;
	std::chrono::steady_clock::time_point centerStart;
	DWORD sentAt = 0;
	POINT start {};
	POINT last {};
	RECT origin {};
	RECT requested {};
	RECT before {};
	LONG minWidth = 1;
	LONG minHeight = 1;
	LONG maxWidth = LONG_MAX;
	LONG maxHeight = LONG_MAX;
	QList<QRect> snapWindows;
	QMargins frameInsets;
};

QRect asQRect(const RECT& rect) { return {rect.left, rect.top, widthOf(rect), heightOf(rect)}; }

RECT toRect(const QRect& rect) {
	return {rect.x(), rect.y(), rect.x() + rect.width(), rect.y() + rect.height()};
}

RECT frameOf(HWND hwnd) {
	RECT frame {};
	auto hr = DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame));
	if (FAILED(hr) && GetWindowRect(hwnd, &frame) == FALSE) return {};
	return frame;
}

void prepareSnap(Drag& drag) {
	RECT raw {};
	if (!GetWindowRect(drag.hwnd, &raw)) return;
	auto frame = frameOf(drag.hwnd);
	drag.frameInsets = QMargins(
	    frame.left - raw.left,
	    frame.top - raw.top,
	    raw.right - frame.right,
	    raw.bottom - frame.bottom
	);

	EnumWindows(
	    [](HWND hwnd, LPARAM param) -> BOOL {
		    auto* drag = reinterpret_cast<Drag*>(param);
		    if (hwnd == drag->hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
		    if (isOwnProcessWindow(hwnd) || isShellWindow(hwnd)) return TRUE;

		    auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
		    if ((exStyle & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) != 0) return TRUE;
		    DWORD cloaked = 0;
		    DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
		    if (cloaked != 0 || coversMonitor(hwnd)) return TRUE;

		    auto frame = asQRect(frameOf(hwnd));
		    if (!frame.isEmpty()) drag->snapWindows.append(frame);
		    return TRUE;
	    },
	    reinterpret_cast<LPARAM>(&drag)
	);
	drag.snaps = true;
}

RECT snapped(const Drag& drag, const RECT& target) {
	auto rects = monitorRects(MonitorFromRect(&target, MONITOR_DEFAULTTONEAREST));
	if (!rects.valid) return target;

	auto dpi = GetDpiForWindow(drag.hwnd);
	auto area = SnapArea {
	    .windows = drag.snapWindows,
	    .work = rects.work,
	    .reserved = QMargins(
	        rects.work.left() - rects.monitor.left(),
	        rects.work.top() - rects.monitor.top(),
	        rects.monitor.right() - rects.work.right(),
	        rects.monitor.bottom() - rects.work.bottom()
	    ),
	    .scale = dpi == 0 ? 1 : static_cast<double>(dpi) / USER_DEFAULT_SCREEN_DPI,
	    .gapsIn = gSnapGapsIn.load(),
	    .gapsOut = gSnapGapsOut.load(),
	};

	auto frame = asQRect(target).marginsRemoved(drag.frameInsets);
	if (drag.resize) {
		auto edges = SnapEdges {
		    .left = drag.left,
		    .right = !drag.left,
		    .top = drag.top,
		    .bottom = !drag.top,
		};
		frame = snapResized(frame, area, edges);
	} else {
		frame = snapMoved(frame, area);
	}
	return toRect(frame.marginsAdded(drag.frameInsets));
}

template <typename Predicate>
bool settle(Predicate done) {
	auto start = GetTickCount();

	while (!done()) {
		if (GetTickCount() - start >= SETTLE_TIMEOUT_MS) return false;
		Sleep(SETTLE_STEP_MS);
	}

	return true;
}

void setRect(HWND hwnd, const RECT& rect) {
	elevated::setWindowPos(hwnd, nullptr, rect.left, rect.top, widthOf(rect), heightOf(rect), POS_FLAGS);
}

void setPosition(HWND hwnd, LONG x, LONG y) {
	elevated::setWindowPos(hwnd, nullptr, x, y, 0, 0, POS_FLAGS | SWP_NOSIZE);
}

bool matchesRequest(const Drag& drag, const RECT& actual) {
	if (drag.resize) return EqualRect(&actual, &drag.requested) != FALSE;
	return actual.left == drag.requested.left && actual.top == drag.requested.top;
}

void send(Drag& drag, const RECT& target) {
	if (drag.staged && !drag.resize) {
		drag.requested = target;
		drag.inFlight = false;
		drag_stage::move(drag.hwnd, target);
		return;
	}
	if (!GetWindowRect(drag.hwnd, &drag.before)) drag.before = drag.requested;
	drag.requested = target;
	drag.inFlight = true;
	drag.sentAt = GetTickCount();

	if (drag.resize) setRect(drag.hwnd, target);
	else setPosition(drag.hwnd, target.left, target.top);
}

bool stillInFlight(const Drag& drag) {
	if (!drag.inFlight || GetTickCount() - drag.sentAt >= IN_FLIGHT_TIMEOUT_MS) return false;

	RECT actual {};
	if (!GetWindowRect(drag.hwnd, &actual)) return false;
	return EqualRect(&actual, &drag.before) != FALSE && !matchesRequest(drag, actual);
}

bool restoreUnderCursor(Drag& drag) {
	WINDOWPLACEMENT placement {};
	placement.length = sizeof(placement);
	if (!GetWindowPlacement(drag.hwnd, &placement)) return false;

	auto width = widthOf(placement.rcNormalPosition);
	auto height = heightOf(placement.rcNormalPosition);
	if (width <= 0 || height <= 0) return false;

	auto frame = drag.origin;
	auto hr = DwmGetWindowAttribute(drag.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame));
	if (FAILED(hr)) frame = drag.origin;

	auto frameWidth = std::max(widthOf(frame), LONG(1));
	auto frameHeight = std::max(heightOf(frame), LONG(1));
	auto ratio = std::clamp(static_cast<double>(drag.start.x - frame.left) / frameWidth, 0.0, 1.0);
	auto offsetY = std::clamp(drag.start.y - frame.top, LONG(0), frameHeight);
	auto scaledY = std::lround(static_cast<double>(offsetY) / frameHeight * height);
	auto grabY = offsetY < height / 2 ? offsetY : static_cast<LONG>(scaledY);

	auto left = drag.start.x - static_cast<LONG>(std::lround(ratio * width));
	auto top = drag.start.y - grabY;

	elevated::showWindowAsync(drag.hwnd, SW_SHOWNOACTIVATE);
	if (!settle([&drag]() { return IsZoomed(drag.hwnd) == FALSE; })) return false;

	drag.origin = RECT {.left = left, .top = top, .right = left + width, .bottom = top + height};
	send(drag, drag.origin);
	return true;
}

struct Question {
	UINT message = 0;
	HWND window = nullptr;
	LPARAM param = 0;
	std::promise<LRESULT> answer;
};

// Asks the GUI thread and waits for the answer, if it comes in time. Posted, never sent: a sent message is taken
// in the middle of whatever that thread is doing whenever it waits on another window, and a drag that begins while
// the layout is being applied or the scene built takes windows away from under them.
std::optional<LRESULT> ask(HWND gui, UINT message, HWND window, LPARAM param) {
	auto question = std::make_shared<Question>();
	question->message = message;
	question->window = window;
	question->param = param;
	auto answer = question->answer.get_future();
	auto holder = std::make_unique<std::shared_ptr<Question>>(question);
	if (PostMessageW(gui, WM_SD_ASK, 0, reinterpret_cast<LPARAM>(holder.get())) == FALSE) return std::nullopt;
	holder.release(); // NOLINT(bugprone-unused-return-value): the GUI thread owns it now
	if (answer.wait_for(std::chrono::milliseconds(GUI_TIMEOUT_MS)) != std::future_status::ready) return std::nullopt;
	return answer.get();
}

void beginDrag(Drag& drag, HWND hwnd, bool resize, POINT point) {
	keys::sendKey(keys::MASK_KEY);

	drag = Drag();
	drag.hwnd = hwnd;
	drag.resize = resize;
	drag.start = point;
	drag.last = point;

	if (!GetWindowRect(hwnd, &drag.origin)) return;
	drag.requested = drag.origin;

	auto maximized = IsZoomed(hwnd) != FALSE;
	auto sizable = (appStyle(hwnd) & WS_THICKFRAME) != 0;

	qCDebug(logSuperDrag) << (resize ? "Resize" : "Move") << "drag of" << hwnd << "from" << point.x
	                      << point.y << "maximized" << maximized << "sizable" << sizable;

	if (resize && (maximized || !sizable)) return;

	drag.left = point.x < drag.origin.left + widthOf(drag.origin) / 2;
	drag.top = point.y < drag.origin.top + heightOf(drag.origin) / 2;

	auto dpi = GetDpiForWindow(hwnd);
	if (dpi == 0) dpi = USER_DEFAULT_SCREEN_DPI;

	drag.minWidth = std::clamp(
	    static_cast<LONG>(GetSystemMetricsForDpi(SM_CXMINTRACK, dpi)),
	    LONG(1),
	    std::max(widthOf(drag.origin), LONG(1))
	);
	drag.minHeight = std::clamp(
	    static_cast<LONG>(GetSystemMetricsForDpi(SM_CYMINTRACK, dpi)),
	    LONG(1),
	    std::max(heightOf(drag.origin), LONG(1))
	);
	drag.maxWidth =
	    std::max(static_cast<LONG>(GetSystemMetricsForDpi(SM_CXMAXTRACK, dpi)), drag.minWidth);
	drag.maxHeight =
	    std::max(static_cast<LONG>(GetSystemMetricsForDpi(SM_CYMAXTRACK, dpi)), drag.minHeight);

	auto tiledMove = false;
	auto raised = false;
	if (auto* gui = gGuiWindow.load()) {
		auto flags =
		    (resize ? FLAG_RESIZE : 0) | (drag.left ? FLAG_LEFT : 0) | (drag.top ? FLAG_TOP : 0);
		const auto answer = ask(gui, WM_SD_STARTED, hwnd, flags);
		const auto sent = answer.has_value();
		const auto result = answer.value_or(0);

		drag.notified = true;
		if (sent) {
			drag.tiled = (result & STARTED_TILED_RESIZE) != 0;
			drag.watched = (result & STARTED_WATCHED) != 0;
			tiledMove = (result & STARTED_TILED_MOVE) != 0;
			raised = (result & STARTED_RAISED) != 0;
			drag.centering = tiledMove && (result & STARTED_CENTER) != 0;
			drag.centerStart = std::chrono::steady_clock::now();
		}

		if (GetWindowRect(hwnd, &drag.origin)) drag.requested = drag.origin;
		qCDebug(logSuperDrag) << "Shell answered" << sent << "tiled" << drag.tiled << "watched"
		                      << drag.watched;
	}

	if (!drag.tiled && !raised) {
		constexpr UINT raiseFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
		auto topmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
		elevated::setWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, raiseFlags);
		if (!topmost) elevated::setWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, raiseFlags);
	}

	if (maximized && !restoreUnderCursor(drag)) return;
	if (!drag.tiled && !tiledMove && !maximized) prepareSnap(drag);
	SetPropW(hwnd, L"qs.drag", reinterpret_cast<HANDLE>(1)); // NOLINT(performance-no-int-to-ptr)
	drag.alive = true;

	if (!resize && !drag.tiled) {
		if (auto* gui = gGuiWindow.load()) {
			if (const auto staged = ask(gui, WM_SD_STAGE, hwnd, 0)) drag.staged = *staged != 0;
			// Too late: the window moves for real, so a stage built after this must not stay over it.
			else PostMessageW(gui, WM_SD_UNSTAGE, reinterpret_cast<WPARAM>(hwnd), 0);
		}
		if (drag.staged) GetWindowRect(hwnd, &drag.requested);
		qCDebug(logSuperDrag) << "Stage for" << hwnd << "answered" << drag.staged;
	}
}

void learnLimits(Drag& drag) {
	if (!drag.left && !drag.top) return;

	RECT actual {};
	if (!GetWindowRect(drag.hwnd, &actual)) return;

	auto learn = [](LONG wanted, LONG got, LONG& minimum, LONG& maximum) {
		if (got - wanted > CLAMP_SLACK) minimum = std::max(minimum, got);
		else if (wanted - got > CLAMP_SLACK) maximum = std::min(maximum, got);
	};

	if (drag.left && actual.left == drag.requested.left) {
		learn(widthOf(drag.requested), widthOf(actual), drag.minWidth, drag.maxWidth);
	}

	if (drag.top && actual.top == drag.requested.top) {
		learn(heightOf(drag.requested), heightOf(actual), drag.minHeight, drag.maxHeight);
	}
}

RECT resizedRect(const Drag& drag, LONG dx, LONG dy) {
	auto rect = drag.origin;

	auto width = std::clamp(
	    widthOf(rect) + (drag.left ? -dx : dx),
	    drag.minWidth,
	    std::max(drag.minWidth, drag.maxWidth)
	);
	auto height = std::clamp(
	    heightOf(rect) + (drag.top ? -dy : dy),
	    drag.minHeight,
	    std::max(drag.minHeight, drag.maxHeight)
	);

	if (drag.left) rect.left = rect.right - width;
	else rect.right = rect.left + width;

	if (drag.top) rect.top = rect.bottom - height;
	else rect.bottom = rect.top + height;

	return rect;
}

void updateDrag(Drag& drag, POINT point, bool force) {
	if (!drag.alive) return;

	drag.last = point;
	auto dx = point.x - drag.start.x;
	auto dy = point.y - drag.start.y;

	if (drag.tiled) {
		gTiledDelta.store(pack(dx, dy));
		auto* gui = gGuiWindow.load();

		if (gui != nullptr && !gTiledPending.exchange(true)) {
			if (!PostMessageW(gui, WM_SD_TILED_RESIZE, 0, 0)) gTiledPending.store(false);
		}

		return;
	}

	auto target = drag.origin;

	if (drag.resize) {
		learnLimits(drag);
		target = resizedRect(drag, dx, dy);
	} else if (drag.centering) {
		auto progress = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - drag.centerStart).count()
		              / CENTER_MS;
		auto eased = emphasizedDecel(progress);
		auto width = widthOf(drag.origin);
		auto height = heightOf(drag.origin);
		auto grabX = static_cast<double>(drag.start.x - drag.origin.left);
		auto grabY = static_cast<double>(drag.start.y - drag.origin.top);
		auto hotX = grabX + (width / 2.0 - grabX) * eased;
		auto hotY = grabY + (height / 2.0 - grabY) * eased;
		target.left = point.x - std::lround(hotX);
		target.top = point.y - std::lround(hotY);
		target.right = target.left + width;
		target.bottom = target.top + height;
		if (progress >= 1) {
			drag.centering = false;
			drag.origin = target;
			drag.start = point;
		}
	} else {
		OffsetRect(&target, dx, dy);

		RECT current {};
		auto originWidth = widthOf(drag.origin);
		auto originHeight = heightOf(drag.origin);
		if (GetWindowRect(drag.hwnd, &current) && originWidth > 0 && originHeight > 0
		    && (widthOf(current) != originWidth || heightOf(current) != originHeight))
		{
			auto fx = static_cast<double>(drag.start.x - drag.origin.left) / originWidth;
			auto fy = static_cast<double>(drag.start.y - drag.origin.top) / originHeight;
			target.left = point.x - std::lround(fx * widthOf(current));
			target.top = point.y - std::lround(fy * heightOf(current));
			target.right = target.left + widthOf(current);
			target.bottom = target.top + heightOf(current);
		}
	}

	if (drag.snaps) {
		auto wanted = target;
		target = snapped(drag, wanted);
		auto held = EqualRect(&wanted, &target) == FALSE;
		if (held && !drag.held) qCDebug(logSuperDrag) << "Snapped" << drag.hwnd << "to" << asQRect(target);
		drag.held = held;
	}

	if (matchesRequest(drag, target)) {
		drag.dirty = false;
		return;
	}

	if (!force && stillInFlight(drag)) {
		drag.dirty = true;
		return;
	}

	drag.dirty = false;
	send(drag, target);
}

void anchorResized(Drag& drag) {
	if (!drag.left && !drag.top) return;

	RECT actual {};
	if (!GetWindowRect(drag.hwnd, &actual)) return;
	if (drag.left && actual.left != drag.requested.left) return;
	if (drag.top && actual.top != drag.requested.top) return;

	auto x = drag.left ? drag.origin.right - widthOf(actual) : actual.left;
	auto y = drag.top ? drag.origin.bottom - heightOf(actual) : actual.top;
	if (x == actual.left && y == actual.top) return;

	setPosition(drag.hwnd, x, y);
	if (!drag.watched) return;

	auto* hwnd = drag.hwnd;
	settle([hwnd, x, y]() {
		RECT rect {};
		return !GetWindowRect(hwnd, &rect) || (rect.left == x && rect.top == y);
	});
}

void finishDrag(Drag& drag) {
	if (drag.alive && drag.staged) {
		// The real window takes the copy's place once, then the stage can go.
		RECT actual {};
		// Waited for in full: a move still queued when the tiling places the window would land after it.
		if (GetWindowRect(drag.hwnd, &actual) && (actual.left != drag.requested.left || actual.top != drag.requested.top)) {
			setPosition(drag.hwnd, drag.requested.left, drag.requested.top);
			const auto start = GetTickCount();
			auto arrived = false;
			while (!arrived && GetTickCount() - start < STAGED_ARRIVAL_MS) {
				RECT now {};
				arrived = !GetWindowRect(drag.hwnd, &now) || (now.left == drag.requested.left && now.top == drag.requested.top);
				if (!arrived) Sleep(SETTLE_STEP_MS);
			}
			qCDebug(logSuperDrag) << "Real window" << drag.hwnd << (arrived ? "took the copy's place in" : "still away after")
			                      << GetTickCount() - start << "ms";
		}
	} else if (drag.alive && !drag.tiled && (drag.watched || drag.resize)) {
		settle([&drag]() {
			RECT actual {};
			return !GetWindowRect(drag.hwnd, &actual) || matchesRequest(drag, actual);
		});

		if (drag.resize) anchorResized(drag);
	}

	if (drag.hwnd != nullptr) RemovePropW(drag.hwnd, L"qs.drag");

	if (drag.notified) {
		if (auto* gui = gGuiWindow.load()) {
			auto delta = pack(drag.last.x - drag.start.x, drag.last.y - drag.start.y);
			auto target = reinterpret_cast<WPARAM>(drag.hwnd);
			PostMessageW(gui, WM_SD_ENDED, target, static_cast<LPARAM>(delta));
		}
	} else if (drag.staged) {
		if (auto* gui = gGuiWindow.load()) PostMessageW(gui, WM_SD_ENDED, reinterpret_cast<WPARAM>(drag.hwnd), 0);
	}

	drag = Drag();
}

} // namespace

SuperDragManager* SuperDragManager::instance() {
	static QPointer<SuperDragManager> manager; // NOLINT

	if (manager.isNull()) {
		manager = new SuperDragManager(QCoreApplication::instance());
	}

	return manager.data();
}

SuperDragManager::SuperDragManager(QObject* parent): QObject(parent) {
	this->unstageTimer.setInterval(UNSTAGE_EVERY_MS);
	this->unstageTimer.setTimerType(Qt::PreciseTimer);
	QObject::connect(&this->unstageTimer, &QTimer::timeout, this, &SuperDragManager::unstage);
	QTimer::singleShot(0, this, [this] {
		auto* tracker = WindowTracker::instance();
		QObject::connect(tracker, &WindowTracker::moveSizeStarted, this, [this](TrackedWindow* window) {
			this->onNativeDragStarted(window->hwnd());
		});
		QObject::connect(tracker, &WindowTracker::moveSizeEnded, this, [this](TrackedWindow* window) {
			this->onNativeDragEnded(window->hwnd());
		});
	});

	WNDCLASSW wndClass {};
	wndClass.lpfnWndProc = &SuperDragManager::messageWindowProc;
	wndClass.hInstance = GetModuleHandleW(nullptr);
	wndClass.lpszClassName = MESSAGE_WINDOW_CLASS;
	RegisterClassW(&wndClass);

	this->messageWindow = CreateWindowExW(
	    0,
	    MESSAGE_WINDOW_CLASS,
	    L"",
	    0,
	    0,
	    0,
	    0,
	    0,
	    HWND_MESSAGE,
	    nullptr,
	    wndClass.hInstance,
	    nullptr
	);

	if (this->messageWindow == nullptr) {
		qCWarning(logSuperDrag) << "Failed to create the message window,"
		                        << "tiling won't follow Super drags.";
	}

	gGuiWindow.store(this->messageWindow);

	QObject::connect(WindowTracker::instance(), &WindowTracker::windowRemoved, this, [this]() {
		if (!this->mFocusFollowsMouse) return;
		QTimer::singleShot(REFOCUS_AFTER_CLOSE_MS, this, [this]() {
			POINT cursor {};
			if (this->mFocusFollowsMouse && GetCursorPos(&cursor)) this->onHover(cursor, true);
		});
	});
}

SuperDragManager::~SuperDragManager() {
	gEnabled.store(false);
	gGuiWindow.store(nullptr);
	this->stopWorker();

	if (this->messageWindow != nullptr) {
		DestroyWindow(this->messageWindow);
		this->messageWindow = nullptr;
	}
}

void SuperDragManager::setEnabled(bool enabled) {
	if (enabled == this->mEnabled) return;

	if (enabled && !this->startWorker()) {
		qCWarning(logSuperDrag) << "Failed to start the drag thread, Super drags are unavailable.";
		return;
	}

	this->mEnabled = enabled;
	gEnabled.store(enabled);

	auto* shell = MouseHook::instance();

	if (enabled) {
		shell->acquire();
		if (!shell->active()) {
			qCWarning(logSuperDrag) << "Mouse hook unavailable, Super drags won't work.";
		}
	} else {
		shell->release();
	}

	emit this->enabledChanged();
}

void SuperDragManager::setSuspended(bool suspended) { gSuspended.store(suspended); }

void SuperDragManager::setWheelColumns(bool enabled) {
	if (enabled == this->wheelColumns) return;
	this->wheelColumns = enabled;
	gWheelColumns.store(enabled);

	auto* shell = MouseHook::instance();
	if (enabled) shell->acquire();
	else shell->release();
}

void SuperDragManager::setWorkspaceWheel(std::function<void(int, WheelBind)> handler) {
	auto had = static_cast<bool>(this->workspaceWheel);
	this->workspaceWheel = std::move(handler);
	auto has = static_cast<bool>(this->workspaceWheel);
	if (had == has) return;
	gWheelWorkspaces.store(has);

	auto* shell = MouseHook::instance();
	if (has) shell->acquire();
	else shell->release();
}

void SuperDragManager::setFocusFollowsMouse(bool enabled) {
	if (enabled == this->mFocusFollowsMouse) return;
	this->mFocusFollowsMouse = enabled;
	gFocusFollows.store(enabled);

	auto* shell = MouseHook::instance();
	if (enabled) shell->acquire();
	else shell->release();
	emit this->focusFollowsMouseChanged();
}

namespace {
bool isMotionCover(HWND hwnd) {
	wchar_t cls[64] {};
	if (GetClassNameW(hwnd, cls, 64) == 0) return false;
	return wcscmp(cls, L"QuickshellWindowMotion") == 0 || wcscmp(cls, L"QuickshellWindowPop") == 0
	    || wcscmp(cls, L"QuickshellMotionSnapshot") == 0;
}

bool shellAppWindow(HWND hwnd) {
	if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr) return false;
	auto style = appStyle(hwnd);
	auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	return (style & WS_THICKFRAME) != 0 && captioned(hwnd)
	    && (exStyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) == 0;
}
} // namespace

void SuperDragManager::onHover(POINT point, bool byLayout) {
	auto* hit = WindowFromPoint(point);
	auto* root = hit != nullptr ? GetAncestor(hit, GA_ROOT) : nullptr;
	if (!byLayout && root != nullptr && isOwnProcessWindow(root) && shellAppWindow(root)) {
		auto* foreground = GetForegroundWindow();
		if (root == foreground) return;
		if (foreground != nullptr && !isOwnProcessWindow(foreground)) {
			GUITHREADINFO gui {.cbSize = sizeof(GUITHREADINFO)};
			if (GetGUIThreadInfo(GetWindowThreadProcessId(foreground, nullptr), &gui)) {
				constexpr DWORD busy = GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE | GUI_INMOVESIZE;
				if ((gui.flags & busy) != 0 || gui.hwndCapture != nullptr) return;
			}
			auto* tiling = TilingManager::active();
			auto* focused = WindowTracker::instance()->windowFor(foreground);
			if (focused != nullptr && (tiling == nullptr || !tiling->isTiled(focused))) return;
		}
		auto* desktops = VirtualDesktops::instance();
		if (desktops->shownIndex() != desktops->currentIndex()) return;
		forceForegroundWindow(root);
		return;
	}
	if (root != nullptr && isOwnProcessWindow(root) && !isMotionCover(root)) return;

	auto* hitWindow = root != nullptr ? WindowTracker::instance()->windowFor(root) : nullptr;
	auto* tiling = TilingManager::active();
	if (byLayout && tiling != nullptr && (hitWindow == nullptr || tiling->isTiled(hitWindow))) {
		if (auto* tile = tiling->tileAt(QPoint(point.x, point.y))) root = tile->hwnd();
		else if (hitWindow == nullptr) return;
	}
	if (byLayout) {
		qCDebug(logSuperDrag) << "Refocus after close: under the pointer" << root << "foreground"
		                      << GetForegroundWindow();
	}
	if (root == nullptr || isOwnProcessWindow(root)) return;

	auto* foreground = GetForegroundWindow();
	if (root == foreground) return;
	if (foreground != nullptr) {
		if (isOwnProcessWindow(foreground)) return;
		if (GetAncestor(foreground, GA_ROOTOWNER) == root) return;
		if (WindowTracker::instance()->windowFor(foreground) == nullptr) {
			DWORD foregroundPid = 0;
			DWORD rootPid = 0;
			GetWindowThreadProcessId(foreground, &foregroundPid);
			GetWindowThreadProcessId(root, &rootPid);
			if (foregroundPid == rootPid) return;
		}
		GUITHREADINFO gui {.cbSize = sizeof(GUITHREADINFO)};
		if (GetGUIThreadInfo(GetWindowThreadProcessId(foreground, nullptr), &gui)) {
			constexpr DWORD busy = GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE | GUI_INMOVESIZE;
			if ((gui.flags & busy) != 0 || gui.hwndCapture != nullptr) return;
		}
	}

	auto* window = WindowTracker::instance()->windowFor(root);
	if (window == nullptr || window->minimized() || !IsWindowVisible(root)) return;
	if (tiling != nullptr && !tiling->allowsHoverFocus(window)) return;

	auto floating = [tiling](TrackedWindow* w) { return tiling == nullptr || !tiling->isTiled(w); };
	auto* focused = WindowTracker::instance()->windowFor(foreground);
	if (focused != nullptr && floating(focused) && floating(window)) return;

	auto* scratchpad = Scratchpad::instance();
	if (scratchpad->shown() && !scratchpad->contains(window)) return;

	auto* desktops = VirtualDesktops::instance();
	if (desktops->shownIndex() != desktops->currentIndex()) return;

	if (tiling != nullptr) tiling->noteHoverFocus(root);
	forceForegroundWindow(root);
}

bool SuperDragManager::startWorker() {
	if (this->workerRunning) return true;

	gWorkerId.store(0);
	gWorkerStop.store(false);
	this->worker = std::thread(&SuperDragManager::workerMain);

	this->workerRunning = true;
	return true;
}

void SuperDragManager::stopWorker() {
	if (!this->workerRunning) return;

	gWorkerStop.store(true);
	auto id = gWorkerId.exchange(0);
	if (id != 0) PostThreadMessageW(id, WM_QUIT, 0, 0);

	this->worker.join();
	this->workerRunning = false;
}

void SuperDragManager::workerMain() {
	MSG msg {};
	PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	prioritizeInputThread(THREAD_PRIORITY_HIGHEST);
	gWorkerId.store(GetCurrentThreadId());
	if (gWorkerStop.load()) return;

	auto drag = Drag();

	for (;;) {
		auto timeout = drag.dirty ? RETRY_MS : drag.centering ? CENTER_STEP_MS : INFINITE;
		auto wait = MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

		if (wait == WAIT_TIMEOUT) {
			updateDrag(drag, unpack(gCursor.load()), false);
			continue;
		}

		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
			switch (msg.message) {
			case WM_QUIT: finishDrag(drag); return;
			case WM_SD_BEGIN_MOVE:
			case WM_SD_BEGIN_RESIZE:
				finishDrag(drag);
				beginDrag(
				    drag,
				    reinterpret_cast<HWND>(msg.wParam), // NOLINT(performance-no-int-to-ptr)
				    msg.message == WM_SD_BEGIN_RESIZE,
				    unpack(static_cast<uint64_t>(msg.lParam))
				);
				break;
			case WM_SD_MOVE:
				gMovePending.store(false);
				updateDrag(drag, unpack(gCursor.load()), false);
				break;
			case WM_SD_END:
				updateDrag(drag, unpack(static_cast<uint64_t>(msg.lParam)), true);
				finishDrag(drag);
				break;
			default: DispatchMessageW(&msg); break;
			}
		}
	}
}

bool SuperDragManager::onMouseHook(WPARAM message, const MSLLHOOKSTRUCT* info) {
	auto& hook = gHook;

	if (hook.active) {
		if (message == WM_MOUSEMOVE) {
			gCursor.store(pack(info->pt));
			if (!gMovePending.exchange(true) && !postWorker(WM_SD_MOVE, 0, 0)) gMovePending.store(false);
			return false;
		}

		if (message == hook.up) {
			hook.active = false;
			postWorker(WM_SD_END, 0, static_cast<LPARAM>(pack(info->pt)));
			return true;
		}

		return message == hook.down;
	}

	if (message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) {
		return SuperDragManager::onWheel(message, info);
	}

	if (message == WM_MOUSEMOVE && gFocusFollows.load(std::memory_order_relaxed)
	    && !isDown(VK_LBUTTON) && !isDown(VK_RBUTTON) && !isDown(VK_MBUTTON)
	    && !gHoverPending.exchange(true))
	{
		auto* gui = gGuiWindow.load();
		if (gui == nullptr || !PostMessageW(gui, WM_SD_HOVER, 0, static_cast<LPARAM>(pack(info->pt)))) {
			gHoverPending.store(false);
		}
	}

	const auto side = message == WM_XBUTTONDOWN || message == WM_XBUTTONUP ? HIWORD(info->mouseData) : WORD(0);
	if (message == WM_XBUTTONUP && side == hook.side && side != 0) {
		hook.side = 0;
		return true;
	}
	if (gSuspended.load(std::memory_order_relaxed)) return false;
	if (message == WM_XBUTTONDOWN) {
		auto* gui = gGuiWindow.load();
		if (!gEnabled.load(std::memory_order_relaxed) || gui == nullptr) return false;
		const auto media = (isDown(VK_LWIN) || isDown(VK_RWIN)) && isDown(VK_SHIFT) && isDown(VK_MENU)
		                && !isDown(VK_CONTROL);
		if (media) {
			const auto key = side == XBUTTON1 ? VK_MEDIA_PREV_TRACK : VK_MEDIA_NEXT_TRACK;
			if (!PostMessageW(gui, WM_SD_MEDIA, key, 0)) return false;
		} else if (side != XBUTTON1 || !superAlone() || !PostMessageW(gui, WM_SD_SPECIAL, 0, 0)) {
			return false;
		}
		hook.side = side;
		keys::noteSuperChord();
		return true;
	}

	auto resize = message == WM_RBUTTONDOWN;
	auto middle = message == WM_MBUTTONDOWN;
	if (message != WM_LBUTTONDOWN && !middle && !resize) return false;
	if (!gEnabled.load(std::memory_order_relaxed) || !superAlone()) return false;

	auto* hwnd = dragTarget(info->pt);
	if (hwnd == nullptr) return false;

	gCursor.store(pack(info->pt));

	auto begin = resize ? WM_SD_BEGIN_RESIZE : WM_SD_BEGIN_MOVE;
	if (!postWorker(begin, reinterpret_cast<WPARAM>(hwnd), static_cast<LPARAM>(pack(info->pt)))) {
		return false;
	}

	hook.active = true;
	hook.resize = resize;
	hook.down = message;
	hook.up = resize ? WM_RBUTTONUP : middle ? WM_MBUTTONUP : WM_LBUTTONUP;
	keys::noteSuperChord();
	return true;
}

bool SuperDragManager::onWheel(WPARAM message, const MSLLHOOKSTRUCT* info) {
	if (gSuspended.load(std::memory_order_relaxed)) return false;
	if (!isDown(VK_LWIN) && !isDown(VK_RWIN)) return false;

	auto horizontal = message == WM_MOUSEHWHEEL;
	auto workspaces = !horizontal && gWheelWorkspaces.load(std::memory_order_relaxed);
	if (!workspaces) {
		if (!horizontal || !gWheelColumns.load(std::memory_order_relaxed)) return false;
		if (isDown(VK_CONTROL) || isDown(VK_MENU) || isDown(VK_SHIFT)) return false;
	}

	auto* gui = gGuiWindow.load();
	if (gui == nullptr) return false;

	auto delta = static_cast<qint32>(static_cast<SHORT>(HIWORD(info->mouseData)));
	auto step = horizontal ? delta : -delta;
	auto& hook = gHook;

	if (info->time - hook.wheelTime > WHEEL_RESET_MS || (hook.wheel > 0) != (step > 0)) {
		hook.wheel = 0;
	}

	hook.wheelTime = info->time;
	hook.wheel += step;
	auto columns = hook.wheel / WHEEL_DELTA;

	if (columns != 0) {
		hook.wheel -= columns * WHEEL_DELTA;
		auto wheelMessage = WM_SD_WHEEL;
		auto target = static_cast<LPARAM>(pack(info->pt));
		if (workspaces) {
			auto bind = isDown(VK_SHIFT) || isDown(VK_MENU) ? WheelBind::MoveWindow
			          : isDown(VK_CONTROL)                  ? WheelBind::OccupiedWorkspace
			                                                : WheelBind::Workspace;
			wheelMessage = WM_SD_WORKSPACE_WHEEL;
			target = static_cast<LPARAM>(bind);
		}

		if (!PostMessageW(gui, wheelMessage, static_cast<WPARAM>(static_cast<INT_PTR>(columns)), target)) {
			hook.wheel = 0;
			return false;
		}
	}

	keys::noteSuperChord();
	return true;
}

void SuperDragManager::onHookStopped() {
	if (!gHook.active) return;
	gHook.active = false;
	postWorker(WM_SD_END, 0, static_cast<LPARAM>(gCursor.load()));
}

LRESULT CALLBACK
SuperDragManager::messageWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	auto* target = reinterpret_cast<HWND>(wParam); // NOLINT(performance-no-int-to-ptr)

	switch (msg) {
	case WM_SD_ASK: {
		const auto holder = std::unique_ptr<std::shared_ptr<Question>>(reinterpret_cast<std::shared_ptr<Question>*>(lParam)); // NOLINT(performance-no-int-to-ptr)
		const auto question = *holder;
		question->answer.set_value(
		    SuperDragManager::messageWindowProc(hwnd, question->message, reinterpret_cast<WPARAM>(question->window), question->param));
		return 0;
	}
	case WM_SD_STARTED: return SuperDragManager::instance()->onStarted(target, lParam);
	case WM_SD_TILED_RESIZE: SuperDragManager::instance()->onTiledResize(); return 0;
	case WM_SD_ENDED: SuperDragManager::instance()->onEnded(target, lParam); return 0;
	case WM_SD_STAGE:
		if (drag_stage::begin(target)) return 1;
		TilingManager::raiseForDrag(target);
		return 0;
	case WM_SD_UNSTAGE: drag_stage::end(target); return 0;
	case WM_SD_HOVER:
		gHoverPending.store(false);
		SuperDragManager::instance()->onHover(unpack(static_cast<uint64_t>(lParam)));
		return 0;
	case WM_SD_WORKSPACE_WHEEL: {
		auto* manager = SuperDragManager::instance();
		if (manager->workspaceWheel) {
			manager->workspaceWheel(static_cast<int>(static_cast<INT_PTR>(wParam)), static_cast<WheelBind>(lParam));
		}
		return 0;
	}
	case WM_SD_SPECIAL: Scratchpad::instance()->toggle(); return 0;
	case WM_SD_MEDIA: keys::sendKey(static_cast<uint8_t>(wParam)); return 0;
	case WM_SD_WHEEL:
		if (auto* tiling = TilingManager::active()) {
			tiling->focusColumnAt(
			    unpack(static_cast<uint64_t>(lParam)),
			    static_cast<qint32>(static_cast<INT_PTR>(wParam))
			);
		}
		return 0;
	default: return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}

void SuperDragManager::onNativeDragStarted(HWND hwnd) {
	this->nativeDrag = nullptr;
	if (hwnd == this->guiDrag.hwnd) return;
	auto* tiling = TilingManager::active();
	auto* window = WindowTracker::instance()->windowFor(hwnd);
	if (tiling != nullptr && window != nullptr && tiling->isTiled(window)) return;
	if (IsZoomed(hwnd) || !GetWindowRect(hwnd, &this->nativeDragOrigin)) return;
	this->nativeDrag = hwnd;
	gSnapGapsIn.store(TilingManager::instance()->gapsIn());
	gSnapGapsOut.store(TilingManager::instance()->gapsOut());
}

void SuperDragManager::onNativeDragEnded(HWND hwnd) {
	if (hwnd != std::exchange(this->nativeDrag, nullptr) || IsZoomed(hwnd) || IsIconic(hwnd)) return;

	RECT rect {};
	if (!GetWindowRect(hwnd, &rect)) return;
	auto resized = widthOf(rect) != widthOf(this->nativeDragOrigin)
	            || heightOf(rect) != heightOf(this->nativeDragOrigin);
	if (resized || EqualRect(&rect, &this->nativeDragOrigin)) return;

	Drag drag;
	drag.hwnd = hwnd;
	prepareSnap(drag);
	auto target = snapped(drag, rect);
	if (EqualRect(&rect, &target)) return;
	qCDebug(logSuperDrag) << "Snapped" << hwnd << "to" << asQRect(target) << "when let go";
	setPosition(hwnd, target.left, target.top);
}

LRESULT SuperDragManager::onStarted(HWND hwnd, LPARAM flags) {
	this->finishGuiDrag(nullptr);

	gSnapGapsIn.store(TilingManager::instance()->gapsIn());
	gSnapGapsOut.store(TilingManager::instance()->gapsOut());
	auto* tiling = TilingManager::active();
	if (tiling == nullptr) return 0;
	tiling->haltMotion(hwnd, (flags & FLAG_RESIZE) != 0);

	auto* tracker = WindowTracker::instance();
	this->guiDrag.hwnd = hwnd;
	this->nativeDrag = nullptr;
	this->unstageTimer.stop();
	// As in Hyprland, the grabbed window takes the focus, and the pointer moves it to no other until it is let go.
	if (GetForegroundWindow() != hwnd && tracker->windowFor(hwnd) != nullptr) forceForegroundWindow(hwnd);

	if ((flags & FLAG_RESIZE) != 0) {
		auto* window = tracker->windowFor(hwnd);
		auto left = (flags & FLAG_LEFT) != 0;
		auto top = (flags & FLAG_TOP) != 0;

		if (window != nullptr && tiling->beginEdgeDrag(window, left, top)) {
			this->guiDrag.tiledResize = true;
			return STARTED_TILED_RESIZE;
		}
	}

	auto* window = tracker->windowFor(hwnd);
	auto tiled = window != nullptr && tiling->isTiled(window);
	if (tiled && (flags & FLAG_RESIZE) == 0) tiling->detachTile(window);
	tracker->noteMoveSize(hwnd, true);
	this->guiDrag.notified = true;
	auto center = tiled && (flags & FLAG_RESIZE) == 0 && tiling->dragCenterWindow();
	// A moved one goes up once the stage that draws it is there to cover it.
	if ((flags & FLAG_RESIZE) != 0) TilingManager::raiseForDrag(hwnd);
	return STARTED_WATCHED | STARTED_RAISED | (tiled ? STARTED_TILED_MOVE : 0) | (center ? STARTED_CENTER : 0);
}

void SuperDragManager::onTiledResize() {
	gTiledPending.store(false);
	if (!this->guiDrag.tiledResize) return;

	auto delta = unpack(gTiledDelta.load());
	if (auto* tiling = TilingManager::active()) tiling->edgeDrag(QPoint(delta.x, delta.y));
}

void SuperDragManager::onEnded(HWND hwnd, LPARAM delta) {
	if (hwnd != nullptr && hwnd == this->guiDrag.hwnd) {
		auto point = unpack(static_cast<uint64_t>(delta));
		this->finishGuiDrag(&point);
	}
	qCDebug(logSuperDrag) << "Drag ended for" << hwnd << "gui drag" << this->guiDrag.hwnd << "staging"
	                      << (hwnd != nullptr && drag_stage::staging(hwnd));
	if (hwnd != nullptr && drag_stage::staging(hwnd)) {
		auto* tiling = TilingManager::active();
		auto* window = WindowTracker::instance()->windowFor(hwnd);
		if (tiling != nullptr && window != nullptr && tiling->isTiled(window)) {
			// Back in the tiling: the copy stays until the scene that takes it to its tile covers the real window.
			this->unstaging = hwnd;
			this->unstageUntil = GetTickCount64() + UNSTAGE_LIMIT_MS;
			this->unstageTimer.start();
			return;
		}
		// The real window is in place: its own blur goes there before the copy goes away.
		BlurLayer::instance()->settleNow();
		drag_stage::end(hwnd);
	}
}

void SuperDragManager::unstage() {
	auto* host = DwindleScene::hostOver(this->unstaging);
	auto covered = false;
	for (auto* below = host; below != nullptr && !covered; below = GetWindow(below, GW_HWNDNEXT)) covered = below == this->unstaging;
	const auto late = GetTickCount64() >= this->unstageUntil;
	if (!covered && !late) return;
	this->unstageTimer.stop();
	qCDebug(logSuperDrag) << "Scene takes over" << this->unstaging << "covered" << covered;
	if (!covered) BlurLayer::instance()->settleNow();
	drag_stage::end(this->unstaging);
}

void SuperDragManager::finishGuiDrag(const POINT* delta) {
	auto drag = this->guiDrag;
	this->guiDrag = GuiDrag();
	if (drag.hwnd == nullptr) return;

	if (drag.tiledResize) {
		if (auto* tiling = TilingManager::active()) {
			if (delta != nullptr) tiling->edgeDrag(QPoint(delta->x, delta->y));
			tiling->endEdgeDrag();
		}
	} else if (drag.notified) {
		WindowTracker::instance()->noteMoveSize(drag.hwnd, false);
	}
}

} // namespace qs::windows
