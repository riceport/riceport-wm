#include "blur_layer.hpp"

#include <algorithm>
#include <map>

#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <qloggingcategory.h>
#include <qtimer.h>

#include "dwindle_scene.hpp"
#include "hypr_blur.hpp"
#include "scratchpad.hpp"
#include "slide_backdrop.hpp"
#include "thumbnail_alpha.hpp"
#include "tiling.hpp"
#include "util.hpp"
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

using Microsoft::WRL::ComPtr;

constexpr auto FLOAT_CLASS = L"Riceport.FloatBlur";
constexpr WORD SHARED_THUMBNAIL_ORDINAL = 147;
constexpr DWORD SHARED_THUMBNAIL_KIND = 2;
constexpr DWORD COMPOSITION_THUMBNAIL = 0x04000000;
// The blur everywhere else (slide_backdrop.cpp, dwindle_scene.cpp addBlur).
constexpr float BLUR_DEVIATION = 12.0f;
constexpr int MAX_BEHIND = 24;
using CreateThumbnailVisual = HRESULT(WINAPI*)(HWND, HWND, DWORD, DWM_THUMBNAIL_PROPERTIES*, void*, void**, HTHUMBNAIL*);

LRESULT CALLBACK floatProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
	if (msg == WM_NCHITTEST) return HTTRANSPARENT;
	if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

HRESULT createThumbnail(HWND host, HWND source, IDCompositionDesktopDevice* device, DWM_THUMBNAIL_PROPERTIES* props,
                        IDCompositionVisual** visual, HTHUMBNAIL* handle) {
	static auto create = reinterpret_cast<CreateThumbnailVisual>(
	    GetProcAddress(GetModuleHandleW(L"dwmapi.dll"), MAKEINTRESOURCEA(SHARED_THUMBNAIL_ORDINAL)));
	if (create == nullptr) return E_NOTIMPL;
	__try {
		return create(host, source, SHARED_THUMBNAIL_KIND, props, device, reinterpret_cast<void**>(visual), handle);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return E_FAIL;
	}
}

QRect windowRect(HWND hwnd) {
	RECT r {};
	if (!GetWindowRect(hwnd, &r)) return {};
	return {r.left, r.top, r.right - r.left, r.bottom - r.top};
}

bool topmost(HWND hwnd) { return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0; }

QRect monitorOf(HWND hwnd) {
	MONITORINFO info {.cbSize = sizeof(MONITORINFO)};
	if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info)) return {};
	const auto& r = info.rcMonitor;
	return {r.left, r.top, r.right - r.left, r.bottom - r.top};
}

// What shows through a floating window: the windows under it that cross it, bottom first, down to
// the wallpaper. Riceport's own windows count only as the wallpaper or as blur layers.
struct Behind {
	HWND hwnd = nullptr;
	QRect rect;
	BYTE opacity = 255;
	bool operator==(const Behind&) const = default;
};

