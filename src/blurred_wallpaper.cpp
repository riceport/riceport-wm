#include "blurred_wallpaper.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>

#include <d2d1effects.h>
#include <dxgi.h>

#include <qloggingcategory.h>
#include <qobject.h>

#include "blur_sources.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logWallpaper, "riceport.wm.blur.wallpaper", QtWarningMsg);

// The wallpaper is blurred once it has stayed the same this long. Until then, from its first change on, its blur follows
// it picture by picture, as Hyprland's does: a video, a picker's preview and a change of wallpaper alike.
constexpr int CALM_MS = 250;
// Windows also hands over the same picture again, up to once per frame while anything of the shell moves. It is
// compared at most this often, and repainted this long after: the grid may have missed something small.
constexpr int LOOK_MS = 50;
constexpr int SAME_MS = 1000;
constexpr int SAMPLE_SIDE = 12;

bool alike(const std::vector<quint32>& one, const std::vector<quint32>& other) {
	return !one.empty() && std::ranges::equal(one, other, [](quint32 a, quint32 b) {
		for (auto shift = 0; shift < 32; shift += 8)
			if (std::abs(static_cast<int>(a >> shift & 0xff) - static_cast<int>(b >> shift & 0xff)) > 2) return false;
		return true;
	});
}

template <typename T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

constexpr auto FORMAT = D2D1_PIXEL_FORMAT {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED};

ComPtr<ID2D1DeviceContext> drawOn(ID3D11Device* d3d) {
	ComPtr<IDXGIDevice> dxgi;
	ComPtr<ID2D1Device> d2d;
	ComPtr<ID2D1DeviceContext> draw;
	if (FAILED(d3d->QueryInterface(IID_PPV_ARGS(dxgi.GetAddressOf()))) || FAILED(D2D1CreateDevice(dxgi.Get(), nullptr, d2d.GetAddressOf()))
	    || FAILED(d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, draw.GetAddressOf())))
		return nullptr;
	return draw;
}

// `blurred` is made the first time, and takes each new picture after that.
bool blurInto(ID2D1DeviceContext* draw, ID3D11Texture2D* kept, ComPtr<ID2D1Effect>& blurred) {
	ComPtr<IDXGISurface> picture;
	ComPtr<ID2D1Bitmap1> source;
	if (FAILED(kept->QueryInterface(IID_PPV_ARGS(picture.GetAddressOf())))
	    || FAILED(draw->CreateBitmapFromDxgiSurface(picture.Get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, FORMAT),
	                                                source.GetAddressOf())))
		return false;
	if (blurred == nullptr) {
		if (FAILED(draw->CreateEffect(CLSID_D2D1GaussianBlur, blurred.GetAddressOf()))) return false;
		blurred->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, blur::DEVIATION);
		blurred->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
	}
	blurred->SetInput(0, source.Get());
	return true;
}

ComPtr<ID2D1Effect> blurOf(ID2D1DeviceContext* draw, ID3D11Texture2D* kept) {
	ComPtr<ID2D1Effect> blurred;
	return blurInto(draw, kept, blurred) ? blurred : nullptr;
}

bool drawInto(ID2D1DeviceContext* draw, const QRect& area, IDXGISurface* into, POINT offset, ID2D1Effect* blurred) {
	ComPtr<ID2D1Bitmap1> target;
	if (FAILED(draw->CreateBitmapFromDxgiSurface(
	        into, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, FORMAT), target.GetAddressOf())))
		return false;
	const auto x = static_cast<float>(offset.x);
	const auto y = static_cast<float>(offset.y);
	draw->SetTarget(target.Get());
	draw->BeginDraw();
	draw->PushAxisAlignedClip(D2D1::RectF(x, y, x + static_cast<float>(area.width()), y + static_cast<float>(area.height())),
	                          D2D1_ANTIALIAS_MODE_ALIASED);
	draw->DrawImage(blurred, D2D1::Point2F(x - static_cast<float>(area.x()), y - static_cast<float>(area.y())),
	                D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_SOURCE_COPY);
	draw->PopAxisAlignedClip();
	const auto painted = SUCCEEDED(draw->EndDraw());
	draw->SetTarget(nullptr);
	return painted;
}

bool paintSurface(ID2D1DeviceContext* draw, const QRect& area, IDCompositionSurface* surface, ID2D1Effect* blurred) {
	ComPtr<IDXGISurface> into;
	POINT offset {};
	if (FAILED(surface->BeginDraw(nullptr, IID_PPV_ARGS(into.GetAddressOf()), &offset))) return false;
	const auto painted = drawInto(draw, area, into.Get(), offset, blurred);
	return SUCCEEDED(surface->EndDraw()) && painted;
}

std::vector<BlurredWallpaper*>& all() {
	static auto* list = new std::vector<BlurredWallpaper*>();
	return *list;
}

