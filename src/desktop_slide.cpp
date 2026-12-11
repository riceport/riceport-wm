#include "desktop_slide.hpp"

#include "blur_layer.hpp"
#include "hypr_blur.hpp"
#include "elevated_helper/client.hpp"
#include "thumbnail_alpha.hpp"
#include "state_link.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <pdh.h>

#include <qcoreapplication.h>
#include <qhash.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qmath.h>
#include <qpointer.h>
#include <qset.h>
#include <qstringlist.h>
#include <qtimer.h>
#include <qdatetime.h>
#include <qfile.h>

#include "dim_plan.hpp"
#include "dwindle_scene.hpp"
#include "focus_shadow.hpp"
#include "window_decorations.hpp"
#include "inactive_dim.hpp"
#include "key_input.hpp"
#include "hypr_options.hpp"
#include "lua_config.hpp"
#include "panel_stack.hpp"
#include "scratchpad.hpp"
#include "tiling.hpp"
#include "touchpad_swipe.hpp"
#include "util.hpp"
#include "virtual_desktops.hpp"
#include "window_motion.hpp"
#include "window_tracker.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logSlide, "quickshell.windows.slide", QtWarningMsg);

constexpr auto* OVERLAY_CLASS = L"QuickshellDesktopSlide";
constexpr double SWIPE_CANCEL_RATIO = 0.2;
constexpr int SETTLE_RETRY_MS = 30;
constexpr int PANEL_RECHECK_MS = 300;
constexpr int SETTLE_RETRIES = 30;
constexpr int HOLD_MS = 150;
constexpr double COMMIT_SHARE = 400.0 / 700.0;

constexpr double SPECIAL_OUT_MS = 120;

double bezier(double a, double b, double t) {
	auto u = 1.0 - t;
	return 3 * u * u * t * a + 3 * u * t * t * b + t * t * t;
}

double curveAt(double x1, double y1, double x2, double y2, double x) {
	auto lo = 0.0;
	auto hi = 1.0;
	for (auto i = 0; i < 40; i++) {
		auto mid = (lo + hi) / 2;
		if (bezier(x1, x2, mid) < x) lo = mid;
		else hi = mid;
	}
	return bezier(y1, y2, (lo + hi) / 2);
}

LRESULT CALLBACK overlayProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
	switch (msg) {
	case WM_NCHITTEST: return HTCLIENT;
	case WM_MOUSEACTIVATE: return MA_NOACTIVATEANDEAT;
	case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_ARROW)); return TRUE;
	case WM_PAINT: {
		PAINTSTRUCT paint {};
		auto* dc = BeginPaint(hwnd, &paint);
		FillRect(dc, &paint.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
		EndPaint(hwnd, &paint);
		return 0;
	}
	default: return DefWindowProcW(hwnd, msg, wparam, lparam);
	}
}

HWND createOverlay(const QRect& rect) {
	static auto registered = false; // NOLINT
	auto* instance = GetModuleHandleW(nullptr);
	if (!registered) {
		WNDCLASSEXW cls {};
		cls.cbSize = sizeof(cls);
		cls.lpfnWndProc = &overlayProc;
		cls.hInstance = instance;
		cls.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
		cls.lpszClassName = OVERLAY_CLASS;
		registered = RegisterClassExW(&cls) != 0;
	}
	auto* hwnd = CreateWindowExW(
	    WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_LAYERED,
	    OVERLAY_CLASS,
	    L"",
	    WS_POPUP,
	    rect.x(),
	    rect.y(),
	    rect.width(),
	    rect.height(),
	    nullptr,
	    nullptr,
	    instance,
	    nullptr
	);
	BOOL disableTransitions = TRUE;
	if (hwnd != nullptr)
		DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));
	return hwnd;
}

QRect rectOf(HWND hwnd) {
	RECT r {};
	if (!GetWindowRect(hwnd, &r)) return {};
	return {r.left, r.top, r.right - r.left, r.bottom - r.top};
}

bool topmost(HWND hwnd) { return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0; }

QList<HWND> topLevelWindows() {
	QList<HWND> list;
	EnumWindows(
	    [](HWND hwnd, LPARAM param) -> BOOL {
		    if (IsWindowVisible(hwnd)) reinterpret_cast<QList<HWND>*>(param)->append(hwnd);
		    return TRUE;
	    },
	    reinterpret_cast<LPARAM>(&list)
	);
	return list;
}

std::vector<HWND> gLoweredFloats; // NOLINT

constexpr UINT FLOAT_ORDER_FLAGS = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS;

void lowerFloats(const QSet<HWND>& pinned) {
	if (!gLoweredFloats.empty()) return;
	for (auto* hwnd: topLevelWindows()) {
		if (topmost(hwnd) && floatsAboveTiles(hwnd) && !pinned.contains(hwnd)) gLoweredFloats.push_back(hwnd);
	}
	for (auto it = gLoweredFloats.rbegin(); it != gLoweredFloats.rend(); ++it) {
		elevated::setWindowPos(*it, HWND_NOTOPMOST, 0, 0, 0, 0, FLOAT_ORDER_FLAGS);
	}
}

void raiseFloats() {
	if (gLoweredFloats.empty()) return;
	const auto panels = PanelStack::instance()->aboveWindowHandles();
	HWND under = nullptr;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (panels.contains(hwnd) && topmost(hwnd)) under = hwnd;
	}
	for (auto it = gLoweredFloats.rbegin(); it != gLoweredFloats.rend(); ++it) {
		if (IsWindow(*it) == FALSE || !floatsAboveTiles(*it)) continue;
		elevated::setWindowPos(*it, under != nullptr ? under : HWND_TOPMOST, 0, 0, 0, 0, FLOAT_ORDER_FLAGS);
	}
	gLoweredFloats.clear();
}

bool ownWindow(HWND hwnd) {
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	return isRiceportProcess(pid);
}

bool ownAppWindow(HWND hwnd) {
	if (!ownWindow(hwnd)) return false;
	auto style = appStyle(hwnd);
	auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	return (style & WS_THICKFRAME) != 0 && captioned(hwnd)
	    && (exStyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) == 0;
}

QRect cropThumbSource(const QRect& source, const QRect& destination, const QRect& visible) {
	const auto scaleX = static_cast<double>(source.width()) / destination.width();
	const auto scaleY = static_cast<double>(source.height()) / destination.height();
	const auto left = qFloor((visible.x() - destination.x()) * scaleX);
	const auto top = qFloor((visible.y() - destination.y()) * scaleY);
	const auto right = qCeil((visible.x() + visible.width() - destination.x()) * scaleX);
	const auto bottom = qCeil((visible.y() + visible.height() - destination.y()) * scaleY);
	return QRect(source.x() + left, source.y() + top, right - left, bottom - top).intersected(source);
}

QRect sourceOf(HWND hwnd, const QRect& rect) {
	RECT box {};
	auto kind = GetWindowRgnBox(hwnd, &box);
	if (kind == SIMPLEREGION || kind == COMPLEXREGION) {
		return {box.left, box.top, box.right - box.left, box.bottom - box.top};
	}
	return {0, 0, rect.width(), rect.height()};
}

// Adapted from wiri's src/animation/clock.rs, Copyright (c) 2026 jolionlands,
// MIT License (see third-party/wiri-LICENSE).
void waitForFrame() {
	using WaitFn = DWORD(WINAPI*)(UINT, const HANDLE*, DWORD);
	static auto wait = []() -> WaitFn {
		auto* dcomp = LoadLibraryW(L"dcomp.dll");
		if (dcomp == nullptr) return nullptr;
		return reinterpret_cast<WaitFn>(GetProcAddress(dcomp, "DCompositionWaitForCompositorClock"));
	}();
	if (wait != nullptr && wait(0, nullptr, 100) != WAIT_FAILED) return;
	DwmFlush();
}

double refreshPeriodMs() {
	DWM_TIMING_INFO timing {.cbSize = sizeof(DWM_TIMING_INFO)};
	LARGE_INTEGER frequency {};
	if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &timing)) && timing.qpcRefreshPeriod > 0
	    && QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0)
	{
		return static_cast<double>(timing.qpcRefreshPeriod) * 1000.0
		     / static_cast<double>(frequency.QuadPart);
	}
	return 1000.0 / 60.0;
}

RECT toRect(const QRect& rect) {
	return {rect.left(), rect.top(), rect.right() + 1, rect.bottom() + 1};
}

QRect cursorMonitor() {
	POINT cursor {};
	GetCursorPos(&cursor);
	MONITORINFO info {.cbSize = sizeof(MONITORINFO)};
	if (!GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &info)) return {};
	const auto& m = info.rcMonitor;
	return {m.left, m.top, m.right - m.left, m.bottom - m.top};
}

// Changes whenever Windows' own wallpaper does, also when a slideshow or a theme writes it again in place.
QString wallpaperKey() {
	wchar_t path[MAX_PATH] {};
	SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, path, 0);
	static const auto drawn = qEnvironmentVariable("APPDATA") + QStringLiteral("/Microsoft/Windows/Themes/TranscodedWallpaper");
	WIN32_FILE_ATTRIBUTE_DATA file {};
	GetFileAttributesExW(reinterpret_cast<const wchar_t*>(drawn.utf16()), GetFileExInfoStandard, &file);
	const auto written = (static_cast<quint64>(file.ftLastWriteTime.dwHighDateTime) << 32) | file.ftLastWriteTime.dwLowDateTime;
	return QStringLiteral("%1|%2|%3").arg(QString::fromWCharArray(path)).arg(written).arg(GetSysColor(COLOR_DESKTOP));
}

QList<HWND> backdropSources(const QRect& monitor, const QList<HWND>& windows, HWND overlay) {
	QList<HWND> sources;
	for (auto i = windows.size() - 1; i >= 0; i--) {
		auto* hwnd = windows[i];
		if (hwnd == overlay || !PanelStack::instance()->isWallpaper(hwnd)) continue;
		if (rectOf(hwnd).contains(monitor)) sources.append(hwnd);
	}
	return sources;
}

bool blurredInSlide(HWND hwnd) {
	return GetPropW(hwnd, L"qs.blur") != nullptr || HyprBlur::instance()->drawnElsewhere(hwnd);
}