QList<Behind> behind(HWND window, HWND host, const QRect& frame) {
	QList<Behind> found;
	const auto monitor = monitorOf(window);
	auto* shell = GetShellWindow();
	for (auto* hwnd = GetWindow(window, GW_HWNDNEXT); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (hwnd == host || !IsWindowVisible(hwnd) || IsIconic(hwnd) || cloaked(hwnd)) continue;
		const auto rect = windowRect(hwnd);
		if (!rect.intersects(frame)) continue;
		if (hwnd != shell) {
			DWORD pid = 0;
			GetWindowThreadProcessId(hwnd, &pid);
			const auto wallpaper = !topmost(hwnd) && rect.contains(monitor);
			if (isRiceportProcess(pid) && !BlurLayer::isLayerWindow(hwnd) && !wallpaper) continue;
		}
		found.prepend({.hwnd = hwnd, .rect = rect, .opacity = layeredWindowAlpha(hwnd)});
		if (hwnd == shell || found.size() >= MAX_BEHIND) break;
	}
	return found;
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
	struct Copy {
		HTHUMBNAIL handle = nullptr;
		ComPtr<IDCompositionVisual> visual;
	};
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

	static void dropCopies(Entry& entry) {
		for (auto& copy: entry.copies)
			if (copy.handle != nullptr) DwmUnregisterThumbnail(copy.handle);
		entry.copies.clear();
		if (entry.inner != nullptr) entry.inner->RemoveAllVisuals();
	}

	void release(Entry& entry) const {
		dropCopies(entry);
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
		BOOL disableTransitions = TRUE;
		DwmSetWindowAttribute(entry.host, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));

		ComPtr<IDCompositionDevice3> device3;
		entry.radius = DwindleScene::cornerRadiusOf(window);
		const auto r = entry.radius;
		const auto made = SUCCEEDED(this->device.As(&device3))
		               && SUCCEEDED(this->device->CreateTargetForHwnd(entry.host, TRUE, entry.target.GetAddressOf()))
		               && SUCCEEDED(this->device->CreateVisual(entry.root.GetAddressOf()))
		               && SUCCEEDED(this->device->CreateRectangleClip(entry.clip.GetAddressOf()))
		               && SUCCEEDED(entry.clip->SetTopLeftRadiusX(r)) && SUCCEEDED(entry.clip->SetTopLeftRadiusY(r))
		               && SUCCEEDED(entry.clip->SetTopRightRadiusX(r)) && SUCCEEDED(entry.clip->SetTopRightRadiusY(r))
		               && SUCCEEDED(entry.clip->SetBottomLeftRadiusX(r)) && SUCCEEDED(entry.clip->SetBottomLeftRadiusY(r))
		               && SUCCEEDED(entry.clip->SetBottomRightRadiusX(r)) && SUCCEEDED(entry.clip->SetBottomRightRadiusY(r))
		               && SUCCEEDED(entry.root->SetClip(entry.clip.Get()))
		               && SUCCEEDED(this->device->CreateVisual(entry.inner.GetAddressOf()))
		               && SUCCEEDED(device3->CreateGaussianBlurEffect(entry.blur.GetAddressOf()))
		               && SUCCEEDED(entry.blur->SetStandardDeviation(BLUR_DEVIATION))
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
		entry.clip->SetLeft(0.0f);
		entry.clip->SetTop(0.0f);
		entry.clip->SetRight(static_cast<float>(frame.width()));
		entry.clip->SetBottom(static_cast<float>(frame.height()));
		entry.frame = frame;
	}

	void fill(Entry& entry, const QList<Behind>& sources) const {
		dropCopies(entry);
		for (const auto& source: sources) {
			DWM_THUMBNAIL_PROPERTIES props {};
			props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | COMPOSITION_THUMBNAIL;
			props.fVisible = TRUE;
			props.opacity = source.opacity;
			props.rcSource = {0, 0, source.rect.width(), source.rect.height()};
			props.rcDestination = {0, 0, source.rect.width(), source.rect.height()};
			Copy copy;
			const auto made =
			    SUCCEEDED(createThumbnail(entry.host, source.hwnd, this->device.Get(), &props, copy.visual.GetAddressOf(), &copy.handle))
			    && copy.visual != nullptr;
			if (!made) {
				if (copy.handle != nullptr) DwmUnregisterThumbnail(copy.handle);
				continue;
			}
			copy.visual->SetOffsetX(static_cast<float>(source.rect.x() - entry.frame.x()));
			copy.visual->SetOffsetY(static_cast<float>(source.rect.y() - entry.frame.y()));
			entry.inner->AddVisual(copy.visual.Get(), FALSE, nullptr);
			entry.copies.push_back(std::move(copy));
		}
		entry.behind = sources;
	}

	// Never in the topmost band: a floating window that leaves it lands on top of the normal band,
	// so it can't end up under its own blur. Under a topmost window, the top of the normal band.
	static void placeUnder(const Entry& entry, HWND window) {
		if (topmost(window)) {
			auto* above = GetWindow(entry.host, GW_HWNDPREV);
			if (topmost(entry.host) || (above != nullptr && !topmost(above)))
				SetWindowPos(entry.host, HWND_NOTOPMOST, 0, 0, 0, 0, PLACE_FLAGS);
			return;
		}
		if (GetWindow(window, GW_HWNDNEXT) != entry.host) SetWindowPos(entry.host, window, 0, 0, 0, 0, PLACE_FLAGS);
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

bool BlurLayer::floats(TrackedWindow* window) {
	if (window == nullptr || !HyprBlur::wanted(window) || Scratchpad::holds(window)) return false;
	auto* tiling = TilingManager::instance();
	return tiling != nullptr && !tiling->isTiled(window);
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
	QList<HWND> floating;
	for (auto* window: tracker->windows()) {
		blur->sync(window);
		auto* hwnd = window->hwnd();
		if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || cloaked(hwnd)) continue;
		if (BlurLayer::draws(window)) drawn.append(hwnd);
		else if (BlurLayer::floats(window)) floating.append(hwnd);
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

namespace qs::windows {

void BlurLayer::updateFloats(const QList<HWND>& floating) {
	auto& impl = *this->floatsImpl;
	std::vector<HWND> gone;
	for (const auto& [window, entry]: impl.entries)
		if (!floating.contains(window)) gone.push_back(window);
	for (auto* window: gone) impl.forget(window);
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
		const auto sources = behind(window, entry->host, frame);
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
		VirtualDesktops::instance()->pinWindow(found->second.host, true);
		Floats::placeUnder(found->second, window);
	}
}

void BlurLayer::settleNow() {
	this->pending = false;
	this->update();
	DwmFlush();
}

} // namespace qs::windows
