#include "slide_backdrop.hpp"

#include <vector>

#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <qloggingcategory.h>

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logSlideBackdrop, "riceport.wm.slide.backdrop", QtWarningMsg);

using Microsoft::WRL::ComPtr;

constexpr auto HostClass = L"Riceport.SlideBackdrop";
constexpr WORD SharedThumbnailOrdinal = 147;
constexpr DWORD SharedThumbnailKind = 2;
constexpr DWORD CompositionThumbnail = 0x04000000;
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
	ComPtr<IDCompositionDesktopDevice> device;
	ComPtr<IDCompositionTarget> target;
	ComPtr<IDCompositionVisual2> root;
	struct Copy {
		ComPtr<IDCompositionVisual> visual;
		HTHUMBNAIL handle = nullptr;
	};
	std::vector<Copy> copies;
};

SlideBackdrop::~SlideBackdrop() { this->destroy(); }

bool SlideBackdrop::create(const QRect& monitor, const QList<HWND>& sources) {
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
	    WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TRANSPARENT, HostClass, L"",
	    WS_POPUP, monitor.x(), monitor.y(), monitor.width(), monitor.height(), nullptr, nullptr, instance, nullptr);
	if (this->host == nullptr) return false;
	BOOL disableTransitions = TRUE;
	DwmSetWindowAttribute(this->host, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));

	this->impl = new Impl();
	auto& impl = *this->impl;
	ComPtr<ID3D11Device> d3d;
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
		if (!made) break;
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

void SlideBackdrop::show(HWND cover) const {
	if (this->host == nullptr) return;
	this->placeUnder(cover);
	ShowWindow(this->host, SW_SHOWNOACTIVATE);
	this->placeUnder(cover);
}

void SlideBackdrop::hide() const {
	if (this->host != nullptr) ShowWindow(this->host, SW_HIDE);
}

} // namespace qs::windows