// The thumbnails need the wallpaper in a window of its own, under a clear cover, to have a blur between the two. A
// clear cover makes DWM blend the whole screen in every frame, with all that lies behind: only they use it.
bool slideNeedsBackdrop(const QList<HWND>& windows) {
	auto* tracker = WindowTracker::instance();
	return tracker != nullptr && std::ranges::any_of(windows, [tracker](HWND hwnd) {
		auto* window = tracker->windowFor(hwnd);
		return window != nullptr && !window->minimized() && !Scratchpad::holds(window) && blurredInSlide(hwnd);
	});
}

BYTE layeredAlpha(HWND hwnd) {
	if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED) == 0) return 255;
	BYTE alpha = 255;
	DWORD flags = 0;
	if (!GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) || (flags & LWA_ALPHA) == 0) return 255;
	return alpha;
}

HTHUMBNAIL addBackdrop(HWND overlay, HWND source, const QRect& monitor) {
	HTHUMBNAIL thumbnail = nullptr;
	if (FAILED(DwmRegisterThumbnail(overlay, source, &thumbnail))) return nullptr;
	DWM_THUMBNAIL_PROPERTIES props {};
	props.dwFlags =
	    DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
	props.fVisible = TRUE;
	props.opacity = 255;
	props.rcDestination = toRect(rectOf(source).translated(-monitor.topLeft()));
	if (SUCCEEDED(DwmUpdateThumbnailProperties(thumbnail, &props))) return thumbnail;
	DwmUnregisterThumbnail(thumbnail);
	return nullptr;
}

bool setThumbnailShown(HTHUMBNAIL thumbnail, bool shown) {
	DWM_THUMBNAIL_PROPERTIES props {};
	props.dwFlags = DWM_TNP_VISIBLE;
	props.fVisible = shown ? TRUE : FALSE;
	return SUCCEEDED(DwmUpdateThumbnailProperties(thumbnail, &props));
}

bool hideThumbnail(HTHUMBNAIL thumbnail) { return setThumbnailShown(thumbnail, false); }

}

DesktopSlide* DesktopSlide::instance() {
	static QPointer<DesktopSlide> slide; // NOLINT
	if (slide.isNull()) slide = new DesktopSlide(QCoreApplication::instance());
	return slide.data();
}

DesktopSlide::DesktopSlide(QObject* parent): QObject(parent) {
	this->liveWarmTimer.setSingleShot(true);
	QObject::connect(&this->liveWarmTimer, &QTimer::timeout, this, &DesktopSlide::warmLiveThumbs);
	QTimer::singleShot(0, this, [this]() {
		auto* tracker = WindowTracker::instance();
		if (tracker == nullptr) return;
		auto schedule = [this](TrackedWindow*) {
			this->liveWarmPending = true;
			if (this->overlay == nullptr) this->liveWarmTimer.start(0);
		};
		QObject::connect(tracker, &WindowTracker::windowAdded, this, schedule);
		QObject::connect(tracker, &WindowTracker::windowRemoved, this, schedule);
		auto* desktops = VirtualDesktops::instance();
		QObject::connect(desktops, &VirtualDesktops::currentChanged, this, [this, desktops]() {
			this->destinationRefreshPending = this->overlay != nullptr
			                               && this->target == desktops->currentIndex();
		});
		QObject::connect(
		    TilingManager::instance(),
		    &TilingManager::layoutApplied,
		    this,
		    &DesktopSlide::refreshDestination,
		    Qt::QueuedConnection
		);
		this->warmLiveThumbs();
	});
}

DesktopSlide::~DesktopSlide() {
	this->finish();
	this->clearLiveOverlay();
	this->releaseBackdrop();
}

bool DesktopSlide::begin(qsizetype from, qsizetype to) {
	if (to < 0) return false;
	if (this->overlay != nullptr) this->retarget(to);
	else if (from >= 0 && from != to) this->start(from, to);
	if (this->overlay != nullptr && !this->swiping) this->previewFocus(to);
	return this->overlay != nullptr;
}

bool DesktopSlide::beginOverJump(qsizetype from, qsizetype to) {
	this->hurried = true;
	auto started = this->begin(from, to);
	this->hurried = false;
	return started;
}

void DesktopSlide::goBack(qsizetype to, qsizetype from) {
	if (this->overlay != nullptr && !this->swiping && this->target == to) this->retarget(from);
}

void DesktopSlide::swipeUpdate(double offset) {
	auto* desktops = VirtualDesktops::instance();
	if (!this->swiping) {
		this->swiping = true;
		this->swipeFrom = desktops->shownIndex();
	}
	auto from = this->swipeFrom;
	auto way = offset > 0 ? 1 : (offset < 0 ? -1 : 0);
	auto to = way == 0 ? -1 : this->swipeTarget(way);
	if (to < 0) {
		to = from;
		offset = 0;
	}
	this->swipeOffset = offset;

	if (this->overlay == nullptr) {
		if (to == from) return;
		if (!this->start(from, to)) {
			qCDebug(logSlide) << "Swipe from" << from << "to" << to << "has no slide to drive";
			return;
		}
		qCDebug(logSlide) << "Swipe from" << from << "to" << to << "drives the slide";
	}
	{
		auto lock = std::lock_guard(this->mutex);
		this->manual = true;
		this->perDesktop = false;
		this->motions.clear();
		this->manualCamera = this->bases.value(from) + std::clamp(offset, -1.0, 1.0) * this->travel;
	}
	this->leaveStage();
	this->retarget(to);
}

bool DesktopSlide::swipeCanGo(int way) const {
	return this->swipeTarget(way) >= 0;
}

qsizetype DesktopSlide::swipeTarget(int way) const {
	auto* tracker = WindowTracker::instance();
	auto* desktops = VirtualDesktops::instance();
	if (tracker == nullptr) return -1;

	QSet<qsizetype> occupied;
	for (auto* window: tracker->windows()) {
		if (!Scratchpad::holds(window)) occupied.insert(window->desktop());
	}
	auto from = this->swiping ? this->swipeFrom : desktops->shownIndex();
	return swipeDestination(from, way, desktops->count(), [&occupied](qsizetype desktop) {
		return occupied.contains(desktop);
	});
}

void DesktopSlide::goTo(qsizetype to) {
	auto* desktops = VirtualDesktops::instance();
	if (to < desktops->count()) {
		desktops->switchToAsync(to);
		return;
	}
	qCDebug(logSlide) << "Swipe creates desktop" << to;
	desktops->ensureCount(to + 1, [this, desktops, to, from = this->swipeFrom](bool created) {
		if (this->swiping || (this->overlay != nullptr && this->target != to)) return;
		if (created) desktops->switchToAsync(to);
		else if (this->overlay != nullptr) this->retarget(from);
	});
}

void DesktopSlide::swipeEnd(SwipeRelease release) {
	if (!this->swiping) return;
	this->swiping = false;
	auto goesBy = [release](double offset) {
		if (release == SwipeRelease::Cancel) return false;
		return std::abs(offset) >= SWIPE_CANCEL_RATIO
		    || (release == SwipeRelease::Force && offset != 0);
	};
	if (this->overlay == nullptr) {
		if (this->swipeOffset != 0 && goesBy(this->swipeOffset)) {
			auto to = this->swipeTarget(this->swipeOffset > 0 ? 1 : -1);
			if (to >= 0) this->goTo(to);
		}
		return;
	}

	qsizetype to = -1;
	{
		auto lock = std::lock_guard(this->mutex);
		auto offset = (this->manualCamera - this->bases.value(this->swipeFrom)) / this->travel;
		auto goes = this->target != this->swipeFrom && goesBy(offset);
		to = goes ? this->target : this->swipeFrom;
	}
	qCDebug(logSlide) << "Swipe let go toward" << to << "from" << this->swipeFrom;
	this->retarget(to);
	this->previewFocus(to);
	{
		auto lock = std::lock_guard(this->mutex);
		this->cameraFrom = this->manualCamera;
		this->cameraTo = this->bases.value(to);
		this->loadAnimation();
		this->startedAt = std::chrono::steady_clock::now();
		this->settledSent = false;
		this->commitSent = false;
		this->manual = false;
	}
	if (to != this->swipeFrom) this->goTo(to);
}

