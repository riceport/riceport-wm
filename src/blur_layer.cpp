#include "blur_layer.hpp"

#include <algorithm>

#include <dwmapi.h>

#include <qloggingcategory.h>
#include <qtimer.h>

#include "hypr_blur.hpp"
#include "scratchpad.hpp"
#include "slide_backdrop.hpp"
#include "tiling.hpp"
#include "virtual_desktops.hpp"
#include "window_tracker.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logBlurLayer, "riceport.wm.blur.layer", QtWarningMsg);

constexpr auto LAYER_PROP = L"qs.blurlayer";
constexpr UINT PLACE_FLAGS = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;

bool cloaked(HWND hwnd) {
	DWORD value = 0;
	return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &value, sizeof(value))) && value != 0;
}

QRect frameOf(HWND hwnd) {
	RECT bounds {};
	if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds)))) return {};
	return {bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top};
}

BOOL CALLBACK collectMonitor(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
	MONITORINFO info {.cbSize = sizeof(MONITORINFO)};
	if (GetMonitorInfoW(monitor, &info)) {
		const auto& r = info.rcMonitor;
		reinterpret_cast<QList<QRect>*>(data)->append(QRect(r.left, r.top, r.right - r.left, r.bottom - r.top));
	}
	return TRUE;
}

} // namespace

BlurLayer* BlurLayer::instance() {
	static auto* layer = new BlurLayer(); // NOLINT
	return layer;
}

BlurLayer::BlurLayer() {
	if (auto* tracker = WindowTracker::instance()) {
		QObject::connect(tracker, &WindowTracker::flushed, this, &BlurLayer::schedule);
		QObject::connect(tracker, &WindowTracker::windowRemoved, this, &BlurLayer::schedule);
	}
	QObject::connect(HyprBlur::instance(), &HyprBlur::changed, this, &BlurLayer::schedule);
	if (auto* scratchpad = Scratchpad::instance()) {
		QObject::connect(scratchpad, &Scratchpad::membershipChanged, this, &BlurLayer::schedule);
		QObject::connect(scratchpad, &Scratchpad::shownChanged, this, &BlurLayer::schedule);
	}
	this->schedule();
}

BlurLayer::~BlurLayer() = default;

bool BlurLayer::draws(TrackedWindow* window) {
	if (window == nullptr || !HyprBlur::wanted(window) || Scratchpad::holds(window)) return false;
	auto* tiling = TilingManager::instance();
	return tiling != nullptr && tiling->isTiled(window);
}

bool BlurLayer::isLayerWindow(HWND hwnd) { return hwnd != nullptr && GetPropW(hwnd, LAYER_PROP) != nullptr; }

void BlurLayer::schedule() {
	if (this->pending) return;
	this->pending = true;
	QTimer::singleShot(0, this, [this] {
		this->pending = false;
		this->update();
	});
}

void BlurLayer::update() {
	auto* tracker = WindowTracker::instance();
	if (tracker == nullptr) return;
	auto* blur = HyprBlur::instance();

	QList<HWND> drawn;
	for (auto* window: tracker->windows()) {
		blur->sync(window);
		auto* hwnd = window->hwnd();
		if (!BlurLayer::draws(window) || !IsWindowVisible(hwnd) || IsIconic(hwnd) || cloaked(hwnd)) continue;
		drawn.append(hwnd);
	}

	QList<QRect> rects;
	EnumDisplayMonitors(nullptr, nullptr, &collectMonitor, reinterpret_cast<LPARAM>(&rects));
	std::erase_if(this->monitors, [&rects](const Monitor& m) { return !rects.contains(m.rect); });

	for (const auto& rect: rects) {
		auto found = std::ranges::find_if(this->monitors, [&rect](const Monitor& m) { return m.rect == rect; });
		if (found == this->monitors.end()) {
			this->monitors.push_back({.rect = rect});
			found = std::prev(this->monitors.end());
		}
		auto& monitor = *found;

		std::vector<SlideBackdrop::Blur> blurs;
		for (auto* hwnd: drawn) {
			const auto frame = frameOf(hwnd);
			if (frame.isEmpty() || !frame.intersects(rect)) continue;
			blurs.push_back({.window = hwnd, .rect = frame.translated(-rect.topLeft())});
		}
		if (blurs.empty()) {
			if (monitor.layer) monitor.layer->hide();
			continue;
		}

		const auto sources = SlideBackdrop::wallpaperSources(rect);
		if (sources.isEmpty()) continue;
		if (monitor.layer && (monitor.sources != sources || cloaked(monitor.layer->window()))) monitor.layer.reset();
		if (!monitor.layer) {
			auto layer = std::make_unique<SlideBackdrop>();
			if (!layer->create(rect, sources, false, false)) {
				qCWarning(logBlurLayer) << "Could not build the blur layer for" << rect;
				continue;
			}
			SetPropW(layer->window(), LAYER_PROP, reinterpret_cast<HANDLE>(1));
			ShowWindow(layer->window(), SW_SHOWNOACTIVATE);
			if (!VirtualDesktops::instance()->pinWindow(layer->window(), true))
				qCDebug(logBlurLayer) << "Blur layer for" << rect << "not pinned; rebuilt on each desktop";
			monitor.layer = std::move(layer);
			monitor.sources = sources;
		}

		auto* host = monitor.layer->window();
		auto* top = sources.last();
		auto* above = GetWindow(top, GW_HWNDPREV);
		if (above != host) SetWindowPos(host, above != nullptr ? above : HWND_TOP, 0, 0, 0, 0, PLACE_FLAGS);
		if (!IsWindowVisible(host)) ShowWindow(host, SW_SHOWNOACTIVATE);
		monitor.layer->setBlurs(blurs);
	}
}

} // namespace qs::windows
