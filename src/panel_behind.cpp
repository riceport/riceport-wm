#include "panel_behind.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

#include <d2d1_1.h>
#include <d2d1effects.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <cstring>

#include <qdir.h>
#include <qtenvironmentvariables.h>
#include <qimage.h>
#include <qloggingcategory.h>
#include <qregion.h>

#include "blur_sources.hpp"
#include "dwindle_scene.hpp"
#include "live_capture.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logPanelBehind, "riceport.wm.blur.panels", QtInfoMsg);

template <typename T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

constexpr auto FORMAT = D2D1_PIXEL_FORMAT {DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED};
// Once a frame while any panel blurs.
constexpr int TICK_MS = 16;
// The blur reaches this far: what lies this close outside a panel's part counts too.
constexpr int REACH = static_cast<int>(blur::DEVIATION * 3);
// A panel draws a little past its input mask (antialiased edges): the blurred picture covers that too.
constexpr int SPILL = 8;
constexpr int MAX_ZONES = 16;
constexpr ULONGLONG KEEP_MS = 10000;

BOOL CALLBACK collectMonitor(HMONITOR, HDC, LPRECT rect, LPARAM data) {
	reinterpret_cast<QList<QRect>*>(data)->append(QRect(rect->left, rect->top, rect->right - rect->left, rect->bottom - rect->top)); // NOLINT
	return TRUE;
}

D2D1_RECT_F rectF(const QRect& rect, QPoint origin) {
	return D2D1::RectF(static_cast<float>(rect.left() - origin.x()), static_cast<float>(rect.top() - origin.y()),
	                   static_cast<float>(rect.left() + rect.width() - origin.x()), static_cast<float>(rect.top() + rect.height() - origin.y()));
}

} // namespace

struct PanelBehind::Impl {
	struct Panel {
		HWND hwnd = nullptr;
		QList<QRect> zones;
		QList<blur::Behind> sources;
		// The windows last written to the log.
		std::vector<HWND> described;
	};
	struct Kept {
		std::shared_ptr<LiveCapture> capture;
		ComPtr<ID3D11Texture2D> texture;
		ComPtr<ID2D1Bitmap1> bitmap;
		SIZE size {};
		// What its newest pictures changed this time, in screen pixels.
		std::vector<QRect> changed;
		ULONGLONG used = 0;
	};
	struct Monitor {
		QRect rect;
		ComPtr<ID3D11Texture2D> composite;
		ComPtr<ID2D1Bitmap1> compositeBitmap;
		ComPtr<ID3D11Texture2D> shared;
		ComPtr<ID2D1Bitmap1> sharedTarget;
		HANDLE handle = nullptr;
		quint64 painted = 0;
		bool whole = true;
	};

	std::map<qint64, Panel> panels;
	std::map<HWND, Kept> kept;
	std::vector<Monitor> monitors;
	ComPtr<ID3D11DeviceContext> context;
	ComPtr<ID3D11Device> d3d;
	ComPtr<ID2D1DeviceContext> draw;
	ComPtr<ID2D1Effect> blur;
	quint64 painted = 0;
	bool failed = false;

	bool prepare();
	bool make(Monitor& monitor) const;
	// Takes the newest picture of the window, if it changed something; true when it did.
	bool take(const blur::Behind& source, Kept& kept) const;
	// Where a window's picture goes on the screen.
	[[nodiscard]] static QRect placeOf(const blur::Behind& source, SIZE size);
	void compose(Monitor& monitor, const QList<std::pair<const Panel*, QRect>>& parts);
	void dump(const Monitor& monitor);
};

bool PanelBehind::Impl::prepare() {
	if (this->draw != nullptr) return true;
	if (this->failed) return false;
	this->failed = true;
	this->context = DwindleScene::captureContext();
	if (this->context == nullptr) return false;
	this->context->GetDevice(this->d3d.GetAddressOf());
	ComPtr<IDXGIDevice> dxgi;
	ComPtr<ID2D1Device> d2d;
	if (FAILED(this->d3d.As(&dxgi)) || FAILED(D2D1CreateDevice(dxgi.Get(), nullptr, d2d.GetAddressOf()))
	    || FAILED(d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, this->draw.GetAddressOf()))
	    || FAILED(this->draw->CreateEffect(CLSID_D2D1GaussianBlur, this->blur.GetAddressOf())))
	{
		qCWarning(logPanelBehind) << "No Direct2D for the blur behind the panels";
		this->draw.Reset();
		return false;
	}
	this->blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, blur::DEVIATION);
	this->blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
	this->failed = false;
	return true;
}