bool DesktopSlide::start(qsizetype from, qsizetype to) {
	auto* tracker = WindowTracker::instance();
	if (tracker == nullptr) return false;

	auto any = false;
	for (auto* window: tracker->windows()) {
		auto desktop = window->desktop();
		if (!window->minimized() && (desktop == from || desktop == to)) any = true;
	}
	if (!any) return false;

	this->monitor = cursorMonitor();
	if (this->monitor.isEmpty()) return false;

	const auto began = std::chrono::steady_clock::now();
	const auto spent = [began] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count(); };
	if (!this->prepareLiveOverlay(this->monitor, topLevelWindows())) return false;
	const auto overlayMs = spent();
	this->overlay = this->liveOverlay;
	this->specialLeaves = Scratchpad::instance()->shown();
	this->ownShades = this->shades.ready() && !this->specialLeaves;
	this->setClickThrough(false);
	auto dpr = GetDpiForWindow(this->overlay) / 96.0;
	this->travel = this->monitor.width() + static_cast<int>(std::lround(hypr::optionValue(QStringLiteral("general:gaps_workspaces")).toDouble() * dpr));

	this->findPinned();
	lowerFloats(this->pinned);
	if (!this->hurried) this->captureDialogs(from);
	const auto dialogsMs = spent();
	this->prepareBackdrop();
	const auto backdropMs = spent();
	PanelStack::instance()->setCoverActive(true);
	this->raised = PanelStack::instance()->raiseDemoted();
	this->placeUnderPanels();
	const auto panelsMs = spent();
	this->bases.insert(from, 0);
	this->target = from;
	this->cameraFrom = 0;
	this->cameraTo = 0;
	if (!this->addLiveDesktop(from)) {
		this->finish();
		return false;
	}
	this->retarget(to);
	this->addSpecial();

	this->carryPanels();
	// A touchpad swipe would leave the stage at once.
	if (this->swiping || !this->syncStage(true)) {
		this->clearCover();
		this->layoutThumbs(0);
	}
	this->layoutSpecial();
	// Both at once. With the cover alone for a frame, the copy of a translucent window lies over the real one
	// and looks darker; with the backdrop alone, the wallpaper covers everything.
	constexpr UINT showFlags = SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
	if (this->ownShades) this->shades.settle();
	// The cover holds no windows while the stage draws them: it must not be seen without it.
	auto* stageWindow = this->staged.load() ? this->stageHost.window() : nullptr;
	if (stageWindow != nullptr) this->stageHost.settle();
	auto* batch = BeginDeferWindowPos(5);
	if (batch != nullptr && stageWindow != nullptr) batch = DeferWindowPos(batch, stageWindow, nullptr, 0, 0, 0, 0, showFlags | SWP_NOZORDER);
	if (batch != nullptr) batch = DeferWindowPos(batch, this->overlay, nullptr, 0, 0, 0, 0, showFlags | SWP_NOZORDER);
	if (batch != nullptr && this->ownShades)
		batch = DeferWindowPos(batch, this->shades.window(), nullptr, 0, 0, 0, 0, showFlags | SWP_NOZORDER);
	if (batch != nullptr && this->coverClear && this->slideBackdrop.window() != nullptr)
		batch = DeferWindowPos(batch, this->slideBackdrop.window(), nullptr, 0, 0, 0, 0, showFlags | SWP_NOZORDER);
	if (batch != nullptr) InactiveDim::instance()->stepAside(&batch);
	if (batch == nullptr || !EndDeferWindowPos(batch)) {
		ShowWindow(this->overlay, SW_SHOWNOACTIVATE);
		if (this->ownShades) ShowWindow(this->shades.window(), SW_SHOWNOACTIVATE);
		if (stageWindow != nullptr) ShowWindow(stageWindow, SW_SHOWNOACTIVATE);
		if (this->coverClear && this->slideBackdrop.window() != nullptr) ShowWindow(this->slideBackdrop.window(), SW_SHOWNOACTIVATE);
	}
	InactiveDim::instance()->stepAside();
	const auto shownMs = spent();
	DwmFlush();
	qCDebug(logSlide) << "Slide opened: overlay" << overlayMs << "dialogs" << dialogsMs << "backdrop" << backdropMs << "panels"
	                  << panelsMs << "shown" << shownMs << "seen" << spent() << "ms";
	if (this->panelsCarried) {
		PanelStack::instance()->setCoverOverPanels(true);
		this->placeUnderPanels();
	}
	{
		auto lock = std::lock_guard(this->mutex);
		this->loadAnimation();
		this->startedAt = std::chrono::steady_clock::now();
	}

	keys::noteShown("desktop");
	this->stop.store(false);
	this->settleRetries = 0;
	this->worker = std::thread(&DesktopSlide::run, this);
	StateLink::instance()->sendSliding(true);
	return true;
}

void DesktopSlide::retarget(qsizetype to) {
	if (to == this->target) return;

	this->destinationRefreshPending = false;
	if (auto* tiling = TilingManager::active()) tiling->prepareDesktopPreview();
	this->addLiveDesktop(to, true);
	if (this->panelsCarried) {
		this->liftFullscreen(to);
	} else if (this->worker.joinable() && this->carryPanels()) {
		DwmFlush();
		PanelStack::instance()->setCoverOverPanels(true);
		this->placeUnderPanels();
	}
	{
		auto lock = std::lock_guard(this->mutex);

		auto now = std::chrono::steady_clock::now();
		auto elapsed = std::chrono::duration<double, std::milli>(now - this->startedAt).count();
		auto progress = this->slideSpent(elapsed);
		auto camera = this->manual
		                ? this->manualCamera
		                : this->cameraFrom + (this->cameraTo - this->cameraFrom) * static_cast<double>(this->slideCurve.at(static_cast<float>(progress)));

		auto here = this->target;
		auto nearest = std::numeric_limits<double>::max();
		for (auto iter = this->bases.cbegin(); iter != this->bases.cend(); ++iter) {
			auto distance = std::abs(iter.value() - camera);
			if (distance < nearest) {
				nearest = distance;
				here = iter.key();
			}
		}
		auto base = to == here ? this->bases.value(here)
		                       : this->bases.value(here) + (to > here ? this->travel : -this->travel);
		auto low = std::min(camera, static_cast<double>(base));
		auto high = std::max(camera, static_cast<double>(base));
		for (auto iter = this->bases.begin(); iter != this->bases.end();) {
			auto key = iter.key();
			auto value = static_cast<double>(iter.value());
			auto other = key != here && key != to;
			auto inTheWay = other && value >= low && value <= high;
			auto moving = this->motions.constFind(key);
			auto stillShown = !this->manual && moving != this->motions.cend()
			               && std::abs(motionAt(moving.value(), now)) < this->monitor.width();
			if (stillShown) {
				++iter;
				continue;
			}
			auto outOfSight = !this->manual && other
			               && std::abs(value - camera) >= this->monitor.width();
			if (!inTheWay && !outOfSight) {
				++iter;
				continue;
			}
			for (auto i = this->thumbs.size() - 1; i >= 0; i--) {
				if (this->thumbs[i].desktop != key) continue;
				this->releaseThumb(this->thumbs[i]);
				this->thumbs.removeAt(i);
			}
			iter = this->bases.erase(iter);
		}
		this->bases.insert(to, base);

		if (!this->manual) {
			const auto old = this->target;
			const auto left = to > old;
			const auto distance = static_cast<double>(this->travel);
			const auto current = this->leftOf(old, camera).value_or(0.0);
			for (auto iter = this->motions.begin(); iter != this->motions.end();) {
				if (!this->bases.contains(iter.key())) iter = this->motions.erase(iter);
				else ++iter;
			}
			this->motions.insert(old, this->motionFor(QStringLiteral("workspacesOut"), current, left ? -distance : distance, now));
			this->motions.insert(to, this->motionFor(QStringLiteral("workspacesIn"), left ? distance : -distance, 0.0, now));
			this->perDesktop = true;
		}

		this->cameraFrom = camera;
		this->cameraTo = this->bases.value(to);
		this->loadAnimation();
		this->startedAt = now;
		this->target = to;
		this->settledSent = false;
		this->commitSent = false;
	}
	this->setClickThrough(false);
	this->settleRetries = 0;
	if (this->staged.load() && !this->syncStage()) this->leaveStage();
	if (this->worker.joinable()) keys::noteShown("desktop, chained");
}

bool DesktopSlide::prepareLiveOverlay(const QRect& monitor, const QList<HWND>& windows) {
	auto backdrops = backdropSources(monitor, windows, this->liveOverlay);
	const auto blurred = slideNeedsBackdrop(windows);
	if (this->liveOverlay != nullptr && this->liveMonitor == monitor
	    && this->liveBackdropSources == backdrops && this->liveBlurred == blurred)
		return true;

	this->clearLiveOverlay();
	this->liveOverlay = createOverlay(monitor);
	if (this->liveOverlay == nullptr) return false;
	this->liveMonitor = monitor;
	this->liveBackdropSources = backdrops;
	this->liveBlurred = blurred;
	this->liveWarmPending = true;
	this->shades.create(monitor);
	for (auto* source: backdrops)
		if (auto* thumbnail = addBackdrop(this->liveOverlay, source, monitor)) this->coverWallpaper.append(thumbnail);
	if (blurred) this->slideBackdrop.create(monitor, backdrops);
	if (SlideStage::wanted() && this->stageHost.create(monitor, backdrops, false, true))
		this->stage.attach(this->stageHost.window(), this->stageHost.device(), this->stageHost.root(), this->stageHost.d3d(), monitor, backdrops);
	return true;
}

HTHUMBNAIL DesktopSlide::liveThumbnail(HWND window) {
	if (auto registered = this->liveThumbnails.value(window)) return registered;
	HTHUMBNAIL thumbnail = nullptr;
	if (FAILED(DwmRegisterThumbnail(this->liveOverlay, window, &thumbnail))) return nullptr;
	if (!hideThumbnail(thumbnail)) {
		DwmUnregisterThumbnail(thumbnail);
		return nullptr;
	}
	this->liveThumbnails.insert(window, thumbnail);
	this->liveThumbnailOrder.append(window);
	return thumbnail;
}

void DesktopSlide::warmLiveThumbs() {
	if (this->overlay != nullptr) return;
	auto* tracker = WindowTracker::instance();
	if (tracker == nullptr) return;
	const auto monitor = cursorMonitor();
	if (monitor.isEmpty()) return;
	const auto windows = topLevelWindows();
	if (!this->prepareLiveOverlay(monitor, windows)) return;

	for (auto iter = this->liveThumbnails.begin(); iter != this->liveThumbnails.end();) {
		if (tracker->windowFor(iter.key()) != nullptr) {
			++iter;
			continue;
		}
		DwmUnregisterThumbnail(iter.value());
		this->liveThumbnailOrder.removeAll(iter.key());
		iter = this->liveThumbnails.erase(iter);
	}
	for (auto i = windows.size() - 1; i >= 0; i--) {
		auto* window = tracker->windowFor(windows[i]);
		if (window == nullptr || window->minimized() || Scratchpad::holds(window)) continue;
		this->liveThumbnail(windows[i]);
	}
	this->liveWarmPending = false;
	if (this->wallMonitor != monitor || this->wallKey != wallpaperKey()) {
		this->monitor = monitor;
		this->takeWallPicture();
	}
}

void DesktopSlide::clearLiveOverlay() {
	if (this->liveOverlay != nullptr) DestroyWindow(this->liveOverlay);
	this->liveOverlay = nullptr;
	this->wallCover = nullptr;
	this->coverClear = false;
	this->coverWallpaper.clear();
	this->staged.store(false);
	this->stage.detach();
	this->stageHost.destroy();
	this->slideBackdrop.destroy();
	this->liveMonitor = {};
	this->liveBackdropSources.clear();
	this->liveThumbnails.clear();
	this->liveThumbnailOrder.clear();
}

