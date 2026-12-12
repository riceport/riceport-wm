#include "slide_backdrop.hpp"

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <qloggingcategory.h>
#include <qobject.h>

#include "blur_layer.hpp"
#include "blurred_wallpaper.hpp"
#include "dwindle_scene.hpp"
#include "util.hpp"
#include "panel_stack.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logSlideBackdrop, "riceport.wm.slide.backdrop", QtWarningMsg);

using Microsoft::WRL::ComPtr;

constexpr auto HostClass = L"Riceport.SlideBackdrop";
constexpr WORD SharedThumbnailOrdinal = 147;
constexpr DWORD SharedThumbnailKind = 2;
constexpr DWORD CompositionThumbnail = 0x04000000;
// The scene's blur (dwindle_scene.cpp addBlur): same deviation, same border mode.
constexpr float BlurDeviation = 12.0f;
using CreateThumbnailVisual = HRESULT(WINAPI*)(HWND, HWND, DWORD, DWM_THUMBNAIL_PROPERTIES*, void*, void**, HTHUMBNAIL*);

LRESULT CALLBACK hostProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
	if (msg == WM_NCHITTEST) return HTTRANSPARENT;
	if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

QRect rectOf(HWND hwnd) {
	RECT r {};
	if (!GetWindowRect(hwnd, &r)) return {};
	return {r.left, r.top, r.right - r.left, r.bottom - r.top};
}

HRESULT createThumbnail(HWND host, HWND source, IDCompositionDesktopDevice* device, DWM_THUMBNAIL_PROPERTIES* props,
                        IDCompositionVisual** visual, HTHUMBNAIL* handle) {
	static auto create = reinterpret_cast<CreateThumbnailVisual>(
	    GetProcAddress(GetModuleHandleW(L"dwmapi.dll"), MAKEINTRESOURCEA(SharedThumbnailOrdinal)));
	if (create == nullptr) return E_NOTIMPL;
	__try {
		return create(host, source, SharedThumbnailKind, props, device, reinterpret_cast<void**>(visual), handle);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return E_FAIL;
	}
}

} // namespace

struct SlideBackdrop::Impl {
	ComPtr<ID3D11Device> d3d;
	ComPtr<IDCompositionDesktopDevice> device;
	ComPtr<IDCompositionTarget> target;
	ComPtr<IDCompositionVisual2> root;
	struct Copy {
		ComPtr<IDCompositionVisual> visual;
		HTHUMBNAIL handle = nullptr;
	};
	std::vector<Copy> copies;

	std::mutex mutex;
	QRect monitor;
	QList<HWND> sources;
	struct Blurred {
		ComPtr<IDCompositionVisual2> container;
		ComPtr<IDCompositionRectangleClip> clip;
		ComPtr<IDCompositionVisual2> inner;
		ComPtr<IDCompositionGaussianBlurEffect> blur;
		// The picture, instead of `inner` while there is one.
		ComPtr<IDCompositionVisual2> still;
		IDCompositionSurface* picture = nullptr;
		ComPtr<IDCompositionEffectGroup> fade;
		std::vector<Copy> copies;
		QRect rect;
		float opacity = 1.0f;
		bool shown = false;
	};
	std::map<HWND, Blurred> blurred;
	// Before `moving`: the capture's last word to it can still be on its way when `moving` is gone.
	QObject relay;
	std::atomic<bool> stepQueued = false;
	std::unique_ptr<BlurredWallpaper> wallpaper;
	// A video's blur, made once for each of its pictures, whole: a live blur in DWM is redone only where the screen
	// changed, and its edges there come out wrong for a frame.
	std::unique_ptr<MovingWallpaper> moving;

	// The blurred picture, or the moving one of a video. Null for the live blur.
	IDCompositionSurface* pictureNow() {
		if (this->wallpaper == nullptr) return nullptr;
		if (auto* still = this->wallpaper->picture(); still != nullptr) {
			this->moving.reset();
			return still;
		}
		if (!this->wallpaper->movingOn()) {
			this->moving.reset();
			return nullptr;
		}
		if (this->moving == nullptr) {
			ComPtr<IDCompositionDevice> composition;
			ComPtr<ID3D11DeviceContext> context;
			this->d3d->GetImmediateContext(context.GetAddressOf());
			if (SUCCEEDED(this->device.As(&composition)))
				this->moving = MovingWallpaper::follow(composition.Get(), context.Get(), this->sources.last(), this->monitor, [this] {
					if (this->stepQueued.exchange(true)) return;
					QMetaObject::invokeMethod(&this->relay, [this] { this->step(); }, Qt::QueuedConnection);
				});
			qCInfo(logSlideBackdrop) << "The blur follows the moving wallpaper:" << (this->moving != nullptr);
		}
		return this->moving != nullptr ? this->moving->picture() : nullptr;
	}