bool PanelBehind::Impl::make(Monitor& monitor) const {
	D3D11_TEXTURE2D_DESC description {};
	description.Width = static_cast<UINT>(monitor.rect.width());
	description.Height = static_cast<UINT>(monitor.rect.height());
	description.MipLevels = description.ArraySize = 1;
	description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	description.SampleDesc.Count = 1;
	description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	ComPtr<IDXGISurface> composite;
	ComPtr<IDXGISurface> shared;
	ComPtr<IDXGIResource> resource;
	if (FAILED(this->d3d->CreateTexture2D(&description, nullptr, monitor.composite.GetAddressOf()))) return false;
	description.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
	if (FAILED(this->d3d->CreateTexture2D(&description, nullptr, monitor.shared.GetAddressOf()))
	    || FAILED(monitor.shared.As(&resource)) || FAILED(resource->GetSharedHandle(&monitor.handle))
	    || FAILED(monitor.composite.As(&composite)) || FAILED(monitor.shared.As(&shared))
	    || FAILED(this->draw->CreateBitmapFromDxgiSurface(composite.Get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, FORMAT),
	                                                      monitor.compositeBitmap.GetAddressOf()))
	    || FAILED(this->draw->CreateBitmapFromDxgiSurface(
	        shared.Get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, FORMAT),
	        monitor.sharedTarget.GetAddressOf())))
	{
		monitor.handle = nullptr;
		return false;
	}
	return true;
}

QRect PanelBehind::Impl::placeOf(const blur::Behind& source, SIZE size) {
	// A capture holds the window's visible frame, without the invisible border around it.
	auto at = source.rect.topLeft();
	const auto frame = blur::frameOf(source.hwnd);
	if (frame.width() == size.cx && frame.height() == size.cy) at = frame.topLeft();
	return {at, QSize(size.cx, size.cy)};
}

bool PanelBehind::Impl::take(const blur::Behind& source, Kept& kept) const {
	kept.changed.clear();
	if (kept.capture == nullptr) return false;
	// A picture handed over again unchanged makes nothing new, unless there is none yet.
	std::vector<RECT> changed;
	if (!kept.capture->takeChanges(changed) && kept.texture != nullptr) return false;
	// Copied straight from the capture: looking at what it holds would wait for the graphics card each time.
	const auto took = kept.capture->lend([this, &kept](ID3D11Texture2D* picture, SIZE size) {
		if (size.cx <= 0 || size.cy <= 0) return false;
		if (kept.texture == nullptr || kept.size.cx != size.cx || kept.size.cy != size.cy) {
			D3D11_TEXTURE2D_DESC description {};
			picture->GetDesc(&description);
			D3D11_TEXTURE2D_DESC own {};
			own.Width = static_cast<UINT>(size.cx);
			own.Height = static_cast<UINT>(size.cy);
			own.MipLevels = own.ArraySize = 1;
			own.Format = description.Format;
			own.SampleDesc.Count = 1;
			own.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			ComPtr<ID3D11Texture2D> fresh;
			ComPtr<IDXGISurface> surface;
			ComPtr<ID2D1Bitmap1> bitmap;
			if (FAILED(this->d3d->CreateTexture2D(&own, nullptr, fresh.GetAddressOf())) || FAILED(fresh.As(&surface))
			    || FAILED(this->draw->CreateBitmapFromDxgiSurface(surface.Get(), D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, FORMAT),
			                                                      bitmap.GetAddressOf())))
				return false;
			kept.texture = std::move(fresh);
			kept.bitmap = std::move(bitmap);
			kept.size = size;
		}
		const D3D11_BOX box {0, 0, 0, static_cast<UINT>(size.cx), static_cast<UINT>(size.cy), 1};
		this->context->CopySubresourceRegion(kept.texture.Get(), 0, 0, 0, 0, picture, 0, &box);
		return true;
	}, false);
	if (!took) return false;
	const auto place = placeOf(source, kept.size);
	if (changed.empty()) kept.changed.push_back(place);
	for (const auto& rect: changed)
		kept.changed.push_back(QRect(QPoint(rect.left, rect.top), QPoint(rect.right - 1, rect.bottom - 1)).translated(place.topLeft()) & place);
	return true;
}

