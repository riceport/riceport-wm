#include "live_capture.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <vector>

#include <qthreadpool.h>

#include <d3d10.h>
#include <d3d11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <deque>
#include <vector>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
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
	// The newest picture. It stays for every reader of the capture: a window that does not draw again sends no other.
	Direct3D11CaptureFrame frame {nullptr};
	// Counts the pictures that came, so each reader tells a new one from one it had.
	std::uint64_t serial = 0;
	// Counts the pictures that changed something. Windows hands the same picture over again while other windows
	// draw; where it tells what changed in each, those do not count.
	std::uint64_t changes = 0;
	bool reportsChanges = false;
	// What the newest picture said changed: -1 unknown, else how many regions and their area.
	int dirtyCount = -1;
	long long dirtyArea = 0;
	// What the last pictures that changed something changed, by their count in `changes`; empty: all of it.
	static constexpr size_t HISTORY = 16;
	std::deque<std::pair<std::uint64_t, std::vector<RECT>>> history;
	std::function<void()> arrived;
	winrt::Windows::Graphics::SizeInt32 poolSize {};
	IDirect3DDevice device {nullptr};
	Direct3D11CaptureFramePool pool {nullptr};
	GraphicsCaptureSession session {nullptr};
	winrt::event_token token {};
	bool open = true;
	std::atomic<bool> failed = false;
	ComPtr<ID3D11Texture2D> probe;
	ComPtr<ID3D11Texture2D> grid;
	ComPtr<ID3D11Texture2D> seam;
	ComPtr<ID3D11Texture2D> side[2];
	SIZE sideSize[2] {};
};

// The capture ends with the last of its readers.
struct LiveCapture::Closer {
	std::shared_ptr<State> state;
	~Closer();
};

namespace {

constexpr auto Format = DirectXPixelFormat::B8G8R8A8UIntNormalized;

void protectDevice(IDXGIDevice* device) {
	ComPtr<ID3D10Multithread> multithread;
	if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(multithread.GetAddressOf()))))
		multithread->SetMultithreadProtected(TRUE);
}

constexpr int GridSide = 8;

// Reads a grid of points over the picture. Anything it cannot read counts as drawn.
LiveCapture::Look lookAt(ID3D11DeviceContext* context, ID3D11Texture2D* source, ComPtr<ID3D11Texture2D>& grid,
                         DXGI_FORMAT format, int width, int height) {
	constexpr auto Points = GridSide * GridSide;
	if (grid == nullptr) {
		D3D11_TEXTURE2D_DESC description {};
		description.Width = Points;
		description.Height = 1;
		description.MipLevels = 1;
		description.ArraySize = 1;
		description.Format = format;
		description.SampleDesc.Count = 1;
		description.Usage = D3D11_USAGE_STAGING;
		description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ComPtr<ID3D11Device> device;
		source->GetDevice(device.GetAddressOf());
		if (device == nullptr || FAILED(device->CreateTexture2D(&description, nullptr, grid.GetAddressOf())))
			return LiveCapture::Look::Drawn;
	}
	for (auto i = 0; i < Points; ++i) {
		const auto x = static_cast<UINT>(width * (2 * (i % GridSide) + 1) / (2 * GridSide));
		const auto y = static_cast<UINT>(height * (2 * (i / GridSide) + 1) / (2 * GridSide));
		const D3D11_BOX pixel {x, y, 0, x + 1, y + 1, 1};
		context->CopySubresourceRegion(grid.Get(), 0, i, 0, 0, source, 0, &pixel);
	}
	D3D11_MAPPED_SUBRESOURCE map {};
	if (FAILED(context->Map(grid.Get(), 0, D3D11_MAP_READ, 0, &map))) return LiveCapture::Look::Drawn;
	const auto* pixels = static_cast<const uint32_t*>(map.pData);
	auto empty = true;
	auto uniform = true;
	for (auto i = 0; i < Points; ++i) {
		empty &= pixels[i] == 0;
		for (auto shift = 0; shift < 32; shift += 8) {
			const auto here = static_cast<int>(pixels[i] >> shift & 0xff);
			const auto first = static_cast<int>(pixels[0] >> shift & 0xff);
			uniform &= std::abs(here - first) <= 2;
		}
	}
	// One translucent colour is what a terminal without text looks like: that is its real content.
	const auto opaque = pixels[0] >> 24 == 255;
	context->Unmap(grid.Get(), 0);
	if (empty) return LiveCapture::Look::Empty;
	return uniform && opaque ? LiveCapture::Look::Blank : LiveCapture::Look::Drawn;
}