	void step() {
		this->stepQueued = false;
		auto lock = std::lock_guard(this->mutex);
		if (this->moving != nullptr && this->moving->step()) this->device->Commit();
	}

	// Puts in the picture, or the live blur without one. Not committed.
	bool fill(HWND host, Blurred& entry) {
		auto* picture = this->pictureNow();
		const auto filled = entry.inner != nullptr || entry.still != nullptr;
		if (filled && entry.picture == picture) return true;
		ComPtr<IDCompositionVisual2> next;
		if (picture != nullptr) {
			if (entry.still == nullptr && FAILED(this->device->CreateVisual(entry.still.GetAddressOf()))) return false;
			if (FAILED(entry.still->SetContent(picture))) return false;
			next = entry.still;
		} else {
			ComPtr<IDCompositionDevice3> device3;
			if (entry.inner == nullptr
			    && !(SUCCEEDED(this->device.As(&device3)) && SUCCEEDED(this->device->CreateVisual(entry.inner.GetAddressOf()))
			         && SUCCEEDED(device3->CreateGaussianBlurEffect(entry.blur.GetAddressOf()))
			         && SUCCEEDED(entry.blur->SetStandardDeviation(BlurDeviation))
			         && SUCCEEDED(entry.blur->SetBorderMode(D2D1_BORDER_MODE_HARD))
			         && SUCCEEDED(entry.inner->SetEffect(entry.blur.Get())) && this->copySources(host, entry.inner.Get(), entry.copies)))
				return false;
			next = entry.inner;
		}
		if (FAILED(entry.container->RemoveAllVisuals()) || FAILED(entry.container->AddVisual(next.Get(), FALSE, nullptr))) return false;
		entry.picture = picture;
		return true;
	}

	bool copySources(HWND host, IDCompositionVisual2* parent, std::vector<Copy>& into) const {
		for (auto* source: this->sources) {
			const auto shown = rectOf(source);
			DWM_THUMBNAIL_PROPERTIES props {};
			props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | CompositionThumbnail;
			props.fVisible = TRUE;
			props.opacity = 255;
			props.rcSource = {0, 0, shown.width(), shown.height()};
			props.rcDestination = {0, 0, shown.width(), shown.height()};
			Copy copy;
			const auto made = SUCCEEDED(createThumbnail(host, source, this->device.Get(), &props, copy.visual.GetAddressOf(), &copy.handle))
			               && copy.visual != nullptr
			               && SUCCEEDED(copy.visual->SetOffsetX(static_cast<float>(shown.x() - this->monitor.x())))
			               && SUCCEEDED(copy.visual->SetOffsetY(static_cast<float>(shown.y() - this->monitor.y())))
			               && SUCCEEDED(parent->AddVisual(copy.visual.Get(), FALSE, nullptr));
			if (copy.handle != nullptr || copy.visual != nullptr) into.push_back(std::move(copy));
			if (!made) return false;
		}
		return true;
	}

	Blurred* blurredFor(HWND host, HWND window) {
		if (auto found = this->blurred.find(window); found != this->blurred.end()) return &found->second;
		Blurred entry;
		const auto radius = DwindleScene::cornerRadiusOf(window);
		const auto made = SUCCEEDED(this->device->CreateVisual(entry.container.GetAddressOf()))
		               && SUCCEEDED(this->device->CreateRectangleClip(entry.clip.GetAddressOf()))
		               && SUCCEEDED(entry.clip->SetTopLeftRadiusX(radius)) && SUCCEEDED(entry.clip->SetTopLeftRadiusY(radius))
		               && SUCCEEDED(entry.clip->SetTopRightRadiusX(radius)) && SUCCEEDED(entry.clip->SetTopRightRadiusY(radius))
		               && SUCCEEDED(entry.clip->SetBottomLeftRadiusX(radius)) && SUCCEEDED(entry.clip->SetBottomLeftRadiusY(radius))
		               && SUCCEEDED(entry.clip->SetBottomRightRadiusX(radius)) && SUCCEEDED(entry.clip->SetBottomRightRadiusY(radius))
		               && SUCCEEDED(entry.clip->SetLeft(0.0f)) && SUCCEEDED(entry.clip->SetTop(0.0f))
		               && SUCCEEDED(entry.clip->SetRight(0.0f)) && SUCCEEDED(entry.clip->SetBottom(0.0f))
		               && SUCCEEDED(entry.container->SetClip(entry.clip.Get()))
		               && SUCCEEDED(this->device->CreateEffectGroup(entry.fade.GetAddressOf()))
		               && SUCCEEDED(entry.fade->SetOpacity(1.0f))
		               && SUCCEEDED(entry.container->SetEffect(entry.fade.Get()))
		               && this->fill(host, entry)
		               && SUCCEEDED(this->root->AddVisual(entry.container.Get(), FALSE, nullptr));
		if (!made) {
			for (auto& copy: entry.copies)
				if (copy.handle != nullptr) DwmUnregisterThumbnail(copy.handle);
			qCWarning(logSlideBackdrop) << "No blur under" << window << "during the slide";
			return nullptr;
		}
		return &this->blurred.emplace(window, std::move(entry)).first->second;
	}
};