quint64& paintedCount() {
	static quint64 count = 0;
	return count;
}

std::function<void()>& publishedCallback() {
	static auto* callback = new std::function<void()>();
	return *callback;
}

// Told on the next turn, once: several pictures may change at once, and an owner may be in the middle of something.
void publish() {
	static auto pending = false;
	if (!publishedCallback() || std::exchange(pending, true)) return;
	QTimer::singleShot(0, [] {
		pending = false;
		if (publishedCallback()) publishedCallback()();
	});
}

ComPtr<IDCompositionSurface> copyShared(HANDLE shared, IDCompositionDevice* composition, ID3D11DeviceContext* context, const QRect& monitor) {
	if (composition == nullptr || context == nullptr) return nullptr;
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11Texture2D> picture;
	context->GetDevice(device.GetAddressOf());
	if (FAILED(device->OpenSharedResource(shared, IID_PPV_ARGS(picture.GetAddressOf())))) return nullptr;
	return LiveCapture::paint(composition, context, picture.Get(), SIZE {monitor.width(), monitor.height()});
}

} // namespace

BlurredWallpaper::~BlurredWallpaper() {
	std::erase(all(), this);
	if (this->sharedHandle != nullptr) publish();
}

Microsoft::WRL::ComPtr<IDCompositionSurface> BlurredWallpaper::copyFor(IDCompositionDevice* composition, ID3D11DeviceContext* context,
                                                                       HWND window, const QRect& monitor) {
	const auto found = std::ranges::find_if(all(), [window, &monitor](const auto* one) {
		return one->fresh && one->sharedHandle != nullptr && one->window == window && one->monitor == monitor;
	});
	return found == all().end() ? nullptr : copyShared((*found)->sharedHandle, composition, context, monitor);
}

Microsoft::WRL::ComPtr<IDCompositionSurface> BlurredWallpaper::lastOfMoving(IDCompositionDevice* composition, ID3D11DeviceContext* context,
                                                                            HWND window, const QRect& monitor) {
	const auto found = std::ranges::find_if(all(), [window, &monitor](const auto* one) {
		return one->moving && !one->fresh && one->sharedHandle != nullptr && one->window == window && one->monitor == monitor;
	});
	if (found == all().end()) return nullptr;
	(*found)->shareNewest();
	return copyShared((*found)->sharedHandle, composition, context, monitor);
}

// The shared picture of a wallpaper that moves is painted when it starts to: one that goes on from it later begins
// with the newest picture instead, or it would show a wallpaper long gone until its own capture has one.
void BlurredWallpaper::shareNewest() {
	if (this->capture == nullptr) return;
	ComPtr<ID3D11DeviceContext> context;
	this->d3d->GetImmediateContext(context.GetAddressOf());
	// Nothing new since it was kept: what it keeps is the newest.
	this->capture->keep(context.Get(), this->kept, this->keptSize, false);
	if (this->kept == nullptr) return;
	if (const auto blurred = blurOf(this->draw.Get(), this->kept.Get())) this->paintShared(blurred.Get());
}

BlurredWallpaper::BlurredWallpaper(std::function<void()> changed): changed(std::move(changed)) {
	all().push_back(this);
	this->calm.setSingleShot(true);
	QObject::connect(&this->calm, &QTimer::timeout, &this->calm, [this] { this->render(); });
}

void BlurredWallpaper::start(IDCompositionDesktopDevice* composition, ID3D11Device* d3d, HWND window, const QRect& monitor) {
	this->composition = composition;
	this->d3d = d3d;
	this->window = window;
	this->monitor = monitor;
	this->area = monitor.translated(-blur::windowRect(window).topLeft());
	this->draw = drawOn(d3d);
	if (this->draw == nullptr) {
		qCWarning(logWallpaper) << "No Direct2D for the wallpaper's blur; it stays live";
		return;
	}
	this->capturePicture();
}

void BlurredWallpaper::capturePicture() {
	ComPtr<IDXGIDevice> dxgi;
	if (FAILED(this->d3d.As(&dxgi))) return;
	this->capture = LiveCapture::start(this->window, dxgi.Get(), SIZE {}, [timer = &this->calm, this] {
		QMetaObject::invokeMethod(timer, [this] { this->arrived(); }, Qt::QueuedConnection);
	});
	if (this->capture == nullptr) qCWarning(logWallpaper) << "The wallpaper cannot be captured; its blur stays live";
}

void BlurredWallpaper::setFresh(bool fresh) {
	if (std::exchange(this->fresh, fresh) != fresh && this->changed) this->changed();
}

void BlurredWallpaper::setMoving(bool moving) {
	if (std::exchange(this->moving, moving) != moving && !this->fresh && this->changed) this->changed();
}