bool DesktopSlide::carryPanels() {
	{
		auto lock = std::lock_guard(this->mutex);
		auto containsFullscreen = std::ranges::any_of(this->thumbs, [](const Thumb& thumb) {
			return thumb.desktop >= 0 && thumb.fullscreen;
		});
		if (!containsFullscreen) return false;
	}

	QList<Thumb> added;
	for (auto* hwnd: PanelStack::instance()->aboveWindowHandles()) {
		auto rect = rectOf(hwnd).translated(-this->monitor.topLeft());
		if (rect.isEmpty()) continue;
		HTHUMBNAIL thumbnail = nullptr;
		if (FAILED(DwmRegisterThumbnail(this->overlay, hwnd, &thumbnail))) continue;
		DWM_THUMBNAIL_PROPERTIES props {};
		props.dwFlags =
		    DWM_TNP_VISIBLE | DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
		props.fVisible = TRUE;
		props.opacity = 255;
		props.fSourceClientAreaOnly = FALSE;
		props.rcDestination = toRect(rect);
		if (FAILED(DwmUpdateThumbnailProperties(thumbnail, &props))) {
			DwmUnregisterThumbnail(thumbnail);
			continue;
		}
		added.append({.thumbnail = thumbnail, .rect = rect, .desktop = -1, .window = nullptr, .visible = rect});
	}
	if (added.isEmpty()) return false;
	{
		auto lock = std::lock_guard(this->mutex);
		this->thumbs.append(added);
	}
	this->panelsCarried = true;
	this->liftFullscreen();
	qCDebug(logSlide) << "Carrying" << added.size() << "panels under a fullscreen window";
	return true;
}

void DesktopSlide::liftFullscreen(qsizetype desktop) {
	auto lock = std::lock_guard(this->mutex);
	for (auto& thumb: this->thumbs) {
		if (thumb.window == nullptr || thumb.desktop < 0) continue;
		if (desktop >= 0 && thumb.desktop != desktop) continue;
		if (!thumb.fullscreen) continue;
		DwmUnregisterThumbnail(thumb.thumbnail);
		this->liveThumbnails.remove(thumb.window);
		this->liveThumbnailOrder.removeAll(thumb.window);
		auto thumbnail = this->liveThumbnail(thumb.window);
		if (thumbnail == nullptr) {
			thumb.thumbnail = nullptr;
			thumb.desktop = -2;
			continue;
		}
		DWM_THUMBNAIL_PROPERTIES props {};
		props.dwFlags = DWM_TNP_RECTSOURCE | DWM_TNP_VISIBLE;
		props.rcSource = toRect(thumb.source);
		props.fVisible = FALSE;
		DwmUpdateThumbnailProperties(thumbnail, &props);
		thumb.thumbnail = thumbnail;
		thumb.visible = QRect();
	}
}

void DesktopSlide::releaseThumb(const Thumb& thumb) {
	if (thumb.thumbnail == nullptr) return;
	if (thumb.window == nullptr || this->liveThumbnails.value(thumb.window) != thumb.thumbnail) {
		DwmUnregisterThumbnail(thumb.thumbnail);
		return;
	}
	if (hideThumbnail(thumb.thumbnail)) return;
	DwmUnregisterThumbnail(thumb.thumbnail);
	this->liveThumbnails.remove(thumb.window);
	this->liveThumbnailOrder.removeAll(thumb.window);
}

void DesktopSlide::captureDialogs(qsizetype desktop) {
	for (auto iter = this->stills.begin(); iter != this->stills.end();) {
		if (IsWindow(iter.key())) {
			++iter;
			continue;
		}
		DestroyWindow(iter->host);
		iter = this->stills.erase(iter);
	}

	auto* tracker = WindowTracker::instance();
	for (auto* hwnd: topLevelWindows()) {
		auto* owner = GetWindow(hwnd, GW_OWNER);
		auto* window = owner == nullptr ? nullptr : tracker->windowFor(hwnd);
		if (window == nullptr || window->desktop() != desktop || window->minimized() || IsHungAppWindow(hwnd)) continue;
		if (Scratchpad::holds(window) || this->pinned.contains(hwnd)) continue;
		auto raw = rectOf(hwnd);
		RECT bounds {};
		if (raw.isEmpty() || !raw.intersects(this->monitor)
		    || FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))))
			continue;
		auto frame = QRect(bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top);
		auto source = frame.translated(-raw.topLeft());
		auto* host = windowStill(hwnd, raw, source, DwindleScene::cornerRadius(hwnd));
		if (host == nullptr) continue;
		RECT size {};
		GetWindowRect(host, &size);
		if (size.right - size.left == frame.width() && size.bottom - size.top == frame.height())
			source.moveTo(0, 0);
		if (auto old = this->stills.value(hwnd); old.host != nullptr) DestroyWindow(old.host);
		this->stills.insert(hwnd, {.host = host, .source = source, .frame = frame});
	}
}

void DesktopSlide::addDialogs(qsizetype desktop, QList<Thumb>& added) {
	auto* tracker = WindowTracker::instance();
	const auto viewport = QRect(QPoint(), this->monitor.size());
	for (auto iter = this->stills.cbegin(); iter != this->stills.cend(); ++iter) {
		if (!IsWindow(iter.key())) continue;
		auto* owner = tracker->windowFor(GetAncestor(iter.key(), GA_ROOTOWNER));
		if (owner == nullptr || owner->desktop() != desktop || owner->minimized()) continue;
		auto local = iter->frame.translated(-this->monitor.topLeft());
		auto clipped = local.intersected(viewport);
		if (clipped.isEmpty()) continue;
		HTHUMBNAIL thumbnail = nullptr;
		if (FAILED(DwmRegisterThumbnail(this->overlay, iter->host, &thumbnail))) continue;
		DWM_THUMBNAIL_PROPERTIES props {};
		props.dwFlags = DWM_TNP_RECTSOURCE | DWM_TNP_VISIBLE | DWM_TNP_OPACITY;
		auto source = QRect(iter->source.topLeft() + clipped.topLeft() - local.topLeft(), clipped.size());
		props.rcSource = toRect(source);
		props.opacity = thumbnailOpacity(iter.key(), layeredAlpha(iter.key()) / 255.0, 0);
		props.fVisible = FALSE;
		DwmUpdateThumbnailProperties(thumbnail, &props);
		added.append({.thumbnail = thumbnail, .rect = clipped, .desktop = desktop, .still = iter->host, .source = source});
	}
}

