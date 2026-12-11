#include "slide_shades.hpp"

#include <algorithm>
#include <utility>

#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <qloggingcategory.h>

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logSlideShades, "riceport.wm.slide.shades", QtInfoMsg);

using Microsoft::WRL::ComPtr;

constexpr auto* HOST_CLASS = L"Riceport.SlideShades";

LRESULT CALLBACK hostProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
	if (msg == WM_NCHITTEST) return HTTRANSPARENT;
	if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool sameShape(const SlideShades::Shade& a, const SlideShades::Shade& b) {
	return a.window == b.window && a.desktop == b.desktop && a.rect == b.rect && a.region == b.region && a.radius == b.radius;
}

} // namespace

struct SlideShades::Impl {
	struct Drawn {
		Shade shade;
		ComPtr<IDCompositionEffectGroup> effect;
	};
	struct Desktop {
		ComPtr<IDCompositionVisual2> visual;
		int offset = 0;
		bool shown = false;
	};

	~Impl() {
		if (this->host != nullptr) DestroyWindow(this->host);
	}

	bool build(const QRect& area);
	bool rebuild(const std::vector<Shade>& shades);
	bool add(const Shade& shade, IDCompositionVisual2* parent);

	HWND host = nullptr;
	QRect monitor;
	ComPtr<ID3D11Device> d3d;
	ComPtr<IDCompositionDesktopDevice> device;
	ComPtr<IDCompositionTarget> target;
	ComPtr<IDCompositionVisual2> root;
	ComPtr<IDCompositionSurface> black;
	std::vector<Drawn> drawn;
	std::map<qsizetype, Desktop> desktops;
};

bool SlideShades::Impl::build(const QRect& area) {
	static const auto registered = [] {
		WNDCLASSW cls {};
		cls.hInstance = GetModuleHandleW(nullptr);
		cls.lpfnWndProc = &hostProc;
		cls.lpszClassName = HOST_CLASS;
		return RegisterClassW(&cls) != 0;
	}();
	if (!registered) return false;
	this->monitor = area;
	this->host = CreateWindowExW(
	    WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
	    HOST_CLASS, L"", WS_POPUP, area.x(), area.y(), area.width(), area.height(), nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
	if (this->host == nullptr) return false;
	SetLayeredWindowAttributes(this->host, 0, 255, LWA_ALPHA);
	BOOL disable = TRUE;
	DwmSetWindowAttribute(this->host, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));

	ComPtr<IDXGIDevice> dxgi;
	ComPtr<ID3D11Texture2D> texture;
	ComPtr<ID3D11RenderTargetView> view;
	ComPtr<ID3D11DeviceContext> context;
	POINT offset {};
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
	                             D3D11_SDK_VERSION, this->d3d.GetAddressOf(), nullptr, context.GetAddressOf()))
	    || FAILED(this->d3d.As(&dxgi)) || FAILED(DCompositionCreateDevice3(dxgi.Get(), IID_PPV_ARGS(this->device.GetAddressOf())))
	    || FAILED(this->device->CreateTargetForHwnd(this->host, TRUE, this->target.GetAddressOf()))
	    || FAILED(this->device->CreateVisual(this->root.GetAddressOf())) || FAILED(this->target->SetRoot(this->root.Get()))
	    || FAILED(this->device->CreateSurface(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_IGNORE, this->black.GetAddressOf()))
	    || FAILED(this->black->BeginDraw(nullptr, IID_PPV_ARGS(texture.GetAddressOf()), &offset)))
		return false;
	const uint32_t color = 0xff000000;
	const D3D11_BOX box {static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0, static_cast<UINT>(offset.x + 1), static_cast<UINT>(offset.y + 1), 1};
	context->UpdateSubresource(texture.Get(), 0, &box, &color, sizeof(color), 0);
	return SUCCEEDED(this->black->EndDraw()) && SUCCEEDED(this->device->Commit());
}