void BlurredWallpaper::arrived() {
	if (this->capture == nullptr) return;
	++this->handed;
	ComPtr<ID3D11DeviceContext> context;
	this->d3d->GetImmediateContext(context.GetAddressOf());
	if (this->fresh) {
		if (!this->calm.isActive()) this->calm.start(SAME_MS);
		if (this->looked.isValid() && this->looked.elapsed() < LOOK_MS) return;
		this->looked.start();
		if (!this->capture->keep(context.Get(), this->kept, this->keptSize, false) || alike(this->sample(), this->painted)) return;
	} else if (this->followed) {
		// The same picture handed again does not hold the rest off, where Windows tells (11 24H2 and later).
		if (this->capture->changedSinceAsked()) this->calm.start(CALM_MS);
		return;
	} else if (!this->capture->keep(context.Get(), this->kept, this->keptSize, false)) {
		return;
	}
	// Its first change since it rested, or its first picture: whoever shows its blur follows it from this picture on
	// (MovingWallpaper) until it rests again. One that lets something through has nothing whole to blur: live, then.
	const auto moving = BlurredWallpaper::opaque(this->sample());
	if (moving)
		if (const auto blurred = blurOf(this->draw.Get(), this->kept.Get())) this->paintShared(blurred.Get());
	this->followed = true;
	this->changing.start();
	qCDebug(logWallpaper) << "The wallpaper changes; its blur follows it" << (moving ? "picture by picture" : "live");
	if (this->fresh) {
		this->moving = moving;
		this->setFresh(false);
	} else {
		this->setMoving(moving);
	}
	this->capture->changedSinceAsked();
	this->calm.start(CALM_MS);
}

void BlurredWallpaper::render() {
	if (this->busy) {
		this->calm.start(CALM_MS);
		return;
	}
	if (this->capture != nullptr) {
		ComPtr<ID3D11DeviceContext> context;
		this->d3d->GetImmediateContext(context.GetAddressOf());
		this->capture->keep(context.Get(), this->kept, this->keptSize, false);
	}
	if (this->kept == nullptr) return;
	QElapsedTimer timer;
	timer.start();
	auto pixels = this->sample();
	if (!BlurredWallpaper::opaque(pixels)) {
		this->setMoving(false);
		qCInfo(logWallpaper) << "The wallpaper lets something through: its blur is made live";
		this->setFresh(false);
		return;
	}
	const auto done = this->paint();
	this->painted = std::move(pixels);
	// With a new picture, setFresh() tells of both at once: told apart, the blur would go live for a frame in between.
	if (done) this->moving = false;
	else this->setMoving(false);
	this->followed = !done;
	qCDebug(logWallpaper) << "Wallpaper blurred" << done << "size" << this->keptSize.cx << this->keptSize.cy << "in"
	                      << timer.elapsed() << "ms, after" << std::exchange(this->handed, 0) << "pictures and"
	                      << (this->changing.isValid() ? this->changing.elapsed() : 0) << "ms of change";
	this->setFresh(done);
}

bool BlurredWallpaper::opaque(const std::vector<quint32>& pixels) {
	return !pixels.empty() && std::ranges::all_of(pixels, [](quint32 pixel) { return pixel >> 24 == 255; });
}

std::vector<quint32> BlurredWallpaper::sample() const {
	ComPtr<ID3D11DeviceContext> context;
	this->d3d->GetImmediateContext(context.GetAddressOf());
	D3D11_TEXTURE2D_DESC description {};
	this->kept->GetDesc(&description);
	description.Width = SAMPLE_SIDE * SAMPLE_SIDE;
	description.Height = 1;
	description.Usage = D3D11_USAGE_STAGING;
	description.BindFlags = 0;
	description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ComPtr<ID3D11Texture2D> probe;
	if (FAILED(this->d3d->CreateTexture2D(&description, nullptr, probe.GetAddressOf()))) return {};
	for (auto i = 0; i < SAMPLE_SIDE * SAMPLE_SIDE; ++i) {
		const auto x = static_cast<UINT>(this->keptSize.cx * (2 * (i % SAMPLE_SIDE) + 1) / (2 * SAMPLE_SIDE));
		const auto y = static_cast<UINT>(this->keptSize.cy * (2 * (i / SAMPLE_SIDE) + 1) / (2 * SAMPLE_SIDE));
		const D3D11_BOX pixel {x, y, 0, x + 1, y + 1, 1};
		context->CopySubresourceRegion(probe.Get(), 0, static_cast<UINT>(i), 0, 0, this->kept.Get(), 0, &pixel);
	}
	D3D11_MAPPED_SUBRESOURCE map {};
	if (FAILED(context->Map(probe.Get(), 0, D3D11_MAP_READ, 0, &map))) return {};
	const auto* row = static_cast<const quint32*>(map.pData);
	std::vector<quint32> pixels(row, row + SAMPLE_SIDE * SAMPLE_SIDE);
	context->Unmap(probe.Get(), 0);
	return pixels;
}

