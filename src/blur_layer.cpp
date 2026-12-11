#include "blur_layer.hpp"

#include <algorithm>
#include <atomic>
#include <map>

#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <qloggingcategory.h>
#include <qthread.h>
#include <qtimer.h>

#include "dwindle_scene.hpp"
#include "elevated_helper/client.hpp"
#include "panel_stack.hpp"
#include "blur_sources.hpp"
#include "hypr_blur.hpp"
#include "mouse_hook.hpp"
#include "scratchpad.hpp"
#include "slide_backdrop.hpp"
#include "tiling.hpp"
#include "util.hpp"
#include "virtual_desktops.hpp"
#include "window_tracker.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logBlurLayer, "riceport.wm.blur.layer", QtWarningMsg);

constexpr auto LAYER_PROP = L"qs.blurlayer";
constexpr UINT PLACE_FLAGS = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;

using Microsoft::WRL::ComPtr;
using blur::Behind;
using blur::cloaked;
using blur::frameOf;
using blur::topmost;

// How long a window takes at most to answer a change of order, asked for without waiting.
constexpr int ORDER_SETTLE_MS = 80;
// The blur stays live this long after the pointer stops, and this far around its window: the pointer's own size.
constexpr int POINTER_CALM_MS = 250;
constexpr int POINTER_REACH = 64;
std::atomic<BlurLayer*> gLayer = nullptr; // NOLINT
std::atomic<bool> gPointerPending = false; // NOLINT
constexpr auto FLOAT_CLASS = L"Riceport.FloatBlur";

LRESULT CALLBACK floatProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
	if (msg == WM_NCHITTEST) return HTTRANSPARENT;
	if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