bool DesktopSlide::addLiveDesktop(qsizetype desktop, bool destination) {
	auto* tracker = WindowTracker::instance();
	if (tracker == nullptr || this->overlay == nullptr) return false;

	auto lock = std::lock_guard(this->mutex);
	QSet<HWND> existing;
	QHash<HWND, Thumb> previousThumbs;
	QList<Thumb> retired;
	QSet<qsizetype> staleDesktops;
	for (const auto& thumb: this->thumbs) {
		auto* window = thumb.window != nullptr ? tracker->windowFor(thumb.window) : nullptr;
		if (window != nullptr && window->desktop() != thumb.desktop) staleDesktops.insert(thumb.desktop);
	}
	for (auto i = this->thumbs.size(); i > 0;) {
		const auto& thumb = this->thumbs[--i];
		if (thumb.desktop < 0) continue;

		auto stale = false;
		if (thumb.window != nullptr) {
			auto* window = tracker->windowFor(thumb.window);
			stale = window != nullptr && window->desktop() != thumb.desktop;
		} else {
			stale = staleDesktops.contains(thumb.desktop) && !thumb.source.isValid();
		}
		const auto refreshThumb = destination && thumb.desktop == desktop
		                       && (thumb.window != nullptr || !thumb.source.isValid());
		if (refreshThumb) {
			if (thumb.window != nullptr) previousThumbs.insert(thumb.window, thumb);
			else retired.append(thumb);
			this->thumbs.removeAt(i);
		} else if (stale) {
			this->releaseThumb(thumb);
			this->thumbs.removeAt(i);
		} else if (thumb.window != nullptr) {
			existing.insert(thumb.window);
		}
	}

	QList<HWND> sources;
	QHash<HWND, QRect> layoutFrames;
	auto* tiling = TilingManager::active();
	const auto viewport = QRect(QPoint(), this->monitor.size());
	const auto windows = topLevelWindows();
	for (auto i = windows.size() - 1; i >= 0; i--) {
		auto* hwnd = windows[i];
		if (ownAppWindow(hwnd)) {
			if (IsIconic(hwnd) || this->stills.contains(hwnd) || existing.contains(hwnd)) continue;
			if (VirtualDesktops::instance()->windowDesktopIndex(hwnd) != desktop) continue;
			if (rectOf(hwnd).intersects(this->monitor)) sources.append(hwnd);
			continue;
		}
		if (ownWindow(hwnd)) continue;
		auto* window = tracker->windowFor(hwnd);
		if (Scratchpad::holds(window) || this->pinned.contains(hwnd)) continue;
		if (window == nullptr || window->minimized() || window->desktop() != desktop) continue;
		auto frame = destination && tiling != nullptr ? tiling->desktopPreviewFrame(window, desktop) : QRect();
		if (!(frame.isEmpty() ? rectOf(hwnd) : frame).intersects(this->monitor)) continue;
		if (this->stills.contains(hwnd)) continue;
		if (!frame.isEmpty()) layoutFrames.insert(hwnd, frame);
		if (tiling != nullptr && tiling->covers(window)) {
			sources.removeIf([tracker, window](HWND under) {
				auto* covered = tracker->windowFor(under);
				return covered != nullptr && covered->screen() == window->screen();
			});
		}
		if (!existing.contains(hwnd)) sources.append(hwnd);
	}

	qsizetype previous = -1;
	bool outOfOrder = false;
	for (auto* hwnd: sources) {
		auto registered = this->liveThumbnailOrder.indexOf(hwnd);
		if (registered < 0) registered = this->liveThumbnailOrder.size();
		if (registered < previous) outOfOrder = true;
		previous = registered;
	}
	if (outOfOrder) {
		for (auto* hwnd: sources) {
			if (auto old = this->liveThumbnails.take(hwnd); old && !previousThumbs.contains(hwnd))
				DwmUnregisterThumbnail(old);
			this->liveThumbnailOrder.removeAll(hwnd);
		}
	}

	QList<Thumb> added;
	qsizetype reused = 0;
	bool complete = true;
	for (auto* hwnd: sources) {
		const auto rect = rectOf(hwnd);
		const auto windowRect = QRect(QPoint(), rect.size());
		auto source = sourceOf(hwnd, rect);
		auto framedThumbnail = false;
		RECT bounds {};
		if (source == windowRect && SUCCEEDED(
		        DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))
		    ))
		{
			const QRect frame(bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top);
			if (!frame.isEmpty() && frame != rect && rect.contains(frame)) {
				source = frame.translated(-rect.topLeft());
				framedThumbnail = true;
			}
		}
		auto local = source.translated(rect.topLeft() - this->monitor.topLeft());
		if (const auto frame = layoutFrames.value(hwnd); !frame.isEmpty())
			local = frame.translated(-this->monitor.topLeft());
		if (local.isEmpty() || source.isEmpty() || !local.intersects(viewport)) continue;

		const auto previousThumb = previousThumbs.value(hwnd);
		auto thumbnail = this->liveThumbnail(hwnd);
		if (thumbnail != nullptr && (framedThumbnail || layoutFrames.contains(hwnd))) {
			SIZE bitmap {};
			if (SUCCEEDED(DwmQueryThumbnailSourceSize(thumbnail, &bitmap)) && bitmap.cx > 0 && bitmap.cy > 0) {
				const QRect bitmapRect(0, 0, bitmap.cx, bitmap.cy);
				const auto windowCrop = source.intersected(windowRect);
				if (windowCrop.isEmpty())
					source = bitmapRect;
				else if (source.size() != bitmapRect.size())
					source = cropThumbSource(bitmapRect, windowRect, windowCrop);
			}
		}
		const auto keeping = thumbnail != nullptr && previousThumb.thumbnail == thumbnail;
		if (thumbnail != nullptr && !keeping) {
			DWM_THUMBNAIL_PROPERTIES props {};
			props.dwFlags = DWM_TNP_RECTSOURCE;
			props.rcSource = toRect(source);
			if (FAILED(DwmUpdateThumbnailProperties(thumbnail, &props))) {
				DwmUnregisterThumbnail(thumbnail);
				this->liveThumbnails.remove(hwnd);
				this->liveThumbnailOrder.removeAll(hwnd);
				thumbnail = nullptr;
			}
		}
		if (thumbnail == nullptr) {
			if (previousThumb.thumbnail != nullptr) {
				this->liveThumbnails.insert(hwnd, previousThumb.thumbnail);
				this->liveThumbnailOrder.append(hwnd);
				added.append(previousThumbs.take(hwnd));
			}
			complete = false;
			continue;
		}
		auto* tracked = tracker->windowFor(hwnd);
		auto mark = reinterpret_cast<INT_PTR>(GetPropW(hwnd, L"qs.fullscreen"));
		auto fullscreen = mark == 1 || mark == 2
		               || (tracked != nullptr && tracked->borderlessFullscreen());
		auto* decorations = DecorationManager::instance();
		const auto fadesAlpha = decorations->fadesOpacity(hwnd);
		const auto alpha = static_cast<float>(decorations->windowAlpha(hwnd)) / 255;
		added.append({
		    .thumbnail = thumbnail,
		    .rect = local,
		    .desktop = desktop,
		    .window = hwnd,
		    .visible = keeping ? previousThumb.visible : QRect(),
		    .source = source,
		    .fullscreen = fullscreen,
		    .offset = keeping && previousThumb.rect == local && previousThumb.source == source
		                  ? previousThumb.offset : std::numeric_limits<int>::min(),
		    .alpha = keeping && previousThumb.fadesAlpha ? previousThumb.alpha : DimLevel {.from = alpha, .to = alpha, .kind = FadeKind::Switch},
		    .fadesAlpha = fadesAlpha,
		    .blurred = blurredInSlide(hwnd),
		});
		if (keeping) {
			previousThumbs.remove(hwnd);
			++reused;
		}
	}
	QList<DimWindow> stack;
	for (auto i = added.size() - 1; i >= 0; i--)
	{
		RECT bounds {};
		auto rect = added[i].rect.intersected(viewport);
		if (!layoutFrames.contains(added[i].window) && SUCCEEDED(DwmGetWindowAttribute(
		        added[i].window,
		        DWMWA_EXTENDED_FRAME_BOUNDS,
		        &bounds,
		        sizeof(bounds)
		    )))
		{
			rect &= QRect(bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top)
			            .translated(-this->monitor.topLeft());
		}
		stack.append({.id = reinterpret_cast<quintptr>(added[i].window), .rect = rect});
	}
	for (const auto& area: planDim(stack, 0)) {
		auto* hwnd = reinterpret_cast<HWND>(area.id); // NOLINT(performance-no-int-to-ptr)
		if (!InactiveDim::instance()->enabled()) continue;
		auto level = InactiveDim::levelOf(hwnd);
		if (this->ownShades) {
			added.append({.rect = area.rect, .desktop = desktop, .shaded = hwnd, .region = area.region, .radius = DwindleScene::cornerRadius(hwnd), .dim = level});
			continue;
		}
		for (const auto& part: area.region) {
			auto thumbnail = InactiveDim::shadeThumbnail(this->overlay, level.now());
			if (thumbnail == nullptr) continue;
			added.append({.thumbnail = thumbnail, .rect = part, .desktop = desktop, .shaded = hwnd, .dim = level});
		}
	}
	auto known = std::ranges::any_of(this->thumbs, [desktop](const Thumb& thumb) {
		return thumb.desktop == desktop && thumb.window == nullptr && thumb.source.isValid();
	});
	if (!known) this->addDialogs(desktop, added);
	this->thumbs.append(added);
	if (destination) {
		qCDebug(logSlide) << "Desktop preview" << desktop << "uses" << layoutFrames.size()
		                  << "tile frames and kept" << reused << "thumbnail registrations";
		auto elapsed = std::chrono::duration<double, std::milli>(
		    std::chrono::steady_clock::now() - this->startedAt
		).count();
		auto progress = this->slideSpent(elapsed);
		auto camera = this->cameraFrom + (this->cameraTo - this->cameraFrom) * static_cast<double>(this->slideCurve.at(static_cast<float>(progress)));
		if (!this->staged.load()) this->layoutThumbs(this->manual ? this->manualCamera : camera);
	}
	for (const auto& thumb: std::as_const(previousThumbs)) this->releaseThumb(thumb);
	for (const auto& thumb: std::as_const(retired)) this->releaseThumb(thumb);
	return complete;
}

void DesktopSlide::refreshDestination() {
	if (!std::exchange(this->destinationRefreshPending, false) || this->overlay == nullptr) return;
	if (this->target != VirtualDesktops::instance()->currentIndex()) return;

	this->addLiveDesktop(this->target, true);
	if (this->staged.load() && !this->syncStage()) this->leaveStage();
	qCDebug(logSlide) << "Refreshed desktop slide after destination layout" << this->target;
}

void DesktopSlide::addSpecial() {
	auto* pad = Scratchpad::instance();
	auto* tracker = WindowTracker::instance();
	if (pad == nullptr || tracker == nullptr || !pad->shown() || this->overlay == nullptr) return;
	const auto windows = topLevelWindows();
	QList<Thumb> added;
	for (auto i = windows.size() - 1; i >= 0; i--) {
		auto* hwnd = windows[i];
		auto* window = tracker->windowFor(hwnd);
		if (window == nullptr || !Scratchpad::holds(window) || window->minimized()) continue;
		auto rect = rectOf(hwnd);
		if (!rect.intersects(this->monitor)) continue;
		auto source = sourceOf(hwnd, rect);
		auto local = source.translated(rect.topLeft() - this->monitor.topLeft());
		HTHUMBNAIL thumbnail = nullptr;
		if (FAILED(DwmRegisterThumbnail(this->overlay, hwnd, &thumbnail))) continue;
		DWM_THUMBNAIL_PROPERTIES props {};
		props.dwFlags = DWM_TNP_RECTSOURCE | DWM_TNP_VISIBLE | DWM_TNP_OPACITY;
		props.rcSource = toRect(source);
		props.fVisible = FALSE;
		props.opacity = thumbnailOpacity(hwnd, layeredAlpha(hwnd) / 255.0, 0);
		if (FAILED(DwmUpdateThumbnailProperties(thumbnail, &props))) {
			DwmUnregisterThumbnail(thumbnail);
			continue;
		}
		added.append({.thumbnail = thumbnail, .rect = local, .window = hwnd, .source = source});
	}
	auto lock = std::lock_guard(this->mutex);
	if (this->specialThumbs.isEmpty()) this->specialStart = std::chrono::steady_clock::now();
	this->specialThumbs.append(added);
}

void DesktopSlide::layoutSpecial() {
	if (this->specialThumbs.isEmpty()) return;
	const auto elapsed =
	    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - this->specialStart).count();
	const auto viewport = QRect(QPoint(), this->monitor.size());
	const auto progress = std::clamp(elapsed / SPECIAL_OUT_MS, 0.0, 1.0);
	const auto drop = static_cast<int>(std::lround(curveAt(0.3, 0.0, 0.8, 0.15, progress) * viewport.height()));
	for (auto& thumb: this->specialThumbs) {
		auto rect = thumb.rect.translated(0, drop);
		auto visible = progress < 1.0 && rect.intersects(viewport) ? rect : QRect();
		if (visible == thumb.visible) continue;
		DWM_THUMBNAIL_PROPERTIES props {};
		props.dwFlags = DWM_TNP_VISIBLE;
		props.fVisible = visible.isEmpty() ? FALSE : TRUE;
		if (props.fVisible) {
			props.dwFlags |= DWM_TNP_RECTDESTINATION;
			props.rcDestination = toRect(rect);
		}
		if (SUCCEEDED(DwmUpdateThumbnailProperties(thumb.thumbnail, &props))) thumb.visible = visible;
	}
}