bool BlurredWallpaper::paint() {
	const auto width = static_cast<UINT>(this->area.width());
	const auto height = static_cast<UINT>(this->area.height());
	if (this->surface == nullptr
	    && FAILED(this->composition->CreateSurface(width, height, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED,
	                                               this->surface.GetAddressOf())))
		return false;
	const auto blurred = blurOf(this->draw.Get(), this->kept.Get());
	if (blurred == nullptr) return false;
	const auto done = paintSurface(this->draw.Get(), this->area, this->surface.Get(), blurred.Get()) && SUCCEEDED(this->composition->Commit());
	if (done) this->paintShared(blurred.Get());
	return done;
}

void BlurredWallpaper::paintShared(ID2D1Effect* blurred) {
	if (this->sharedPicture == nullptr) {
		D3D11_TEXTURE2D_DESC description {};
		description.Width = static_cast<UINT>(this->area.width());
		description.Height = static_cast<UINT>(this->area.height());
		description.MipLevels = description.ArraySize = 1;
		description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		description.SampleDesc.Count = 1;
		description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		description.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
		ComPtr<IDXGIResource> resource;
		if (FAILED(this->d3d->CreateTexture2D(&description, nullptr, this->sharedPicture.GetAddressOf()))
		    || FAILED(this->sharedPicture.As(&resource)) || FAILED(resource->GetSharedHandle(&this->sharedHandle)))
		{
			qCWarning(logWallpaper) << "The blurred wallpaper cannot be shared; the tiles' scene blurs live";
			this->sharedPicture.Reset();
			this->sharedHandle = nullptr;
			return;
		}
	}
	ComPtr<IDXGISurface> into;
	if (FAILED(this->sharedPicture.As(&into)) || !drawInto(this->draw.Get(), this->area, into.Get(), {}, blurred)) return;
	ComPtr<ID3D11DeviceContext> context;
	this->d3d->GetImmediateContext(context.GetAddressOf());
	context->Flush();
	this->sharedPainted = ++paintedCount();
	publish();
}

std::vector<BlurredWallpaper::Shared> BlurredWallpaper::shared() {
	std::vector<Shared> pictures;
	for (const auto* one: all()) {
		if (one->sharedHandle == nullptr || one->sharedPainted == 0) continue;
		const auto found = std::ranges::find_if(pictures, [one](const Shared& known) { return known.monitor == one->monitor; });
		const auto picture = Shared {
		    .monitor = one->monitor,
		    .handle = reinterpret_cast<quintptr>(one->sharedHandle),
		    .painted = one->sharedPainted,
		};
		if (found == pictures.end()) pictures.push_back(picture);
		else if (found->painted < picture.painted) *found = picture;
	}
	return pictures;
}

void BlurredWallpaper::setPublished(std::function<void()> published) { publishedCallback() = std::move(published); }

std::unique_ptr<MovingWallpaper> MovingWallpaper::follow(IDCompositionDevice* composition, ID3D11DeviceContext* context, HWND window,
                                                         const QRect& monitor, std::function<void()> arrived) {
	auto surface = BlurredWallpaper::lastOfMoving(composition, context, window, monitor);
	if (surface == nullptr) return nullptr;
	auto made = std::unique_ptr<MovingWallpaper>(new MovingWallpaper());
	made->surface = std::move(surface);
	made->context = context;
	made->area = monitor.translated(-blur::windowRect(window).topLeft());
	ComPtr<ID3D11Device> d3d;
	ComPtr<IDXGIDevice> dxgi;
	context->GetDevice(d3d.GetAddressOf());
	made->draw = drawOn(d3d.Get());
	// Without these it stays at the picture it starts from: still whole, only not moving.
	if (made->draw != nullptr && SUCCEEDED(d3d.As(&dxgi))) made->capture = LiveCapture::startSoon(window, dxgi.Get(), SIZE {}, std::move(arrived));
	return made;
}

bool MovingWallpaper::step() {
	// Straight from the capture's own texture, with the same effect every time: copying the picture, looking at it and
	// making the effect anew cost as much as the blur itself.
	const auto painted = this->capture != nullptr && this->capture->lend([this](ID3D11Texture2D* picture, SIZE) {
		if (!blurInto(this->draw.Get(), picture, this->blur)) return false;
		const auto done = paintSurface(this->draw.Get(), this->area, this->surface.Get(), this->blur.Get());
		this->blur->SetInput(0, nullptr);
		this->context->Flush();
		return done;
	});
	if (painted) ++this->pictures;
	return painted;
}

} // namespace qs::windows