void PanelBehind::Impl::compose(Monitor& monitor, const QList<std::pair<const Panel*, QRect>>& parts) {
	const auto origin = monitor.rect.topLeft();
	this->draw->SetTarget(monitor.compositeBitmap.Get());
	this->draw->BeginDraw();
	for (const auto& [panel, part]: parts) {
		const auto area = part.adjusted(-REACH, -REACH, REACH, REACH) & monitor.rect;
		this->draw->PushAxisAlignedClip(rectF(area, origin), D2D1_ANTIALIAS_MODE_ALIASED);
		// Behind everything, as in Hyprland.
		this->draw->Clear(D2D1::ColorF(0, 0, 0, 1));
		for (const auto& source: panel->sources) {
			const auto found = this->kept.find(source.hwnd);
			if (found == this->kept.end() || found->second.bitmap == nullptr) continue;
			const auto& picture = found->second;
			const auto place = placeOf(source, picture.size);
			this->draw->DrawBitmap(picture.bitmap.Get(), rectF(place, origin), static_cast<float>(source.opacity) / 255.0f,
			                       D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
			                       D2D1::RectF(0, 0, static_cast<float>(picture.size.cx), static_cast<float>(picture.size.cy)));
		}
		this->draw->PopAxisAlignedClip();
	}
	this->draw->EndDraw();

	this->blur->SetInput(0, monitor.compositeBitmap.Get());
	this->draw->SetTarget(monitor.sharedTarget.Get());
	this->draw->BeginDraw();
	for (const auto& [panel, part]: parts) {
		const auto area = part.adjusted(-SPILL, -SPILL, SPILL, SPILL) & monitor.rect;
		this->draw->PushAxisAlignedClip(rectF(area, origin), D2D1_ANTIALIAS_MODE_ALIASED);
		this->draw->DrawImage(this->blur.Get(), D2D1::Point2F(0, 0), D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
		                      D2D1_COMPOSITE_MODE_SOURCE_COPY);
		this->draw->PopAxisAlignedClip();
	}
	this->draw->EndDraw();
	this->draw->SetTarget(nullptr);
	this->blur->SetInput(0, nullptr);
	this->context->Flush();
	monitor.painted = ++this->painted;
	this->dump(monitor);
}