bool alike(uint32_t one, uint32_t other) {
	for (auto shift = 0; shift < 32; shift += 8)
		if (std::abs(static_cast<int>(one >> shift & 0xff) - static_cast<int>(other >> shift & 0xff)) > 2) return false;
	return true;
}

// Whether a picture bigger than `before` is the old content with the gained space filled with one opaque colour.
// An empty page is plain too, but it runs across the old edge: here the colour changes right at it.
bool isPadded(ID3D11DeviceContext* context, ID3D11Texture2D* source, ComPtr<ID3D11Texture2D>& seam, DXGI_FORMAT format,
              SIZE before, int width, int height) {
	constexpr auto Margin = 16;
	constexpr auto Across = 4;
	constexpr auto Along = 12;
	constexpr auto Points = Along * (Across + 1);
	if (before.cx < 2 * Margin || before.cy < 2 * Margin) return false;
	if (seam == nullptr) {
		D3D11_TEXTURE2D_DESC description {};
		description.Width = Points;
		description.Height = 1;
		description.MipLevels = 1;
		description.ArraySize = 1;
		description.Format = format;
		description.SampleDesc.Count = 1;
		description.Usage = D3D11_USAGE_STAGING;
		description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ComPtr<ID3D11Device> device;
		source->GetDevice(device.GetAddressOf());
		if (device == nullptr || FAILED(device->CreateTexture2D(&description, nullptr, seam.GetAddressOf()))) return false;
	}
	const auto paddedPast = [&](int edge, int extent, int oldSide, bool sideways) {
		if (extent - edge < 2 * Margin) return false;
		const auto copy = [&](int slot, int past, int along) {
			const auto x = static_cast<UINT>(sideways ? past : along);
			const auto y = static_cast<UINT>(sideways ? along : past);
			const D3D11_BOX pixel {x, y, 0, x + 1, y + 1, 1};
			context->CopySubresourceRegion(seam.Get(), 0, slot, 0, 0, source, 0, &pixel);
		};
		for (auto i = 0; i < Along; ++i) {
			const auto along = Margin + (oldSide - 2 * Margin) * i / (Along - 1);
			copy(i * (Across + 1), edge - 6, along);
			for (auto j = 0; j < Across; ++j)
				copy(i * (Across + 1) + 1 + j, edge + 6 + (extent - Margin - edge - 6) * j / (Across - 1), along);
		}
		D3D11_MAPPED_SUBRESOURCE map {};
		if (FAILED(context->Map(seam.Get(), 0, D3D11_MAP_READ, 0, &map))) return false;
		const auto* pixels = static_cast<const uint32_t*>(map.pData);
		const auto fill = pixels[1];
		auto plain = fill >> 24 == 255;
		auto changes = 0;
		for (auto i = 0; i < Along; ++i) {
			if (!alike(pixels[i * (Across + 1)], fill)) ++changes;
			for (auto j = 0; j < Across; ++j) plain &= alike(pixels[i * (Across + 1) + 1 + j], fill);
		}
		context->Unmap(seam.Get(), 0);
		return plain && changes >= Along * 3 / 4;
	};
	// The old content fills its old size, or what is left of it on the side that shrank.
	return paddedPast(before.cx, width, std::min<int>(before.cy, height), true)
	    || paddedPast(before.cy, height, std::min<int>(before.cx, width), false);
}

} // namespace