void DesktopSlide::releaseSpecial() {
	for (const auto& thumb: this->specialThumbs) DwmUnregisterThumbnail(thumb.thumbnail);
	this->specialThumbs.clear();
}

namespace {

// Slowest thumbnail update of the running slide; written and read by the slide worker only.
struct SlowCall {
	HWND window = nullptr;
	double ms = 0;
	bool appearing = false;
	int frame = 0;
};
SlowCall gSlowestCall; // NOLINT
int gSlideFrame = 0;   // NOLINT

QString slowWindowTitle(HWND hwnd) {
	if (hwnd == nullptr) return QStringLiteral("(capa)");
	wchar_t text[96] {};
	GetWindowTextW(hwnd, text, 96);
	return QString::fromWCharArray(text);
}

} // namespace

void DesktopSlide::layoutThumbs(double camera) {
	const auto viewport = QRect(QPoint(), this->monitor.size());
	auto panelsLeft = 0;
	auto panelsRight = viewport.width();
	for (const auto& thumb: this->thumbs) {
		if (thumb.desktop < 0 || !thumb.fullscreen) continue;
		const auto shift = this->leftOf(thumb.desktop, camera);
		if (!shift.has_value()) continue;
		auto left = static_cast<int>(std::lround(*shift));
		auto right = left + viewport.width();
		if (right <= 0 || left >= viewport.width()) continue;
		if (left <= 0) panelsLeft = std::max(panelsLeft, right);
		else panelsRight = std::min(panelsRight, left);
	}
	const auto panelsArea = QRect(panelsLeft, 0, std::max(0, panelsRight - panelsLeft), viewport.height());
	for (auto& thumb: this->thumbs) {
		if (thumb.desktop == -1 && thumb.window == nullptr) {
			auto visible = thumb.rect.intersected(panelsArea);
			if (visible == thumb.visible) continue;
			DWM_THUMBNAIL_PROPERTIES props {};
			props.dwFlags = DWM_TNP_VISIBLE;
			props.fVisible = visible.isEmpty() ? FALSE : TRUE;
			if (props.fVisible) {
				props.dwFlags |= DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE;
				props.rcDestination = toRect(visible);
				props.rcSource = toRect(visible.translated(-thumb.rect.topLeft()));
			}
			if (SUCCEEDED(DwmUpdateThumbnailProperties(thumb.thumbnail, &props))) thumb.visible = visible;
			continue;
		}
		if (thumb.desktop < 0 || (thumb.shaded != nullptr && thumb.thumbnail == nullptr)) continue;
		const auto shift = this->leftOf(thumb.desktop, camera);
		if (!shift.has_value()) continue;
		auto offset = static_cast<int>(std::lround(*shift));
		auto rect = thumb.rect.translated(offset, 0);
		auto visible = rect.intersected(viewport);
		auto opacity = thumb.shaded != nullptr ? std::clamp(qRound(thumb.dim.now() * 255), 0, 255)
		             : thumb.fadesAlpha          ? static_cast<int>(thumbnailOpacity(thumb.window, thumb.alpha.now()))
		                                         : -1;
		auto fading = opacity != thumb.opacity && !visible.isEmpty();
		if (!fading && visible == thumb.visible && (visible.isEmpty() || offset == thumb.offset)) continue;

		DWM_THUMBNAIL_PROPERTIES props {};
		props.dwFlags = DWM_TNP_VISIBLE;
		if (opacity >= 0) {
			props.dwFlags |= DWM_TNP_OPACITY;
			props.opacity = static_cast<BYTE>(opacity);
		}
		props.fVisible = visible.isEmpty() ? FALSE : TRUE;
		if (props.fVisible) {
			props.dwFlags |= DWM_TNP_RECTDESTINATION;
			props.rcDestination = toRect(visible);
			if (thumb.source.isValid()) {
				props.dwFlags |= DWM_TNP_RECTSOURCE;
				props.rcSource = toRect(cropThumbSource(thumb.source, rect, visible));
			}
		}
		const auto callStart = std::chrono::steady_clock::now();
		const auto updated = SUCCEEDED(DwmUpdateThumbnailProperties(thumb.thumbnail, &props));
		const auto callMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - callStart).count();
		if (callMs > gSlowestCall.ms) {
			gSlowestCall = {.window = thumb.window, .ms = callMs, .appearing = thumb.visible.isEmpty(), .frame = gSlideFrame};
		}
		if (updated) {
			thumb.visible = visible;
			thumb.offset = offset;
			if (opacity >= 0) thumb.opacity = opacity;
		}
	}
	if (this->ownShades) this->layoutShades(camera);
	if (this->slideBackdrop.ready()) {
		// The wallpaper stays put while the windows slide: only each blur's clip follows its window.
		std::vector<SlideBackdrop::Blur> blurs;
		for (const auto& thumb: this->thumbs) {
			if (thumb.desktop < 0 || thumb.window == nullptr || thumb.fullscreen || !thumb.blurred) continue;
			const auto shift = this->leftOf(thumb.desktop, camera);
			if (!shift.has_value()) continue;
			const auto rect = thumb.rect.translated(static_cast<int>(std::lround(*shift)), 0);
			if (rect.intersects(viewport)) blurs.push_back({.window = thumb.window, .rect = rect});
		}
		this->slideBackdrop.setBlurs(blurs);
	}
}

void DesktopSlide::layoutShades(double camera) {
	std::vector<SlideShades::Shade> shades;
	std::map<qsizetype, int> offsets;
	for (const auto& thumb: std::as_const(this->thumbs)) {
		if (thumb.desktop < 0 || thumb.shaded == nullptr) continue;
		const auto shift = this->leftOf(thumb.desktop, camera);
		if (!shift.has_value()) continue;
		offsets[thumb.desktop] = static_cast<int>(std::lround(*shift));
		auto region = thumb.region;
		// Dialogs go over the windows, as pictures.
		for (const auto& still: std::as_const(this->thumbs))
			if (still.desktop == thumb.desktop && still.window == nullptr && still.shaded == nullptr) region -= still.rect;
		shades.push_back({.window = thumb.shaded, .desktop = thumb.desktop, .rect = thumb.rect, .region = region, .radius = thumb.radius,
		                  .level = std::clamp(qRound(thumb.dim.now() * 255), 0, 255)});
	}
	this->shades.sync(shades, offsets);
}

bool DesktopSlide::syncStage(bool beginNow) {
	if (!SlideStage::wanted() || !this->stage.attached()) return false;
	if (this->specialLeaves && !this->stageUnderCover()) return false;
	auto* tracker = WindowTracker::instance();
	auto* tiling = TilingManager::active();
	if (tracker == nullptr) return false;

	std::vector<SlideStage::Window> windows;
	std::vector<SlideStage::Motion> motions;
	{
		auto lock = std::lock_guard(this->mutex);
		// The touchpad swipe and fullscreen windows still go the old way. A special workspace on its way out is
		// drawn in the cover, over the stage.
		if (this->manual || !this->perDesktop || this->panelsCarried) return false;
		for (const auto& thumb: std::as_const(this->thumbs))
			if (thumb.desktop >= 0 && (thumb.fullscreen || (thumb.window != nullptr && GetPropW(thumb.window, L"qs.blur") != nullptr)))
				return false;

		const auto now = std::chrono::steady_clock::now();
		for (auto it = this->motions.begin(); it != this->motions.end(); ++it) {
			if (beginNow) it->start = now;
			const auto p1 = it->curve.p1();
			const auto p2 = it->curve.p2();
			motions.push_back({.desktop = it.key(), .from = it->from, .to = it->to, .start = SlideStage::ticks(it->start), .seconds = it->ms / 1000.0,
			                   .curve = {.x1 = p1.x(), .y1 = p1.y(), .x2 = p2.x(), .y2 = p2.y()}});
		}

		const auto xray = HyprBlur::options().value(QStringLiteral("xray")).toBool();
		for (const auto& thumb: std::as_const(this->thumbs)) {
			if (thumb.desktop < 0 || thumb.shaded != nullptr) continue;
			auto* source = thumb.window != nullptr ? thumb.window : thumb.still;
			if (source == nullptr) continue;
			SlideStage::Window window {.source = source, .desktop = thumb.desktop, .rect = thumb.rect};
			if (thumb.window != nullptr) {
				auto* tracked = tracker->windowFor(thumb.window);
				RECT box {};
				const auto kind = GetWindowRgnBox(thumb.window, &box);
				if (kind == SIMPLEREGION || kind == COMPLEXREGION)
					window.region = QRect(box.left, box.top, box.right - box.left, box.bottom - box.top);
				window.radius = DwindleScene::cornerRadius(thumb.window);
				window.blurred = HyprBlur::instance()->drawnElsewhere(thumb.window);
				window.seesWindows = window.blurred && !xray && tracked != nullptr && tiling != nullptr && !tiling->isTiled(tracked);
				if (thumb.fadesAlpha) window.alpha = thumb.alpha;
				for (const auto& other: std::as_const(this->thumbs))
					if (other.shaded == thumb.window && other.desktop == thumb.desktop) window.dim = other.dim;
			} else {
				window.region = thumb.source;
			}
			windows.push_back(window);
		}
	}
	const auto shown = this->stage.show(windows, motions);
	if (!this->staged.exchange(shown) && shown) {
		// The thumbnails may have been laid out on the way here: left showing, they would stand still over the stage.
		auto lock = std::lock_guard(this->mutex);
		for (auto& thumb: this->thumbs) {
			if (thumb.thumbnail == nullptr || thumb.visible.isEmpty() || !hideThumbnail(thumb.thumbnail)) continue;
			thumb.visible = QRect();
		}
		this->slideBackdrop.setBlurs({});
		this->shades.clear();
	}
	return shown;
}

void DesktopSlide::leaveStage() {
	if (!this->staged.exchange(false)) return;
	{
		auto lock = std::lock_guard(this->mutex);
		auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - this->startedAt).count();
		auto camera = this->cameraFrom + (this->cameraTo - this->cameraFrom) * static_cast<double>(this->slideCurve.at(static_cast<float>(this->slideSpent(elapsed))));
		this->layoutThumbs(this->manual ? this->manualCamera : camera);
	}
	// The stage still covers the screen while the cover turns clear.
	if (!this->coverClear && this->slideBackdrop.ready()) {
		this->slideBackdrop.show(this->overlay);
		this->clearCover();
	}
	this->stage.clear();
	qCInfo(logSlide) << "The thumbnails take the slide over from the stage";
}