SlideBackdrop::~SlideBackdrop() { this->destroy(); }

QList<HWND> SlideBackdrop::wallpaperSources(const QRect& monitor) {
	QList<HWND> sources;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (!IsWindowVisible(hwnd) || (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) continue;
		if (!PanelStack::instance()->isWallpaper(hwnd)) continue;
		if (rectOf(hwnd).contains(monitor)) sources.prepend(hwnd);
	}
	return sources;
}

bool SlideBackdrop::create(const QRect& monitor, const QList<HWND>& sources, bool sharp, bool topmost) {
	this->destroy();
	if (sources.isEmpty()) return false;

	static auto registered = false; // NOLINT
	auto* instance = GetModuleHandleW(nullptr);
	if (!registered) {
		WNDCLASSEXW cls {};
		cls.cbSize = sizeof(cls);
		cls.lpfnWndProc = &hostProc;
		cls.hInstance = instance;
		cls.lpszClassName = HostClass;
		registered = RegisterClassExW(&cls) != 0;
	}
	this->host = CreateWindowExW(
	    WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT
	        | (topmost ? WS_EX_TOPMOST : WS_EX_LAYERED),
	    HostClass, L"",
	    WS_POPUP, monitor.x(), monitor.y(), monitor.width(), monitor.height(), nullptr, nullptr, instance, nullptr);
	if (this->host == nullptr) return false;
	// Over the wallpaper all the time: a layered window lets clicks through to the desktop.
	if (!topmost) SetLayeredWindowAttributes(this->host, 0, 255, LWA_ALPHA);
	BOOL disableTransitions = TRUE;
	DwmSetWindowAttribute(this->host, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));

	this->impl = new Impl();
	auto& impl = *this->impl;
	impl.monitor = monitor;
	impl.sources = sources;
	auto& d3d = impl.d3d;
	ComPtr<IDXGIDevice> dxgi;
	auto made = SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
	                                        nullptr, 0, D3D11_SDK_VERSION, d3d.GetAddressOf(), nullptr, nullptr))
	         && SUCCEEDED(d3d.As(&dxgi))
	         && SUCCEEDED(DCompositionCreateDevice3(dxgi.Get(), IID_PPV_ARGS(impl.device.GetAddressOf())))
	         && SUCCEEDED(impl.device->CreateTargetForHwnd(this->host, TRUE, impl.target.GetAddressOf()))
	         && SUCCEEDED(impl.device->CreateVisual(impl.root.GetAddressOf()))
	         && SUCCEEDED(impl.target->SetRoot(impl.root.Get()));
	// Bottom first, as the slide's cover stacked them.
	for (auto* source: sources) {
		if (!made || !sharp) break;
		const auto shown = rectOf(source);
		DWM_THUMBNAIL_PROPERTIES props {};
		props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | CompositionThumbnail;
		props.fVisible = TRUE;
		props.opacity = 255;
		props.rcSource = {0, 0, shown.width(), shown.height()};
		props.rcDestination = {0, 0, shown.width(), shown.height()};
		Impl::Copy copy;
		made = SUCCEEDED(createThumbnail(this->host, source, impl.device.Get(), &props, copy.visual.GetAddressOf(), &copy.handle))
		    && copy.visual != nullptr
		    && SUCCEEDED(copy.visual->SetOffsetX(static_cast<float>(shown.x() - monitor.x())))
		    && SUCCEEDED(copy.visual->SetOffsetY(static_cast<float>(shown.y() - monitor.y())))
		    && SUCCEEDED(impl.root->AddVisual(copy.visual.Get(), FALSE, nullptr));
		if (copy.handle != nullptr || copy.visual != nullptr) impl.copies.push_back(std::move(copy));
	}
	made = made && SUCCEEDED(impl.device->Commit());
	if (!made) {
		qCWarning(logSlideBackdrop) << "Could not build the slide's wallpaper window; the cover keeps its own";
		this->destroy();
		return false;
	}
	return true;
}