// Throws when the window cannot be captured.
void LiveCapture::setUp(const std::shared_ptr<State>& state, HWND window, IDXGIDevice* device, SIZE room) {
	if (!GraphicsCaptureSession::IsSupported()) winrt::throw_hresult(E_NOTIMPL);
	protectDevice(device);

	winrt::com_ptr<::IInspectable> inspectable;
	winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(device, inspectable.put()));
	state->device = inspectable.as<IDirect3DDevice>();

	auto interop = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
	GraphicsCaptureItem item {nullptr};
	winrt::check_hresult(interop->CreateForWindow(window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
	const auto itemSize = item.Size();
	if (itemSize.Width <= 0 || itemSize.Height <= 0) winrt::throw_hresult(E_INVALIDARG);
	state->poolSize = {std::max<int32_t>(itemSize.Width, room.cx), std::max<int32_t>(itemSize.Height, room.cy)};

	auto pool = Direct3D11CaptureFramePool::CreateFreeThreaded(state->device, Format, 2, state->poolSize);
	auto session = pool.CreateCaptureSession(item);
	session.IsBorderRequired(false);
	session.IsCursorCaptureEnabled(false);
	try {
		// Windows 11 24H2 and later: each picture tells what changed in it.
		session.DirtyRegionMode(winrt::Windows::Graphics::Capture::GraphicsCaptureDirtyRegionMode::ReportOnly);
		state->reportsChanges = true;
	} catch (...) {
	}

	std::weak_ptr<State> weak = state;
	const auto token = pool.FrameArrived([weak](const Direct3D11CaptureFramePool& pool, auto const&) {
		auto state = weak.lock();
		if (state == nullptr) return;
		auto frame = pool.TryGetNextFrame();
		if (frame == nullptr) return;
		const auto content = frame.ContentSize();
		auto changed = true;
		auto dirtyCount = -1;
		auto dirtyArea = 0LL;
		std::vector<RECT> dirty;
		if (state->reportsChanges) {
			try {
				const auto regions = frame.DirtyRegions();
				dirtyCount = static_cast<int>(regions.Size());
				for (const auto& region: regions) {
					dirtyArea += static_cast<long long>(region.Width) * region.Height;
					dirty.push_back({region.X, region.Y, region.X + region.Width, region.Y + region.Height});
				}
				changed = dirtyCount != 0;
			} catch (...) {
				dirtyCount = -1;
				dirty.clear();
			}
		}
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
			if (changed || state->serial == 0) {
				++state->changes;
				// Unknown (no report, or the first picture): all of it.
				if (dirtyCount <= 0) dirty.clear();
				state->history.emplace_back(state->changes, std::move(dirty));
				if (state->history.size() > State::HISTORY) state->history.pop_front();
			}
			state->dirtyCount = dirtyCount;
			state->dirtyArea = dirtyArea;
			++state->serial;
			notify = state->arrived;
		}
		if (notify) notify();
	});
	auto wanted = false;
	{
		auto guard = std::lock_guard(state->lock);
		wanted = state->open;
		if (wanted) {
			state->token = token;
			state->pool = pool;
			state->session = session;
		}
	}
	if (!wanted) {
		pool.FrameArrived(token);
		session.Close();
		pool.Close();
		return;
	}
	session.StartCapture();
}

std::unique_ptr<LiveCapture> LiveCapture::start(HWND window, IDXGIDevice* device, SIZE room, std::function<void()> arrived) {
	if (window == nullptr || device == nullptr || !IsWindow(window)) return nullptr;
	auto capture = std::unique_ptr<LiveCapture>(new LiveCapture());
	capture->state = std::make_shared<State>();
	capture->state->arrived = std::move(arrived);
	capture->closer = std::make_shared<Closer>(capture->state);
	try {
		LiveCapture::setUp(capture->state, window, device, room);
	} catch (...) {
		return nullptr;
	}
	return capture;
}

std::unique_ptr<LiveCapture> LiveCapture::startSoon(HWND window, IDXGIDevice* device, SIZE room, std::function<void()> arrived) {
	if (window == nullptr || device == nullptr || !IsWindow(window)) return nullptr;
	static auto* workers = [] {
		auto* pool = new QThreadPool(); // NOLINT
		pool->setMaxThreadCount(4);
		return pool;
	}();
	auto capture = std::unique_ptr<LiveCapture>(new LiveCapture());
	capture->state = std::make_shared<State>();
	capture->state->arrived = std::move(arrived);
	capture->closer = std::make_shared<Closer>(capture->state);
	workers->start([state = capture->state, window, device = ComPtr<IDXGIDevice>(device), room] {
		static thread_local const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		(void) apartment;
		try {
			LiveCapture::setUp(state, window, device.Get(), room);
		} catch (...) {
			state->failed.store(true);
		}
	});
	return capture;
}