void DesktopSlide::previewFocus(qsizetype to) {
	if (this->overlay == nullptr || !FocusShadow::instance()->ownsWorkspaceFocus()) return;
	auto* focused = FocusShadow::instance()->focusAfterSwitch(to);
	auto* dim = InactiveDim::instance();
	auto* decorations = DecorationManager::instance();
	auto* tracker = WindowTracker::instance();
	const auto strength = dim->strength();
	const auto dimming = dim->enabled();
	QHash<HWND, DimLevel> shades;
	QHash<HWND, DimLevel> alphas;
	{
		auto lock = std::lock_guard(this->mutex);
		for (const auto& thumb: std::as_const(this->thumbs)) {
			if (dimming && thumb.shaded != nullptr && !shades.contains(thumb.shaded)) {
				const auto goal = thumb.shaded == focused ? 0.0f : strength;
				auto level = thumb.dim.toward(goal);
				if (level.start == 0) level.start = dimNowMs();
				shades.insert(thumb.shaded, level);
			}
			if (thumb.fadesAlpha && thumb.window != nullptr && !alphas.contains(thumb.window)) {
				const auto goal = static_cast<float>(decorations->alphaFor(tracker != nullptr ? tracker->windowFor(thumb.window) : nullptr, thumb.window == focused)) / 255;
				auto level = thumb.alpha.toward(goal);
				if (level.start == 0) level.start = dimNowMs();
				alphas.insert(thumb.window, level);
			}
		}
		for (auto& thumb: this->thumbs) {
			if (thumb.shaded != nullptr) thumb.dim = shades.value(thumb.shaded, thumb.dim);
			if (thumb.fadesAlpha && thumb.window != nullptr) thumb.alpha = alphas.value(thumb.window, thumb.alpha);
		}
	}
	for (auto it = shades.cbegin(); it != shades.cend(); ++it) InactiveDim::setLevel(it.key(), it.value());
	for (auto it = alphas.cbegin(); it != alphas.cend(); ++it) decorations->fadeTo(it.key(), it.value());
	if (this->staged.load() && !this->syncStage()) this->leaveStage();
	qCDebug(logSlide) << "Focus preview toward desktop" << to << "focuses" << focused;
}

void DesktopSlide::loadAnimation() {
	const auto& tree = LuaConfig::instance()->animations();
	const auto animation = tree.animation(QStringLiteral("workspacesIn"));
	this->slideMs = animation.enabled ? animation.durationMs() : 0.0;
	this->slideCurve = tree.bezier(animation.curve);
	qCDebug(logSlide) << "Desktop slide follows" << animation.source << this->slideMs << "ms" << animation.curve;
}

double DesktopSlide::slideSpent(double elapsed) const {
	return this->slideMs <= 0.0 ? 1.0 : std::clamp(elapsed / this->slideMs, 0.0, 1.0);
}

DesktopSlide::Motion DesktopSlide::motionFor(
    const QString& leaf,
    double from,
    double to,
    std::chrono::steady_clock::time_point now
) const {
	const auto& tree = LuaConfig::instance()->animations();
	const auto animation = tree.animation(leaf);
	return {.from = from, .to = to, .start = now, .ms = animation.enabled ? animation.durationMs() : 0.0, .curve = tree.bezier(animation.curve)};
}

double DesktopSlide::motionAt(const Motion& motion, std::chrono::steady_clock::time_point now) {
	const auto elapsed = std::chrono::duration<double, std::milli>(now - motion.start).count();
	const auto spent = motion.ms <= 0.0 ? 1.0 : std::clamp(elapsed / motion.ms, 0.0, 1.0);
	return motion.from + (motion.to - motion.from) * static_cast<double>(motion.curve.at(static_cast<float>(spent)));
}

std::optional<double> DesktopSlide::leftOf(qsizetype desktop, double camera) const {
	if (this->perDesktop && !this->manual) {
		const auto motion = this->motions.constFind(desktop);
		if (motion == this->motions.cend()) return std::nullopt;
		return motionAt(motion.value(), std::chrono::steady_clock::now());
	}
	const auto base = this->bases.constFind(desktop);
	if (base == this->bases.cend()) return std::nullopt;
	return base.value() - camera;
}

bool DesktopSlide::motionsDone(std::chrono::steady_clock::time_point now) const {
	for (const auto& motion: this->motions) {
		if (std::chrono::duration<double, std::milli>(now - motion.start).count() < motion.ms) return false;
	}
	return true;
}

void DesktopSlide::run() {
	auto last = std::chrono::steady_clock::now();
	auto period = refreshPeriodMs();
	// Frame pacing of this slide, written to logs/slide-frames.log when RICEPORT_SLIDE_FRAMES=1.
	static const auto measure = qEnvironmentVariableIntValue("RICEPORT_SLIDE_FRAMES") == 1;
	int frames = 0;
	int late = 0;
	double worstGap = 0;
	double worstLayout = 0;
	double layoutTotal = 0;
	const auto began = last;
	gSlowestCall = {};
	gSlideFrame = 0;
	while (!this->stop.load()) {
		++gSlideFrame;
		do {
			waitForFrame();
		} while (!this->stop.load()
		         && std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - last)
		                    .count()
		                < period * 0.75);
		const auto now = std::chrono::steady_clock::now();
		if (frames > 0) {
			const auto gapMs = std::chrono::duration<double, std::milli>(now - last).count();
			worstGap = std::max(worstGap, gapMs);
			if (gapMs > period * 1.5) ++late;
		}
		last = now;
		auto lock = std::lock_guard(this->mutex);
		auto elapsed = std::chrono::duration<double, std::milli>(last - this->startedAt).count();
		auto progress = this->slideSpent(elapsed);
		auto camera = this->cameraFrom + (this->cameraTo - this->cameraFrom) * static_cast<double>(this->slideCurve.at(static_cast<float>(progress)));
		if (!this->staged.load()) this->layoutThumbs(this->manual ? this->manualCamera : camera);
		this->layoutSpecial();
		{
			const auto layoutMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - now).count();
			worstLayout = std::max(worstLayout, layoutMs);
			layoutTotal += layoutMs;
			++frames;
		}
		if (this->manual) continue;

		if (elapsed >= this->slideMs * COMMIT_SHARE && !this->commitSent) {
			this->commitSent = true;
			QMetaObject::invokeMethod(this, &DesktopSlide::onCommit, Qt::QueuedConnection);
		}
		const auto done = this->perDesktop ? this->motionsDone(last) : progress >= 1.0;
		if (done && !this->settledSent) {
			this->settledSent = true;
			QMetaObject::invokeMethod(this, &DesktopSlide::onSettled, Qt::QueuedConnection);
		}
	}
	if (frames > 0)
		qCInfo(logSlide).nospace() << "Slide to " << this->target << ": " << frames << " frames, " << late << " late, worst gap "
		                           << worstGap << " ms, placing " << layoutTotal / frames << " ms on average, worst " << worstLayout << " ms";
	if (measure && frames > 0) {
		QFile file(qEnvironmentVariable("LOCALAPPDATA") + QStringLiteral("/Riceport/logs/slide-frames.log"));
		if (file.open(QIODevice::Append | QIODevice::Text)) {
			const auto total = std::chrono::duration<double, std::milli>(last - began).count();
			file.write(QStringLiteral("%1 a %2: %3 frames en %4 ms (periodo %5)%14, tarde %6, hueco mayor %7 ms, colocar: media %8 ms, peor %9 ms; llamada más lenta %10 ms en la imagen %11 (%12) %13\n")
			               .arg(QTime::currentTime().toString(QStringLiteral("HH:mm:ss.zzz")))
			               .arg(this->target)
			               .arg(frames)
			               .arg(total, 0, 'f', 0)
			               .arg(period, 0, 'f', 2)
			               .arg(late)
			               .arg(worstGap, 0, 'f', 1)
			               .arg(layoutTotal / frames, 0, 'f', 2)
			               .arg(worstLayout, 0, 'f', 2)
			               .arg(gSlowestCall.ms, 0, 'f', 2)
			               .arg(gSlowestCall.frame)
			               .arg(gSlowestCall.appearing ? QStringLiteral("al aparecer") : QStringLiteral("moviéndose"))
			               .arg(slowWindowTitle(gSlowestCall.window))
			               .arg(this->staged.load() ? QStringLiteral(" [escenario]") : QString())
			               .toUtf8());
		}
	}
}

void DesktopSlide::onCommit() {
	{
		auto lock = std::lock_guard(this->mutex);
		if (!this->commitSent || this->manual) return;
	}
	VirtualDesktops::instance()->commitSwitch();
	this->setClickThrough(true);
}

void DesktopSlide::setClickThrough(bool through) {
	if (this->overlay == nullptr) return;
	auto style = GetWindowLongPtrW(this->overlay, GWL_EXSTYLE);
	auto wanted =
	    through ? style | WS_EX_TRANSPARENT : style & ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
	if (wanted != style) SetWindowLongPtrW(this->overlay, GWL_EXSTYLE, wanted);
}

void DesktopSlide::onSettled() {
	qsizetype target = -1;
	std::chrono::steady_clock::time_point started;
	{
		auto lock = std::lock_guard(this->mutex);
		if (!this->settledSent) return;
		target = this->target;
		started = this->startedAt;
	}
	VirtualDesktops::instance()->commitSwitch();

	auto* desktops = VirtualDesktops::instance();
	if (desktops->currentIndex() != target && this->settleRetries++ < SETTLE_RETRIES) {
		QTimer::singleShot(SETTLE_RETRY_MS, this, &DesktopSlide::onSettled);
		return;
	}

	this->destinationRefreshPending = this->overlay != nullptr && desktops->currentIndex() == target;
	this->refreshDestination();
	QTimer::singleShot(HOLD_MS, this, [this, target, started]() {
		{
			auto lock = std::lock_guard(this->mutex);
			if (!this->settledSent || this->target != target || this->startedAt != started) return;
		}
		this->finish();
	});
}