void SlideBackdrop::destroy() {
	if (this->impl != nullptr) {
		for (auto& copy: this->impl->copies)
			if (copy.handle != nullptr) DwmUnregisterThumbnail(copy.handle);
		for (auto& [window, entry]: this->impl->blurred)
			for (auto& copy: entry.copies)
				if (copy.handle != nullptr) DwmUnregisterThumbnail(copy.handle);
		delete this->impl;
		this->impl = nullptr;
	}
	if (this->host != nullptr) DestroyWindow(this->host);
	this->host = nullptr;
}

void SlideBackdrop::placeUnder(HWND cover) const {
	if (this->host == nullptr || cover == nullptr) return;
	SetWindowPos(this->host, cover, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

void SlideBackdrop::placeOver(HWND cover) const {
	if (this->host == nullptr || cover == nullptr) return;
	auto* above = GetWindow(cover, GW_HWNDPREV);
	if (above == this->host) return;
	SetWindowPos(this->host, above != nullptr ? above : HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

void SlideBackdrop::settle() const {
	if (this->impl != nullptr) this->impl->device->WaitForCommitCompletion();
}

void SlideBackdrop::show(HWND cover) const {
	if (this->host == nullptr) return;
	this->placeUnder(cover);
	ShowWindow(this->host, SW_SHOWNOACTIVATE);
	this->placeUnder(cover);
}

void SlideBackdrop::setBlurs(const std::vector<Blur>& blurs) {
	if (this->impl == nullptr || this->host == nullptr) return;
	auto& impl = *this->impl;
	auto lock = std::lock_guard(impl.mutex);
	bool changed = false;
	for (auto& [window, entry]: impl.blurred) {
		const auto wanted = std::ranges::any_of(blurs, [window](const Blur& blur) { return blur.window == window; });
		if (wanted || !entry.shown) continue;
		entry.clip->SetRight(0.0f);
		entry.clip->SetBottom(0.0f);
		entry.clip->SetLeft(0.0f);
		entry.clip->SetTop(0.0f);
		entry.shown = false;
		entry.rect = {};
		changed = true;
	}
	for (const auto& blur: blurs) {
		auto* entry = impl.blurredFor(this->host, blur.window);
		if (entry == nullptr || (entry->shown && entry->rect == blur.rect && entry->opacity == blur.opacity)) continue;
		if (entry->opacity != blur.opacity) {
			entry->fade->SetOpacity(blur.opacity);
			entry->opacity = blur.opacity;
		}
		entry->clip->SetLeft(static_cast<float>(blur.rect.left()));
		entry->clip->SetTop(static_cast<float>(blur.rect.top()));
		entry->clip->SetRight(static_cast<float>(blur.rect.left() + blur.rect.width()));
		entry->clip->SetBottom(static_cast<float>(blur.rect.top() + blur.rect.height()));
		entry->rect = blur.rect;
		entry->shown = true;
		changed = true;
	}
	if (changed) impl.device->Commit();
}

void SlideBackdrop::useStill() {
	if (this->impl == nullptr || this->impl->wallpaper != nullptr) return;
	auto& impl = *this->impl;
	impl.wallpaper = std::make_unique<BlurredWallpaper>([this] {
		auto& impl = *this->impl;
		auto lock = std::lock_guard(impl.mutex);
		for (auto& [window, entry]: impl.blurred)
			if (!impl.fill(this->host, entry)) qCWarning(logSlideBackdrop) << "The blur under" << window << "could not change";
		impl.device->Commit();
		qCDebug(logSlideBackdrop) << "Blurs from"
		                          << (impl.wallpaper->picture() != nullptr ? "the picture:"
		                              : impl.moving != nullptr             ? "the moving wallpaper:"
		                                                                   : "the live wallpaper:")
		                          << impl.blurred.size();
	});
	impl.wallpaper->start(impl.device.Get(), impl.d3d.Get(), impl.sources.last(), impl.monitor);
}

IDCompositionDesktopDevice* SlideBackdrop::device() const { return this->impl == nullptr ? nullptr : this->impl->device.Get(); }
IDCompositionVisual2* SlideBackdrop::root() const { return this->impl == nullptr ? nullptr : this->impl->root.Get(); }
ID3D11Device* SlideBackdrop::d3d() const { return this->impl == nullptr ? nullptr : this->impl->d3d.Get(); }

void SlideBackdrop::hide() const {
	if (this->host != nullptr) ShowWindow(this->host, SW_HIDE);
}

} // namespace qs::windows