bool LiveCapture::failed() const { return this->state->failed.load(); }

LiveCapture::~LiveCapture() = default;

std::unique_ptr<LiveCapture> LiveCapture::share() const {
	auto reader = std::unique_ptr<LiveCapture>(new LiveCapture());
	reader->state = this->state;
	reader->closer = this->closer;
	return reader;
}

bool LiveCapture::shared() const { return this->closer.use_count() > 1; }

QString LiveCapture::changeReport() const {
	auto guard = std::lock_guard(this->state->lock);
	return QStringLiteral("reports %1 last %2 regions %3 px").arg(this->state->reportsChanges).arg(this->state->dirtyCount).arg(this->state->dirtyArea);
}

bool LiveCapture::changedSinceAsked() {
	auto guard = std::lock_guard(this->state->lock);
	return std::exchange(this->changesSeen, this->state->changes) != this->state->changes;
}

bool LiveCapture::takeChanges(std::vector<RECT>& changed) {
	changed.clear();
	auto guard = std::lock_guard(this->state->lock);
	const auto seen = std::exchange(this->changesSeen, this->state->changes);
	if (seen == this->state->changes) return false;
	const auto& history = this->state->history;
	// Some of them are no longer kept: all of it.
	if (history.empty() || history.front().first > seen + 1) return true;
	for (const auto& [count, rects]: history) {
		if (count <= seen) continue;
		if (rects.empty()) {
			changed.clear();
			return true;
		}
		changed.insert(changed.end(), rects.begin(), rects.end());
	}
	return true;
}

LiveCapture::Closer::~Closer() {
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

void LiveCapture::offerAgain() {
	auto guard = std::lock_guard(this->state->lock);
	this->state->arrived = nullptr;
	this->taken = 0;
}

namespace {

// The newest picture, unless this reader took it already.
Direct3D11CaptureFrame next(LiveCapture::State& state, std::uint64_t& taken) {
	auto guard = std::lock_guard(state.lock);
	if (state.frame == nullptr || state.serial == taken) return nullptr;
	taken = state.serial;
	return state.frame;
}

} // namespace

std::optional<LiveCapture::Look> LiveCapture::look(ID3D11DeviceContext* context) {
	Direct3D11CaptureFrame frame {nullptr};
	{
		frame = next(*this->state, this->taken);
	}
	if (frame == nullptr) return std::nullopt;
	try {
		const auto content = frame.ContentSize();
		if (content.Width <= 0 || content.Height <= 0) return std::nullopt;
		auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
		ComPtr<ID3D11Texture2D> source;
		winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(source.GetAddressOf())));
		D3D11_TEXTURE2D_DESC description {};
		source->GetDesc(&description);
		if (static_cast<UINT>(content.Width) > description.Width || static_cast<UINT>(content.Height) > description.Height)
			return std::nullopt;
		return lookAt(context, source.Get(), this->state->grid, description.Format, content.Width, content.Height);
	} catch (...) {
		return std::nullopt;
	}
}