// With RICEPORT_PANEL_BEHIND_DUMP=1, the first pictures put together are written to logs\panel-behind-dump as
// files, with what each window behind gave: to see what the blur is made of. Writing them holds the window manager
// back for a second each, so only on purpose, never by a folder left behind (11-dic-2026: it held it 16 s).
void PanelBehind::Impl::dump(const Monitor& monitor) {
	static const auto wanted = qEnvironmentVariableIntValue("RICEPORT_PANEL_BEHIND_DUMP") == 1;
	static const auto folder = QString::fromLocal8Bit(qgetenv("LOCALAPPDATA")) + QStringLiteral("/Riceport/logs/panel-behind-dump");
	static auto written = 0;
	if (!wanted || written >= 20) return;
	if (written == 0) QDir().mkpath(folder);
	const auto save = [this](ID3D11Texture2D* texture, SIZE size, const QString& path) {
		D3D11_TEXTURE2D_DESC description {};
		texture->GetDesc(&description);
		description.Usage = D3D11_USAGE_STAGING;
		description.BindFlags = 0;
		description.MiscFlags = 0;
		description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ComPtr<ID3D11Texture2D> staging;
		if (FAILED(this->d3d->CreateTexture2D(&description, nullptr, staging.GetAddressOf()))) return;
		this->context->CopyResource(staging.Get(), texture);
		D3D11_MAPPED_SUBRESOURCE map {};
		if (FAILED(this->context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) return;
		QImage image(static_cast<int>(size.cx), static_cast<int>(size.cy), QImage::Format_ARGB32_Premultiplied);
		for (auto y = 0; y < size.cy; ++y)
			std::memcpy(image.scanLine(y), static_cast<const char*>(map.pData) + static_cast<size_t>(y) * map.RowPitch, static_cast<size_t>(size.cx) * 4);
		this->context->Unmap(staging.Get(), 0);
		image.save(path);
	};
	const auto stamp = QString::number(GetTickCount64() % 1000000);
	const auto prefix = QStringLiteral("%1/%2-%3").arg(folder).arg(written, 2, 10, QChar('0')).arg(stamp);
	save(monitor.composite.Get(), SIZE {monitor.rect.width(), monitor.rect.height()}, prefix + QStringLiteral("-junto.png"));
	save(monitor.shared.Get(), SIZE {monitor.rect.width(), monitor.rect.height()}, prefix + QStringLiteral("-borroso.png"));
	for (const auto& [hwnd, kept]: this->kept) {
		if (kept.texture == nullptr) continue;
		wchar_t name[64] {};
		GetClassNameW(hwnd, name, 64);
		save(kept.texture.Get(), kept.size, prefix + QStringLiteral("-%1.png").arg(QString::fromWCharArray(name)));
	}
	++written;
}

PanelBehind* PanelBehind::instance() {
	static auto* behind = new PanelBehind(); // NOLINT
	return behind;
}

PanelBehind::PanelBehind(): impl(std::make_unique<Impl>()) {
	this->timer.setInterval(TICK_MS);
	this->timer.setTimerType(Qt::PreciseTimer);
	QObject::connect(&this->timer, &QTimer::timeout, this, &PanelBehind::tick);
}

PanelBehind::~PanelBehind() = default;

void PanelBehind::setZones(qint64 panel, HWND hwnd, const QList<QRect>& zones) {
	auto& panels = this->impl->panels;
	if (zones.isEmpty()) {
		if (panels.erase(panel) == 0) return;
	} else {
		auto& entry = panels[panel];
		if (entry.hwnd == hwnd && entry.zones == zones) return;
		const auto first = entry.hwnd == nullptr;
		entry.hwnd = hwnd;
		// What the old parts covered stays as it was; the new ones are made at once.
		entry.zones = zones;
		entry.sources.clear();
		if (first) qCInfo(logPanelBehind) << "Panel" << hwnd << "blurs what lies behind it";
	}
	if (!this->timer.isActive()) this->timer.start();
	this->tick();
}

std::vector<PanelBehind::Shared> PanelBehind::shared() const {
	std::vector<Shared> pictures;
	for (const auto& monitor: this->impl->monitors)
		if (monitor.handle != nullptr && monitor.painted != 0)
			pictures.push_back({.monitor = monitor.rect, .handle = reinterpret_cast<quintptr>(monitor.handle), .painted = monitor.painted});
	return pictures;
}

void PanelBehind::tick() {
	auto& impl = *this->impl;
	// A shell that went away tells nothing.
	std::erase_if(impl.panels, [](const auto& entry) { return !IsWindow(entry.second.hwnd); });
	if (impl.panels.empty()) {
		this->timer.stop();
		impl.kept.clear();
		return;
	}
	if (!impl.prepare()) {
		this->timer.stop();
		return;
	}

	QList<QRect> screens;
	EnumDisplayMonitors(nullptr, nullptr, &collectMonitor, reinterpret_cast<LPARAM>(&screens));
	std::erase_if(impl.monitors, [&screens](const Impl::Monitor& m) { return !screens.contains(m.rect); });

	// What changed under each panel, by the windows that drew and the windows that came, went or moved.
	std::set<HWND> drew;
	std::set<HWND> used;
	std::map<qint64, bool> moved;
	for (auto& [id, panel]: impl.panels) {
		auto bounds = QRect();
		for (const auto& zone: panel.zones) bounds |= zone;
		bounds.adjust(-REACH, -REACH, REACH, REACH);
		for (const auto& screen: screens)
			if (screen.intersects(bounds)) {
				const auto found = std::ranges::find_if(impl.monitors, [&screen](const auto& m) { return m.rect == screen; });
				// A monitor's first picture is whole, so that nothing outside the parts is left empty.
				if (found == impl.monitors.end() || found->whole) bounds |= screen;
			}
		// Everything, as the eye sees it: the animations are windows of our own (scenes, stages, dims) over the real
		// ones. A window that shows only where it is not one colour cannot be put together from its capture.
		auto sources = blur::behind(panel.hwnd, {}, bounds, true);
		// The panels share one picture per monitor: one that blurs must not show up in the picture of another, or it
		// would draw itself blurred under itself, more or less depending on which part was made last.
		sources.removeIf([&impl](const blur::Behind& source) {
			if (std::ranges::any_of(impl.panels, [&source](const auto& entry) { return entry.second.hwnd == source.hwnd; })) return true;
			DWORD flags = 0;
			return (GetWindowLongPtrW(source.hwnd, GWL_EXSTYLE) & WS_EX_LAYERED) != 0
			    && GetLayeredWindowAttributes(source.hwnd, nullptr, nullptr, &flags) && (flags & LWA_COLORKEY) != 0;
		});
		moved[id] = sources != panel.sources;
		panel.sources = std::move(sources);
		for (const auto& source: panel.sources) {
			// Under two panels, it is taken once.
			if (!used.insert(source.hwnd).second) continue;
			auto& kept = impl.kept[source.hwnd];
			if (kept.capture == nullptr) kept.capture = DwindleScene::sharedCapture(source.hwnd);
			if (impl.take(source, kept)) drew.insert(source.hwnd);
		}
	}
	// Kept a while after it is no longer behind: an animation's windows come back with the next one, and setting a
	// capture up takes longer than a frame.
	const auto now = GetTickCount64();
	for (auto& [hwnd, kept]: impl.kept)
		if (used.contains(hwnd)) kept.used = now;
	// Our own (the animations' windows) stay while they are there: hidden, they cost nothing.
	std::erase_if(impl.kept, [now](const auto& entry) {
		if (!IsWindow(entry.first)) return true;
		DWORD pid = 0;
		GetWindowThreadProcessId(entry.first, &pid);
		return pid != GetCurrentProcessId() && now - entry.second.used > KEEP_MS;
	});

	// Whenever the windows behind a panel are others, which they are and how each one is captured.
	for (auto& [id, panel]: impl.panels) {
		std::vector<HWND> now;
		for (const auto& source: panel.sources) now.push_back(source.hwnd);
		if (now == panel.described) continue;
		panel.described = now;
		auto list = QString();
		for (const auto& source: panel.sources) {
			wchar_t name[64] {};
			GetClassNameW(source.hwnd, name, 64);
			const auto found = impl.kept.find(source.hwnd);
			const auto state = found == impl.kept.end() ? QStringLiteral("untracked")
			                 : found->second.capture == nullptr ? QStringLiteral("no capture")
			                 : found->second.capture->failed() ? QStringLiteral("capture failed")
			                 : found->second.bitmap == nullptr ? QStringLiteral("no picture yet")
			                                                   : QStringLiteral("%1x%2").arg(found->second.size.cx).arg(found->second.size.cy);
			list += QStringLiteral(" %1(%2 a%3 %4,%5 %6x%7: %8)")
			            .arg(reinterpret_cast<quintptr>(source.hwnd), 0, 16)
			            .arg(QString::fromWCharArray(name))
			            .arg(source.opacity)
			            .arg(source.rect.x())
			            .arg(source.rect.y())
			            .arg(source.rect.width())
			            .arg(source.rect.height())
			            .arg(state);
		}
		qCInfo(logPanelBehind).noquote() << "Behind panel" << panel.hwnd << "bottom first:" << list;
	}
	auto published = false;
	for (const auto& screen: screens) {
		QList<std::pair<const Impl::Panel*, QRect>> parts;
		auto changed = false;
		auto found = std::ranges::find_if(impl.monitors, [&screen](const auto& m) { return m.rect == screen; });
		const auto whole = found == impl.monitors.end() || found->whole;
		for (const auto& [id, panel]: impl.panels) {
			QList<QRect> zones;
			for (const auto& zone: panel.zones)
				if (zone.intersects(screen)) zones.append(zone & screen);
			if (zones.isEmpty()) continue;
			if (zones.size() > MAX_ZONES) {
				auto bounds = QRect();
				for (const auto& zone: zones) bounds |= zone;
				zones = {bounds};
			}
			if (whole) zones = {screen};
			// Only the parts something changed near are made again; the others keep their picture.
			for (const auto& zone: zones) {
				const auto reach = zone.adjusted(-REACH, -REACH, REACH, REACH);
				auto touched = whole || moved[id];
				for (const auto& source: panel.sources) {
					if (touched) break;
					if (!drew.contains(source.hwnd)) continue;
					for (const auto& rect: impl.kept[source.hwnd].changed)
						if (rect.intersects(reach)) {
							touched = true;
							break;
						}
				}
				if (!touched) continue;
				parts.append({&panel, zone});
				changed = true;
			}
		}
		if (parts.isEmpty() || (!changed && !whole)) continue;
		if (found == impl.monitors.end()) {
			impl.monitors.push_back({.rect = screen});
			found = std::prev(impl.monitors.end());
			if (!impl.make(*found)) {
				qCWarning(logPanelBehind) << "No picture of what lies behind the panels on" << screen;
				impl.monitors.erase(found);
				continue;
			}
		}
		impl.compose(*found, parts);
		found->whole = false;
		published = true;
	}
	if (published && this->published) this->published();
}

} // namespace qs::windows