// Pinning is a COM call into the shell, and while it waits the thread takes other messages: done
// from inside an update (the scene hiding), the scene's own timers would run in the middle of it.
void pinLater(HWND hwnd) {
	QTimer::singleShot(0, BlurLayer::instance(), [hwnd] {
		if (IsWindow(hwnd) && !VirtualDesktops::instance()->pinWindow(hwnd, true))
			qCDebug(logBlurLayer) << "Blur window" << hwnd << "not pinned; rebuilt on each desktop";
	});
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

struct BlurLayer::Floats {
	using Copy = blur::Copy;
	struct Entry {
		HWND host = nullptr;
		ComPtr<IDCompositionTarget> target;
		ComPtr<IDCompositionVisual2> root;
		ComPtr<IDCompositionRectangleClip> clip;
		ComPtr<IDCompositionVisual2> inner;
		ComPtr<IDCompositionGaussianBlurEffect> blur;
		std::vector<Copy> copies;
		QList<Behind> behind;
		QRect frame;
		float radius = 0;
		ULONGLONG loweringUntil = 0;
		bool live = false;
	};

	ComPtr<IDCompositionDesktopDevice> device;
	std::map<HWND, Entry> entries;
	bool failed = false;

	~Floats() {
		for (auto& [window, entry]: this->entries) this->release(entry);
	}

	bool ensureDevice() {
		if (this->device != nullptr) return true;
		if (this->failed) return false;
		ComPtr<ID3D11Device> d3d;
		ComPtr<IDXGIDevice> dxgi;
		this->failed = !(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		                                             nullptr, 0, D3D11_SDK_VERSION, d3d.GetAddressOf(), nullptr, nullptr))
		                 && SUCCEEDED(d3d.As(&dxgi))
		                 && SUCCEEDED(DCompositionCreateDevice3(dxgi.Get(), IID_PPV_ARGS(this->device.GetAddressOf()))));
		if (this->failed) {
			this->device.Reset();
			qCWarning(logBlurLayer) << "No composition device for the blur under floating windows";
		}
		return !this->failed;
	}

	static void release(Entry& entry) {
		blur::dropCopies(entry.copies, entry.inner.Get());
		if (entry.host != nullptr) DestroyWindow(entry.host);
		entry.host = nullptr;
	}

	void forget(HWND window) {
		auto found = this->entries.find(window);
		if (found == this->entries.end()) return;
		this->release(found->second);
		this->entries.erase(found);
	}

	Entry* create(HWND window, const QRect& frame) {
		static auto registered = false; // NOLINT
		auto* instance = GetModuleHandleW(nullptr);
		if (!registered) {
			WNDCLASSEXW cls {};
			cls.cbSize = sizeof(cls);
			cls.lpfnWndProc = &floatProc;
			cls.hInstance = instance;
			cls.lpszClassName = FLOAT_CLASS;
			registered = RegisterClassExW(&cls) != 0;
		}
		Entry entry;
		entry.host = CreateWindowExW(
		    WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED, FLOAT_CLASS,
		    L"", WS_POPUP, frame.x(), frame.y(), frame.width(), frame.height(), nullptr, nullptr, instance, nullptr);
		if (entry.host == nullptr) return nullptr;
		SetLayeredWindowAttributes(entry.host, 0, 255, LWA_ALPHA);
		SetPropW(entry.host, LAYER_PROP, reinterpret_cast<HANDLE>(1));
		SetPropW(entry.host, blur::OWNER_PROP, window);
		BOOL disableTransitions = TRUE;
		DwmSetWindowAttribute(entry.host, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));

		ComPtr<IDCompositionDevice3> device3;
		entry.radius = DwindleScene::cornerRadiusOf(window);
		const auto made = SUCCEEDED(this->device.As(&device3))
		               && SUCCEEDED(this->device->CreateTargetForHwnd(entry.host, TRUE, entry.target.GetAddressOf()))
		               && SUCCEEDED(this->device->CreateVisual(entry.root.GetAddressOf()))
		               && blur::roundedClip(this->device.Get(), entry.radius, entry.clip)
		               && SUCCEEDED(entry.root->SetClip(entry.clip.Get()))
		               && SUCCEEDED(this->device->CreateVisual(entry.inner.GetAddressOf()))
		               && SUCCEEDED(device3->CreateGaussianBlurEffect(entry.blur.GetAddressOf()))
		               && SUCCEEDED(entry.blur->SetStandardDeviation(blur::DEVIATION))
		               && SUCCEEDED(entry.blur->SetBorderMode(D2D1_BORDER_MODE_HARD))
		               && SUCCEEDED(entry.inner->SetEffect(entry.blur.Get()))
		               && SUCCEEDED(entry.root->AddVisual(entry.inner.Get(), FALSE, nullptr))
		               && SUCCEEDED(entry.target->SetRoot(entry.root.Get()));
		if (!made) {
			this->release(entry);
			qCWarning(logBlurLayer) << "Could not build the blur under floating window" << window;
			return nullptr;
		}
		return &this->entries.emplace(window, std::move(entry)).first->second;
	}

	void resize(Entry& entry, const QRect& frame) const {
		SetWindowPos(entry.host, nullptr, frame.x(), frame.y(), frame.width(), frame.height(),
		             SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
		blur::placeClip(entry.clip.Get(), QRect(QPoint(0, 0), frame.size()));
		entry.frame = frame;
	}

	// When the pointer is drawn into the picture, DWM redraws only the little squares it crosses, and in a square
	// wholly under the blur it leaves out the windows the blur copies: a trail of holes follows the pointer. A
	// blur that keeps changing, by too little to see, is redrawn whole in every frame and never by squares.
	bool setLive(Entry& entry, bool live) const {
		if (entry.live == live) return false;
		if (live) {
			ComPtr<IDCompositionAnimation> animation;
			if (FAILED(this->device->CreateAnimation(animation.GetAddressOf()))
			    || FAILED(animation->AddSinusoidal(0, blur::DEVIATION, 0.02f, 2.0f, 0.0f))
			    || FAILED(entry.blur->SetStandardDeviation(animation.Get())))
				return false;
		} else if (FAILED(entry.blur->SetStandardDeviation(blur::DEVIATION))) return false;
		entry.live = live;
		return true;
	}

	void fill(Entry& entry, const QList<Behind>& sources) const {
		blur::dropCopies(entry.copies, entry.inner.Get());
		blur::addCopies(entry.host, this->device.Get(), entry.inner.Get(), sources, entry.frame.topLeft(), entry.copies);
		entry.behind = sources;
	}

	// Right under its window, in its band, so that it blurs whatever is there, other floating windows included.
	static void placeUnder(const Entry& entry, HWND window) {
		auto* anchor = window;
		if (topmost(window)) {
			// On its way out of the band: the blur has left already, so as not to be over it when it lands.
			if (GetTickCount64() < entry.loweringUntil) return;
			// Raised over the shell's panels for a moment: it comes back right under the lowest of them.
			const auto panels = PanelStack::instance()->aboveWindowHandles();
			for (auto* below = GetWindow(window, GW_HWNDNEXT); below != nullptr && topmost(below); below = GetWindow(below, GW_HWNDNEXT))
				if (panels.contains(below)) anchor = below;
		}
		if (GetWindow(anchor, GW_HWNDNEXT) == entry.host) return;
		const auto placed = SetWindowPos(entry.host, anchor, 0, 0, 0, 0, PLACE_FLAGS) != FALSE;
		qCDebug(logBlurLayer) << "Blur" << entry.host << "of" << window << "goes under" << anchor << "ok" << placed
		                      << "topmost" << topmost(window) << topmost(entry.host);
	}
};