namespace {

// Makes one of the two borders: the last `Deep` columns of the picture, or its last rows with `down`.
bool paintBorder(IDCompositionDevice* composition, ID3D11DeviceContext* context, ID3D11Texture2D* source, ComPtr<ID3D11Texture2D>& side,
                 SIZE& sideSize, DXGI_FORMAT format, int width, int height, bool down, ComPtr<IDCompositionSurface>& border, bool fresh) {
	using Borders = LiveCapture::Borders;
	constexpr auto Wide = static_cast<int>(Borders::Outer - Borders::Inner) + 1;
	const auto along = down ? width : height;
	const SIZE wanted {down ? along : Borders::Deep, down ? Borders::Deep : along};
	if (side == nullptr || sideSize.cx != wanted.cx || sideSize.cy != wanted.cy) {
		D3D11_TEXTURE2D_DESC description {};
		description.Width = static_cast<UINT>(wanted.cx);
		description.Height = static_cast<UINT>(wanted.cy);
		description.MipLevels = 1;
		description.ArraySize = 1;
		description.Format = format;
		description.SampleDesc.Count = 1;
		description.Usage = D3D11_USAGE_STAGING;
		description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ComPtr<ID3D11Device> device;
		source->GetDevice(device.GetAddressOf());
		if (device == nullptr || FAILED(device->CreateTexture2D(&description, nullptr, side.ReleaseAndGetAddressOf()))) return false;
		sideSize = wanted;
	}
	const D3D11_BOX last {static_cast<UINT>(down ? 0 : width - Borders::Deep), static_cast<UINT>(down ? height - Borders::Deep : 0), 0,
	                      static_cast<UINT>(width), static_cast<UINT>(height), 1};
	context->CopySubresourceRegion(side.Get(), 0, 0, 0, 0, source, 0, &last);
	D3D11_MAPPED_SUBRESOURCE map {};
	if (FAILED(context->Map(side.Get(), 0, D3D11_MAP_READ, 0, &map))) return false;
	const auto columns = down ? along : Wide;
	const auto rows = down ? Wide : along;
	std::vector<uint32_t> pixels(static_cast<size_t>(columns) * static_cast<size_t>(rows));
	const auto* bytes = static_cast<const uint8_t*>(map.pData);
	const auto read = [&](int i, int deep) {
		const auto* row = reinterpret_cast<const uint32_t*>(bytes + static_cast<size_t>(down ? deep : i) * map.RowPitch);
		return row[down ? i : deep];
	};
	constexpr auto Start = static_cast<int>(Borders::Deep - Borders::Outer);
	for (auto i = 0; i < along; ++i) {
		const auto corner = i < Borders::Corner || i >= along - Borders::Corner;
		const auto outer = read(i, corner ? 0 : Start);
		const auto plain = corner || alike(outer, read(i, static_cast<int>(Borders::Deep - Borders::Beside)));
		for (auto j = 0; j < Wide; ++j) {
			const auto pixel = plain ? outer : read(i, Start + std::min(j, Wide - 2));
			pixels[static_cast<size_t>(down ? j : i) * static_cast<size_t>(columns) + static_cast<size_t>(down ? i : j)] = pixel;
		}
	}
	context->Unmap(side.Get(), 0);
	if (border == nullptr || fresh) {
		if (FAILED(composition->CreateSurface(static_cast<UINT>(columns), static_cast<UINT>(rows), DXGI_FORMAT_B8G8R8A8_UNORM,
		                                      DXGI_ALPHA_MODE_PREMULTIPLIED, border.ReleaseAndGetAddressOf())))
			return false;
	}
	ComPtr<ID3D11Texture2D> target;
	POINT offset {};
	if (FAILED(border->BeginDraw(nullptr, IID_PPV_ARGS(target.GetAddressOf()), &offset))) return false;
	const D3D11_BOX box {static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0, static_cast<UINT>(offset.x + columns),
	                     static_cast<UINT>(offset.y + rows), 1};
	context->UpdateSubresource(target.Get(), 0, &box, pixels.data(), static_cast<UINT>(columns) * 4, 0);
	return SUCCEEDED(border->EndDraw());
}

} // namespace

bool LiveCapture::take(IDCompositionDevice* composition, ID3D11DeviceContext* context,
                       ComPtr<IDCompositionSurface>& surface, SIZE& size, const Accept& accept, Look* look,
                       Borders* borders) {
	Direct3D11CaptureFrame frame {nullptr};
	{
		frame = next(*this->state, this->taken);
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
		const auto padded = surface != nullptr
		                 && isPadded(context, source.Get(), this->state->seam, description.Format, size, content.Width, content.Height);
		if (accept && !accept(SIZE {content.Width, content.Height}, edges, padded)) return false;
		if (look != nullptr)
			*look = lookAt(context, source.Get(), this->state->grid, description.Format, content.Width, content.Height);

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
		if (borders != nullptr) {
			const auto fresh = borders->size.cx != size.cx || borders->size.cy != size.cy;
			const auto paint = [&](bool down, ComPtr<IDCompositionSurface>& border) {
				if (content.Width <= 2 * Borders::Deep || content.Height <= 2 * Borders::Deep
				    || !paintBorder(composition, context, source.Get(), this->state->side[down ? 1 : 0], this->state->sideSize[down ? 1 : 0],
				                    description.Format, content.Width, content.Height, down, border, fresh))
					border.Reset();
			};
			// Also for the first one of each size: the box may grow before the next picture comes.
			if (fresh || borders->box.cx > size.cx || borders->box.cy > size.cy) {
				paint(false, borders->right);
				paint(true, borders->bottom);
				borders->size = size;
			}
		}
		return true;
	} catch (...) {
		return false;
	}
}