bool SlideShades::Impl::add(const Shade& shade, IDCompositionVisual2* parent) {
	ComPtr<IDCompositionVisual2> visual;
	ComPtr<IDCompositionRectangleClip> clip;
	Drawn entry {.shade = shade};
	const auto radius = shade.radius;
	if (FAILED(this->device->CreateVisual(visual.GetAddressOf())) || FAILED(this->device->CreateRectangleClip(clip.GetAddressOf()))
	    || FAILED(this->device->CreateEffectGroup(entry.effect.GetAddressOf()))
	    || FAILED(entry.effect->SetOpacity(static_cast<float>(shade.level) / 255)) || FAILED(visual->SetEffect(entry.effect.Get()))
	    || FAILED(visual->SetOffsetX(static_cast<float>(shade.rect.x()))) || FAILED(visual->SetOffsetY(static_cast<float>(shade.rect.y())))
	    || FAILED(clip->SetLeft(0.0f)) || FAILED(clip->SetTop(0.0f)) || FAILED(clip->SetRight(static_cast<float>(shade.rect.width())))
	    || FAILED(clip->SetBottom(static_cast<float>(shade.rect.height()))) || FAILED(clip->SetTopLeftRadiusX(radius))
	    || FAILED(clip->SetTopLeftRadiusY(radius)) || FAILED(clip->SetTopRightRadiusX(radius)) || FAILED(clip->SetTopRightRadiusY(radius))
	    || FAILED(clip->SetBottomLeftRadiusX(radius)) || FAILED(clip->SetBottomLeftRadiusY(radius))
	    || FAILED(clip->SetBottomRightRadiusX(radius)) || FAILED(clip->SetBottomRightRadiusY(radius)) || FAILED(visual->SetClip(clip.Get()))
	    || FAILED(parent->AddVisual(visual.Get(), FALSE, nullptr)))
		return false;
	for (const auto& part: shade.region) {
		ComPtr<IDCompositionVisual2> piece;
		D2D_MATRIX_3X2_F stretch {};
		stretch._11 = static_cast<float>(part.width());
		stretch._22 = static_cast<float>(part.height());
		if (FAILED(this->device->CreateVisual(piece.GetAddressOf())) || FAILED(piece->SetContent(this->black.Get()))
		    || FAILED(piece->SetTransform(stretch)) || FAILED(piece->SetOffsetX(static_cast<float>(part.x() - shade.rect.x())))
		    || FAILED(piece->SetOffsetY(static_cast<float>(part.y() - shade.rect.y())))
		    || FAILED(visual->AddVisual(piece.Get(), FALSE, nullptr)))
			return false;
	}
	this->drawn.push_back(std::move(entry));
	return true;
}

bool SlideShades::Impl::rebuild(const std::vector<Shade>& shades) {
	this->root->RemoveAllVisuals();
	this->drawn.clear();
	this->desktops.clear();
	for (const auto& shade: shades) {
		auto [found, added] = this->desktops.try_emplace(shade.desktop);
		if (added && FAILED(this->device->CreateVisual(found->second.visual.GetAddressOf()))) return false;
		if (!this->add(shade, found->second.visual.Get())) return false;
	}
	return true;
}

SlideShades::SlideShades() = default;
SlideShades::~SlideShades() = default;

HWND SlideShades::window() const { return this->impl == nullptr ? nullptr : this->impl->host; }

bool SlideShades::create(const QRect& monitor) {
	if (this->impl != nullptr && this->impl->monitor == monitor) return true;
	this->impl = std::make_unique<Impl>();
	if (this->impl->build(monitor)) return true;
	qCWarning(logSlideShades) << "Could not build the slide's dim; it goes on as thumbnails";
	this->impl.reset();
	return false;
}

void SlideShades::placeOver(HWND cover) const {
	if (this->impl == nullptr || cover == nullptr) return;
	auto* above = GetWindow(cover, GW_HWNDPREV);
	if (above == this->impl->host) return;
	SetWindowPos(this->impl->host, above != nullptr ? above : HWND_TOPMOST, 0, 0, 0, 0,
	             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

void SlideShades::sync(const std::vector<Shade>& shades, const std::map<qsizetype, int>& offsets) {
	if (this->impl == nullptr) return;
	auto& impl = *this->impl;
	auto changed = false;
	if (!std::ranges::equal(shades, impl.drawn, [](const Shade& a, const Impl::Drawn& b) { return sameShape(a, b.shade); })) {
		if (!impl.rebuild(shades)) qCWarning(logSlideShades) << "Could not draw the slide's dim";
		changed = true;
	}
	for (size_t i = 0; i < impl.drawn.size() && i < shades.size(); i++) {
		auto& entry = impl.drawn[i];
		if (entry.shade.level == shades[i].level) continue;
		entry.shade.level = shades[i].level;
		entry.effect->SetOpacity(static_cast<float>(entry.shade.level) / 255);
		changed = true;
	}
	for (auto& [desktop, block]: impl.desktops) {
		const auto found = offsets.find(desktop);
		const auto shown = found != offsets.end() && std::abs(found->second) < impl.monitor.width();
		if (shown && found->second != block.offset) {
			block.offset = found->second;
			block.visual->SetOffsetX(static_cast<float>(block.offset));
			changed = true;
		}
		if (shown == block.shown) continue;
		if (shown) impl.root->AddVisual(block.visual.Get(), FALSE, nullptr);
		else impl.root->RemoveVisual(block.visual.Get());
		block.shown = shown;
		changed = true;
	}
	if (changed) impl.device->Commit();
}

void SlideShades::settle() const {
	if (this->impl != nullptr && !this->impl->drawn.empty()) this->impl->device->WaitForCommitCompletion();
}

void SlideShades::clear() {
	if (this->impl == nullptr || (this->impl->drawn.empty() && this->impl->desktops.empty())) return;
	this->impl->root->RemoveAllVisuals();
	this->impl->drawn.clear();
	this->impl->desktops.clear();
	this->impl->device->Commit();
}

} // namespace qs::windows