BlurLayer* BlurLayer::instance() {
	static auto* layer = new BlurLayer(); // NOLINT
	return layer;
}

BlurLayer::BlurLayer(): floatsImpl(std::make_unique<Floats>()) {
	if (auto* tracker = WindowTracker::instance()) {
		QObject::connect(tracker, &WindowTracker::flushed, this, &BlurLayer::schedule);
		QObject::connect(tracker, &WindowTracker::windowRemoved, this, &BlurLayer::schedule);
	}
	QObject::connect(HyprBlur::instance(), &HyprBlur::changed, this, &BlurLayer::schedule);
	this->calmTimer.setSingleShot(true);
	this->calmTimer.setInterval(POINTER_CALM_MS);
	QObject::connect(&this->calmTimer, &QTimer::timeout, this, &BlurLayer::calm);
	gLayer.store(this);
	this->orderTimer.setSingleShot(true);
	this->orderTimer.setInterval(ORDER_SETTLE_MS);
	QObject::connect(&this->orderTimer, &QTimer::timeout, this, &BlurLayer::schedule);
	elevated::onOrder([this](HWND window, bool lowered) {
		if (QThread::currentThread() == this->thread()) this->onOrder(window, lowered);
	});
	if (auto* scratchpad = Scratchpad::instance()) {
		QObject::connect(scratchpad, &Scratchpad::membershipChanged, this, &BlurLayer::schedule);
		QObject::connect(scratchpad, &Scratchpad::shownChanged, this, &BlurLayer::schedule);
	}
	this->schedule();
}

BlurLayer::~BlurLayer() { gLayer.store(nullptr); }

void BlurLayer::notePointer() {
	auto* layer = gLayer.load();
	if (layer == nullptr || gPointerPending.exchange(true)) return;
	QMetaObject::invokeMethod(layer, &BlurLayer::pointerMoved, Qt::QueuedConnection);
}

void BlurLayer::pointerMoved() {
	gPointerPending.store(false);
	auto& impl = *this->floatsImpl;
	POINT at {};
	if (impl.entries.empty() || impl.device == nullptr || !GetCursorPos(&at)) return;
	auto over = false;
	auto changed = false;
	for (auto& [window, entry]: impl.entries) {
		if (!entry.frame.adjusted(-POINTER_REACH, -POINTER_REACH, POINTER_REACH, POINTER_REACH).contains(at.x, at.y)) continue;
		over = true;
		changed |= impl.setLive(entry, true);
	}
	if (changed) impl.device->Commit();
	if (over) this->calmTimer.start();
}

void BlurLayer::calm() {
	auto& impl = *this->floatsImpl;
	auto changed = false;
	for (auto& [window, entry]: impl.entries) changed |= impl.setLive(entry, false);
	if (changed) impl.device->Commit();
}

bool BlurLayer::draws(TrackedWindow* window) {
	if (window == nullptr || !HyprBlur::wanted(window) || Scratchpad::holds(window)) return false;
	auto* tiling = TilingManager::instance();
	return tiling != nullptr && tiling->isTiled(window);
}

bool BlurLayer::floats(TrackedWindow* window) {
	if (window == nullptr || !HyprBlur::wanted(window)) return false;
	// In a special workspace the tiled ones too: what lies behind them is not only the wallpaper.
	if (Scratchpad::holds(window)) return Scratchpad::blursItself(window) && Scratchpad::instance()->resting();
	auto* tiling = TilingManager::instance();
	return tiling != nullptr && !tiling->isTiled(window);
}

bool BlurLayer::ours(TrackedWindow* window) {
	return draws(window) || floats(window) || (window != nullptr && HyprBlur::wanted(window) && Scratchpad::blursItself(window));
}

HWND BlurLayer::floatBlurWindow(HWND window) const {
	const auto found = this->floatsImpl->entries.find(window);
	return found == this->floatsImpl->entries.end() ? nullptr : found->second.host;
}

HWND BlurLayer::layerWindow(const QRect& monitor) const {
	const auto found = std::ranges::find_if(this->monitors, [&monitor](const Monitor& m) { return m.rect == monitor; });
	return found == this->monitors.end() || found->layer == nullptr ? nullptr : found->layer->window();
}