bool LiveCapture::keep(ID3D11DeviceContext* context, ComPtr<ID3D11Texture2D>& kept, SIZE& size, bool last) {
	Direct3D11CaptureFrame frame {nullptr};
	{
		frame = next(*this->state, this->taken);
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
		const auto look = lookAt(context, source.Get(), this->state->grid, description.Format, content.Width, content.Height);
		if (look == Look::Empty || (last && look == Look::Blank && kept != nullptr)) return false;
		if (kept == nullptr || size.cx != content.Width || size.cy != content.Height) {
			D3D11_TEXTURE2D_DESC own {};
			own.Width = static_cast<UINT>(content.Width);
			own.Height = static_cast<UINT>(content.Height);
			own.MipLevels = 1;
			own.ArraySize = 1;
			own.Format = description.Format;
			own.SampleDesc.Count = 1;
			own.Usage = D3D11_USAGE_DEFAULT;
			own.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			ComPtr<ID3D11Device> d3d;
			source->GetDevice(d3d.GetAddressOf());
			ComPtr<ID3D11Texture2D> fresh;
			if (d3d == nullptr || FAILED(d3d->CreateTexture2D(&own, nullptr, fresh.GetAddressOf()))) return false;
			kept = std::move(fresh);
		}
		const D3D11_BOX box {0, 0, 0, static_cast<UINT>(content.Width), static_cast<UINT>(content.Height), 1};
		context->CopySubresourceRegion(kept.Get(), 0, 0, 0, 0, source.Get(), 0, &box);
		size = {content.Width, content.Height};
		return true;
	} catch (...) {
		return false;
	}
}

bool LiveCapture::lend(const std::function<bool(ID3D11Texture2D* picture, SIZE size)>& see, bool filled) {
	Direct3D11CaptureFrame frame {nullptr};
	{
		frame = next(*this->state, this->taken);
	}
	if (frame == nullptr) return false;
	try {
		const auto content = frame.ContentSize();
		auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
		ComPtr<ID3D11Texture2D> source;
		winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(source.GetAddressOf())));
		D3D11_TEXTURE2D_DESC description {};
		source->GetDesc(&description);
		if (content.Width <= 0 || content.Height <= 0) return false;
		if (static_cast<UINT>(content.Width) > description.Width || static_cast<UINT>(content.Height) > description.Height) return false;
		if (filled && (static_cast<UINT>(content.Width) != description.Width || static_cast<UINT>(content.Height) != description.Height))
			return false;
		return see(source.Get(), SIZE {content.Width, content.Height});
	} catch (...) {
		return false;
	}
}

ComPtr<IDCompositionSurface> LiveCapture::paint(IDCompositionDevice* composition, ID3D11DeviceContext* context,
                                                ID3D11Texture2D* kept, SIZE size) {
	ComPtr<IDCompositionSurface> surface;
	ComPtr<ID3D11Texture2D> target;
	POINT offset {};
	if (kept == nullptr
	    || FAILED(composition->CreateSurface(size.cx, size.cy, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED,
	                                         surface.GetAddressOf()))
	    || FAILED(surface->BeginDraw(nullptr, IID_PPV_ARGS(target.GetAddressOf()), &offset)))
		return nullptr;
	context->CopySubresourceRegion(target.Get(), 0, offset.x, offset.y, 0, kept, 0, nullptr);
	if (FAILED(surface->EndDraw())) return nullptr;
	return surface;
}