void DesktopSlide::findPinned() {
	this->pinned.clear();
	auto* desktops = VirtualDesktops::instance();
	auto* tracker = WindowTracker::instance();
	for (auto* hwnd: topLevelWindows()) {
		if (ownWindow(hwnd) || !topmost(hwnd)) continue;
		auto* window = tracker->windowFor(hwnd);
		if (window == nullptr || Scratchpad::holds(window) || window->minimized()) continue;
		if (desktops->isWindowPinned(hwnd)) this->pinned.insert(hwnd);
	}
}

void DesktopSlide::placeUnderPanels() {
	HWND lowest = nullptr;
	for (auto* hwnd: topLevelWindows()) {
		if (hwnd == this->overlay || hwnd == this->shades.window() || hwnd == this->stageHost.window() || !topmost(hwnd)) continue;
		if ((ownWindow(hwnd) && !ownAppWindow(hwnd)) || this->pinned.contains(hwnd)) lowest = hwnd;
	}
	constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
	SetWindowPos(this->overlay, lowest == nullptr ? HWND_TOPMOST : lowest, 0, 0, 0, 0, flags);

	wchar_t lowestClass[64] {};
	if (lowest != nullptr) GetClassNameW(lowest, lowestClass, 64);
	HWND over = nullptr;
	for (auto* hwnd = GetWindow(this->overlay, GW_HWNDPREV); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDPREV)) {
		if (IsWindowVisible(hwnd) && !ownWindow(hwnd) && !topmost(hwnd)) {
			over = hwnd;
			break;
		}
	}
	QList<HWND> floatsAbove;
	for (auto* hwnd = GetWindow(this->overlay, GW_HWNDPREV); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDPREV)) {
		if (this->pinned.contains(hwnd)) continue;
		if (IsWindowVisible(hwnd) && (ownAppWindow(hwnd) || floatsAboveTiles(hwnd))) floatsAbove.append(hwnd);
	}
	for (auto* hwnd: floatsAbove) {
		SetWindowPos(hwnd, this->overlay, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
	}
	qCDebug(logSlide) << "Cover placed under" << lowest << QString::fromWCharArray(lowestClass) << "topmost"
	                  << topmost(this->overlay) << "plain window over it" << over;
	if (over != nullptr) {
		SetWindowPos(this->overlay, PanelStack::instance()->cornerStackingAnchor(), 0, 0, 0, 0, flags);
		qCInfo(logSlide) << "A window was over the cover; raised the cover";
	}
	this->slideBackdrop.placeUnder(this->overlay);
	if (this->ownShades) this->shades.placeOver(this->overlay);
	if (this->stageUnderCover()) this->stageHost.placeUnder(this->overlay);
	else this->stageHost.placeOver(this->overlay);
}

void DesktopSlide::clearCover() {
	if (this->coverClear || this->overlay == nullptr || !this->slideBackdrop.ready()) return;
	this->coverClear = true;
	SetLayeredWindowAttributes(this->overlay, RGB(0, 0, 0), 255, LWA_COLORKEY);
	RedrawWindow(this->overlay, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
	for (auto* thumbnail: std::as_const(this->coverWallpaper)) setThumbnailShown(thumbnail, false);
	qCDebug(logSlide) << "The cover is clear: the blurs go under it";
}

void DesktopSlide::prepareBackdrop() {
	if (this->slideBackdrop.ready() && (!this->stage.attached() || this->swiping || this->specialLeaves)) {
		this->clearCover();
		return;
	}
	if (std::exchange(this->coverClear, false)) {
		// A window once keyed by color takes a picture again only after it has stopped being layered.
		const auto style = GetWindowLongPtrW(this->overlay, GWL_EXSTYLE);
		SetWindowLongPtrW(this->overlay, GWL_EXSTYLE, style & ~static_cast<LONG_PTR>(WS_EX_LAYERED));
		SetWindowLongPtrW(this->overlay, GWL_EXSTYLE, style);
		for (auto* thumbnail: std::as_const(this->coverWallpaper)) setThumbnailShown(thumbnail, true);
		this->wallCover = nullptr;
	}
	if (this->wallMonitor != this->monitor || this->wallKey != wallpaperKey()) this->takeWallPicture();
	if (this->wallDc == nullptr || this->wallCover == this->overlay) return;

	auto* screen = GetDC(nullptr);
	POINT origin {this->monitor.x(), this->monitor.y()};
	SIZE size {this->monitor.width(), this->monitor.height()};
	POINT source {0, 0};
	BLENDFUNCTION blend {AC_SRC_OVER, 0, 255, 0};
	const auto pictured = UpdateLayeredWindow(
	    this->overlay,
	    screen,
	    &origin,
	    &size,
	    this->wallDc,
	    &source,
	    0,
	    &blend,
	    ULW_OPAQUE
	);
	if (pictured) this->wallCover = this->overlay;
	else qCWarning(logSlide) << "The cover took no picture" << GetLastError();
	ReleaseDC(nullptr, screen);
}

void DesktopSlide::takeWallPicture() {
	this->releaseBackdrop();
	this->wallMonitor = this->monitor;
	this->wallKey = wallpaperKey();
	auto* screen = GetDC(nullptr);
	const auto width = this->monitor.width();
	const auto height = this->monitor.height();
	BITMAPINFO info {};
	info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	info.bmiHeader.biWidth = width;
	info.bmiHeader.biHeight = -height;
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	void* bits = nullptr;
	this->wallBitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
	this->wallDc = CreateCompatibleDC(screen);
	SelectObject(this->wallDc, this->wallBitmap);

	RECT fill {0, 0, width, height};
	FillRect(this->wallDc, &fill, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
	auto taken = false;
	if (auto* desktop = GetShellWindow()) {
		RECT r {};
		GetWindowRect(desktop, &r);
		auto* full = CreateCompatibleDC(screen);
		auto* fullBitmap = CreateCompatibleBitmap(screen, r.right - r.left, r.bottom - r.top);
		auto* fullPrevious = SelectObject(full, fullBitmap);
		taken = PrintWindow(desktop, full, PW_RENDERFULLCONTENT)
		     && BitBlt(this->wallDc, 0, 0, width, height, full, this->monitor.x() - r.left, this->monitor.y() - r.top, SRCCOPY);
		SelectObject(full, fullPrevious);
		DeleteObject(fullBitmap);
		DeleteDC(full);
	}
	GdiFlush();
	ReleaseDC(nullptr, screen);
	// Black this time; the next slide tries again.
	if (!taken) this->wallKey.clear();
	qCDebug(logSlide) << "Took the wallpaper's picture" << taken << this->monitor;
}

void DesktopSlide::releaseBackdrop() {
	if (this->wallDc != nullptr) DeleteDC(this->wallDc);
	if (this->wallBitmap != nullptr) DeleteObject(this->wallBitmap);
	this->wallDc = nullptr;
	this->wallBitmap = nullptr;
	this->wallMonitor = {};
	this->wallKey.clear();
	this->wallCover = nullptr;
}

void DesktopSlide::finish() {
	this->destinationRefreshPending = false;
	this->stop.store(true);
	if (this->worker.joinable()) this->worker.join();
	if (this->panelsCarried) {
		PanelStack::instance()->setCoverOverPanels(false);
		this->panelsCarried = false;
	}
	raiseFloats();
	if (this->overlay != nullptr) {
		// Both at once, the backdrop first: with the cover gone before it, a frame composed in between
		// showed the blurred wallpaper over the real windows.
		constexpr UINT hideFlags = SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
		auto* batch = BeginDeferWindowPos(5);
		// Not busy any more for the dim, which comes back in the same order.
		auto* cover = std::exchange(this->overlay, nullptr);
		InactiveDim::instance()->comeBack(&batch);
		this->overlay = cover;
		if (batch != nullptr && this->slideBackdrop.window() != nullptr)
			batch = DeferWindowPos(batch, this->slideBackdrop.window(), nullptr, 0, 0, 0, 0, hideFlags);
		if (batch != nullptr) batch = DeferWindowPos(batch, this->overlay, nullptr, 0, 0, 0, 0, hideFlags);
		if (batch != nullptr && this->stageHost.window() != nullptr)
			batch = DeferWindowPos(batch, this->stageHost.window(), nullptr, 0, 0, 0, 0, hideFlags);
		if (batch != nullptr && this->ownShades) batch = DeferWindowPos(batch, this->shades.window(), nullptr, 0, 0, 0, 0, hideFlags);
		if (batch == nullptr || !EndDeferWindowPos(batch)) {
			this->stageHost.hide();
			if (this->ownShades) ShowWindow(this->shades.window(), SW_HIDE);
			this->slideBackdrop.hide();
			ShowWindow(this->overlay, SW_HIDE);
		}
		this->slideBackdrop.setBlurs({});
		this->overlay = nullptr;
		InactiveDim::instance()->comeBack();
		this->overlay = this->liveOverlay;
		DwmFlush();
	}
	this->staged.store(false);
	this->stage.clear();
	this->shades.clear();
	this->ownShades = false;
	for (const auto& thumb: this->thumbs) this->releaseThumb(thumb);
	this->thumbs.clear();
	this->releaseSpecial();
	this->bases.clear();
	this->motions.clear();
	this->perDesktop = false;
	this->target = -1;
	this->settledSent = false;
	this->commitSent = false;
	StateLink::instance()->sendSliding(false);
	if (this->overlay == nullptr) return;
	this->overlay = nullptr;
	PanelStack::instance()->setCoverActive(false);
	PanelStack::instance()->restack(this->raised);
	// The shell answers that request later, maybe while the foreground is still passing from window to window.
	QTimer::singleShot(PANEL_RECHECK_MS, this, [] { PanelStack::instance()->recheckFullscreenApp(); });
	this->raised.clear();
	if (this->liveWarmPending) this->liveWarmTimer.start(0);
}

void waitForCompositorFrame() { waitForFrame(); }
double compositorRefreshMs() { return refreshPeriodMs(); }

}