// The window moves when its app gets to it. One that leaves the topmost band lands on top of the normal one:
// its blur goes there first and stays under it.
void BlurLayer::onOrder(HWND window, bool lowered) {
	const auto found = this->floatsImpl->entries.find(window);
	if (found == this->floatsImpl->entries.end()) return;
	if (lowered && topmost(window)) {
		found->second.loweringUntil = GetTickCount64() + ORDER_SETTLE_MS;
		if (topmost(found->second.host)) SetWindowPos(found->second.host, HWND_NOTOPMOST, 0, 0, 0, 0, PLACE_FLAGS);
	}
	this->orderTimer.start();
}

bool BlurLayer::isLayerWindow(HWND hwnd) { return hwnd != nullptr && GetPropW(hwnd, LAYER_PROP) != nullptr; }

void BlurLayer::setWallpaperWanted(bool wanted) {
	if (std::exchange(this->wallpaperWanted, wanted) == wanted) return;
	qCInfo(logBlurLayer) << "The shell's panels" << (wanted ? "blur" : "no longer blur") << "the wallpaper";
	this->schedule();
}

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
	QList<HWND> floating;
	for (auto* window: tracker->windows()) {
		blur->sync(window);
		auto* hwnd = window->hwnd();
		if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || cloaked(hwnd)) continue;
		if (BlurLayer::draws(window)) drawn.append(hwnd);
		// One still out of sight may yet be tiled: its blur waits until it has its place.
		else if (!isEarlyParked(hwnd) && BlurLayer::floats(window)) floating.append(hwnd);
	}
	this->updateFloats(floating);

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
			if (!this->wallpaperWanted) continue;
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
			layer->useStill();
			SetPropW(layer->window(), LAYER_PROP, reinterpret_cast<HANDLE>(1));
			if (!blurs.empty()) ShowWindow(layer->window(), SW_SHOWNOACTIVATE);
			pinLater(layer->window());
			monitor.layer = std::move(layer);
			monitor.sources = sources;
		}
		// Kept only for its picture of the wallpaper.
		if (blurs.empty()) continue;

		auto* host = monitor.layer->window();
		auto* top = sources.last();
		auto* above = GetWindow(top, GW_HWNDPREV);
		if (above != host) SetWindowPos(host, above != nullptr ? above : HWND_TOP, 0, 0, 0, 0, PLACE_FLAGS);
		if (!IsWindowVisible(host)) ShowWindow(host, SW_SHOWNOACTIVATE);
		monitor.layer->setBlurs(blurs);
	}
}

void BlurLayer::updateFloats(const QList<HWND>& floating) {
	auto& impl = *this->floatsImpl;
	std::vector<HWND> gone;
	for (const auto& [window, entry]: impl.entries)
		if (!floating.contains(window)) gone.push_back(window);
	for (auto* window: gone) impl.forget(window);
	const auto watch = !floating.isEmpty();
	if (watch != this->watchingPointer) {
		this->watchingPointer = watch;
		if (watch) MouseHook::instance()->acquire();
		else MouseHook::instance()->release();
	}
	if (floating.isEmpty() || !impl.ensureDevice()) {
		if (!gone.empty() && impl.device != nullptr) impl.device->Commit();
		return;
	}

	std::vector<HWND> freshWindows;
	for (auto* window: floating) {
		const auto frame = frameOf(window);
		if (frame.isEmpty()) {
			impl.forget(window);
			continue;
		}
		auto found = impl.entries.find(window);
		auto* entry = found != impl.entries.end() ? &found->second : impl.create(window, frame);
		if (entry == nullptr) continue;
		const auto fresh = entry->frame.isNull();
		if (entry->frame != frame) {
			impl.resize(*entry, frame);
			entry->behind.clear();
		}
		const auto sources = blur::behind(window, QList<HWND> {entry->host} + Scratchpad::instance()->coveredBy(window), frame);
		if (sources != entry->behind) impl.fill(*entry, sources);
		Floats::placeUnder(*entry, window);
		if (fresh) freshWindows.push_back(window);
	}
	impl.device->Commit();
	// Shown once their content is committed, so a new one never shows empty.
	for (auto* window: freshWindows) {
		auto found = impl.entries.find(window);
		if (found == impl.entries.end()) continue;
		ShowWindow(found->second.host, SW_SHOWNOACTIVATE);
		pinLater(found->second.host);
		Floats::placeUnder(found->second, window);
	}
}

void BlurLayer::updateNow() {
	this->pending = false;
	this->update();
}

void BlurLayer::settleNow() {
	this->updateNow();
	DwmFlush();
}

} // namespace qs::windows
