#include "live_capture.hpp"

#include <algorithm>
#include <mutex>

#include <d3d10.h>
#include <d3d11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>

using Microsoft::WRL::ComPtr;
using winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame;
using winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool;
using winrt::Windows::Graphics::Capture::GraphicsCaptureItem;
using winrt::Windows::Graphics::Capture::GraphicsCaptureSession;
using winrt::Windows::Graphics::DirectX::DirectXPixelFormat;
using winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;

struct LiveCapture::State {
	std::mutex lock;
	Direct3D11CaptureFrame frame {nullptr};
	std::function<void()> arrived;
	winrt::Windows::Graphics::SizeInt32 poolSize {};
	IDirect3DDevice device {nullptr};
	Direct3D11CaptureFramePool pool {nullptr};
	GraphicsCaptureSession session {nullptr};
	winrt::event_token token {};
	bool open = true;
	ComPtr<ID3D11Texture2D> probe;
};

namespace {

constexpr auto Format = DirectXPixelFormat::B8G8R8A8UIntNormalized;

void protectDevice(IDXGIDevice* device) {
	ComPtr<ID3D10Multithread> multithread;
	if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(multithread.GetAddressOf()))))
		multithread->SetMultithreadProtected(TRUE);
}

} // namespace

std::unique_ptr<LiveCapture> LiveCapture::start(HWND window, IDXGIDevice* device, SIZE room, std::function<void()> arrived) {
	if (window == nullptr || device == nullptr || !IsWindow(window)) return nullptr;
	try {
		if (!GraphicsCaptureSession::IsSupported()) return nullptr;
		protectDevice(device);
		auto state = std::make_shared<State>();
		state->arrived = std::move(arrived);

		winrt::com_ptr<::IInspectable> inspectable;
		winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(device, inspectable.put()));
		state->device = inspectable.as<IDirect3DDevice>();

		auto interop = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
		GraphicsCaptureItem item {nullptr};
		winrt::check_hresult(interop->CreateForWindow(window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
		const auto itemSize = item.Size();
		if (itemSize.Width <= 0 || itemSize.Height <= 0) return nullptr;
		state->poolSize = {std::max<int32_t>(itemSize.Width, room.cx), std::max<int32_t>(itemSize.Height, room.cy)};

		state->pool = Direct3D11CaptureFramePool::CreateFreeThreaded(state->device, Format, 2, state->poolSize);
		state->session = state->pool.CreateCaptureSession(item);
		state->session.IsBorderRequired(false);
		state->session.IsCursorCaptureEnabled(false);

		std::weak_ptr<State> weak = state;
		state->token = state->pool.FrameArrived([weak](const Direct3D11CaptureFramePool& pool, auto const&) {
			auto state = weak.lock();
			if (state == nullptr) return;
			auto frame = pool.TryGetNextFrame();
			if (frame == nullptr) return;
			const auto content = frame.ContentSize();
			std::function<void()> notify;
			{
				auto guard = std::lock_guard(state->lock);
				if (!state->open) return;
				if (content.Width > state->poolSize.Width || content.Height > state->poolSize.Height) {
					state->poolSize = content;
					pool.Recreate(state->device, Format, 2, content);
					return;
				}
				state->frame = frame;
				notify = state->arrived;
			}
			if (notify) notify();
		});
		state->session.StartCapture();

		auto capture = std::unique_ptr<LiveCapture>(new LiveCapture());
		capture->state = std::move(state);
		return capture;
	} catch (...) {
		return nullptr;
	}
}

LiveCapture::~LiveCapture() {
	if (this->state == nullptr) return;
	{
		auto guard = std::lock_guard(this->state->lock);
		this->state->open = false;
		this->state->frame = nullptr;
		this->state->arrived = nullptr;
	}
	try {
		if (this->state->pool != nullptr) this->state->pool.FrameArrived(this->state->token);
		if (this->state->session != nullptr) this->state->session.Close();
		if (this->state->pool != nullptr) this->state->pool.Close();
	} catch (...) {
	}
}

bool LiveCapture::take(IDCompositionDevice* composition, ID3D11DeviceContext* context,
                       ComPtr<IDCompositionSurface>& surface, SIZE& size, const Accept& accept) {
	Direct3D11CaptureFrame frame {nullptr};
	{
		auto guard = std::lock_guard(this->state->lock);
		frame = std::exchange(this->state->frame, nullptr);
	}
	if (frame == nullptr) return false;
	try {
		const auto content = frame.ContentSize();
		if (content.Width <= 0 || content.Height <= 0) return false;
		auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
		ComPtr<ID3D11Texture2D> source;
		winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(source.GetAddressOf())));
		D3D11_TEXTURE2D_DESC description {};
		source->GetDesc(&description);
		if (static_cast<UINT>(content.Width) > description.Width || static_cast<UINT>(content.Height) > description.Height)
			return false;

		int edges[5] {-1, -1, -1, -1, -1};
		if (this->state->probe == nullptr) {
			D3D11_TEXTURE2D_DESC probe {};
			probe.Width = 5;
			probe.Height = 1;
			probe.MipLevels = 1;
			probe.ArraySize = 1;
			probe.Format = description.Format;
			probe.SampleDesc.Count = 1;
			probe.Usage = D3D11_USAGE_STAGING;
			probe.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			ComPtr<ID3D11Device> d3d;
			source->GetDevice(d3d.GetAddressOf());
			if (d3d != nullptr) d3d->CreateTexture2D(&probe, nullptr, this->state->probe.GetAddressOf());
		}
		if (this->state->probe != nullptr) {
			const int w = content.Width;
			const int h = content.Height;
			const POINT points[5] = {
			    {w - 24, h / 2}, {w / 2, h - 24}, {w - 24, h - 24}, {w - 24, 24}, {24, h - 24},
			};
			for (auto i = 0; i < 5; ++i) {
				const auto x = static_cast<UINT>(std::clamp<LONG>(points[i].x, 0, w - 1));
				const auto y = static_cast<UINT>(std::clamp<LONG>(points[i].y, 0, h - 1));
				const D3D11_BOX pixel {x, y, 0, x + 1, y + 1, 1};
				context->CopySubresourceRegion(this->state->probe.Get(), 0, i, 0, 0, source.Get(), 0, &pixel);
			}
			D3D11_MAPPED_SUBRESOURCE map {};
			if (SUCCEEDED(context->Map(this->state->probe.Get(), 0, D3D11_MAP_READ, 0, &map))) {
				const auto* row = static_cast<const uint32_t*>(map.pData);
				for (auto i = 0; i < 5; ++i) edges[i] = static_cast<int>(row[i] >> 24);
				context->Unmap(this->state->probe.Get(), 0);
			}
		}
		if (accept && !accept(SIZE {content.Width, content.Height}, edges)) return false;

		if (surface == nullptr || size.cx != content.Width || size.cy != content.Height) {
			ComPtr<IDCompositionSurface> fresh;
			if (FAILED(composition->CreateSurface(content.Width, content.Height, DXGI_FORMAT_B8G8R8A8_UNORM,
			                                      DXGI_ALPHA_MODE_PREMULTIPLIED, fresh.GetAddressOf())))
				return false;
			surface = std::move(fresh);
		}
		ComPtr<ID3D11Texture2D> target;
		POINT offset {};
		if (FAILED(surface->BeginDraw(nullptr, IID_PPV_ARGS(target.GetAddressOf()), &offset))) return false;
		const D3D11_BOX box {0, 0, 0, static_cast<UINT>(content.Width), static_cast<UINT>(content.Height), 1};
		context->CopySubresourceRegion(target.Get(), 0, offset.x, offset.y, 0, source.Get(), 0, &box);
		if (FAILED(surface->EndDraw())) return false;
		size = {content.Width, content.Height};
		return true;
	} catch (...) {
		return false;
	}
}
