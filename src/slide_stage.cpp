#include "slide_stage.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <map>
#include <utility>

#include <d2d1_1.h>
#include <d2d1effects.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <qcoreapplication.h>
#include <qelapsedtimer.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qobject.h>
#include <qtimer.h>

#include "blur_sources.hpp"
#include "blurred_wallpaper.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logSlideStage, "riceport.wm.slide.stage", QtWarningMsg);

using Microsoft::WRL::ComPtr;

} // namespace

struct SlideStage::Impl {
	using Key = std::pair<qsizetype, HWND>;

	struct Entry {
		Window window;
		ComPtr<IDCompositionVisual2> container;
		ComPtr<IDCompositionRectangleClip> clip;
		// The blur under it: holds the wallpaper still while the desktop moves.
		ComPtr<IDCompositionVisual2> under;
		ComPtr<IDCompositionVisual2> wallpaper;
		ComPtr<IDCompositionGaussianBlurEffect> blur;
		ComPtr<IDCompositionVisual2> veil;
		ComPtr<IDCompositionEffectGroup> veilFade;
		std::vector<blur::Copy> underCopies;
		QList<QPair<HWND, QRect>> behind;
		ComPtr<IDCompositionVisual2> faded;
		ComPtr<IDCompositionEffectGroup> fade;
		blur::Copy copy;
		ComPtr<IDCompositionVisual2> shade;
		ComPtr<IDCompositionEffectGroup> shadeFade;
	};
	struct Desktop {
		ComPtr<IDCompositionVisual2> visual;
		Motion motion;
		ComPtr<IDCompositionEffectGroup> fade;
		ComPtr<IDCompositionAnimation> away;
		ComPtr<IDCompositionAnimation> awayY;
		QList<HWND> order;
	};

	HWND host = nullptr;
	ComPtr<IDCompositionDesktopDevice> device;
	ComPtr<IDCompositionDevice3> device3;
	ComPtr<IDCompositionDevice> plain;
	ComPtr<IDCompositionVisual2> root;
	ComPtr<IDCompositionVisual2> base;
	ComPtr<IDCompositionSurface> black;
	QRect monitor;
	QList<HWND> sources;
	QList<blur::Behind> backdrop;
	std::map<Key, Entry> entries;
	std::map<qsizetype, Desktop> desktops;
	ComPtr<ID3D11Device> d3d;
	std::unique_ptr<BlurredWallpaper> wallpaper;
	// Before `moving`, which a capture thread may still be telling of a picture as it goes.
	QObject relay;
	std::atomic<bool> stepQueued = false;
	// A video's blur, made once for each of its pictures, whole: a live blur in DWM is redone only where the screen
	// changed, and its edges there come out wrong for a frame.
	std::unique_ptr<MovingWallpaper> moving;

	// The blurred picture, or the moving one of a video. Null for the live blur.
	IDCompositionSurface* wallpaperPicture() {
		if (auto* still = this->wallpaper->picture(); still != nullptr) return still;
		if (this->moving == nullptr) {
			ComPtr<ID3D11DeviceContext> context;
			this->d3d->GetImmediateContext(context.GetAddressOf());
			this->moving = MovingWallpaper::follow(this->plain.Get(), context.Get(), this->sources.last(), this->monitor, [this] {
				if (this->stepQueued.exchange(true)) return;
				QMetaObject::invokeMethod(&this->relay, [this] {
					this->stepQueued = false;
					if (this->moving != nullptr && this->moving->step()) this->device->Commit();
				}, Qt::QueuedConnection);
			});
		}
		return this->moving != nullptr ? this->moving->picture() : nullptr;
	}

	~Impl() {
		for (auto& [key, entry]: this->entries) this->release(entry);
	}

	static void release(Entry& entry) {
		blur::dropCopies(entry.underCopies, nullptr);
		if (entry.copy.handle != nullptr) DwmUnregisterThumbnail(entry.copy.handle);
		entry.copy = {};
	}

	bool makeBlack(ID3D11Device* d3d) {
		ComPtr<ID3D11DeviceContext> context;
		d3d->GetImmediateContext(context.GetAddressOf());
		ComPtr<ID3D11Texture2D> target;
		POINT offset {};
		if (FAILED(this->device->CreateSurface(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, this->black.GetAddressOf()))
		    || FAILED(this->black->BeginDraw(nullptr, IID_PPV_ARGS(target.GetAddressOf()), &offset)))
			return false;
		const quint32 pixel = 0xff000000;
		const D3D11_BOX box {static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0,
		                     static_cast<UINT>(offset.x + 1), static_cast<UINT>(offset.y + 1), 1};
		context->UpdateSubresource(target.Get(), 0, &box, &pixel, 4, 0);
		return SUCCEEDED(this->black->EndDraw());
	}

	// A value following the motion from one end to the other; null when it does not change.
	ComPtr<IDCompositionAnimation> follow(const Motion& motion, double from, double to) const {
		if (from == to || motion.seconds <= 0) return nullptr;
		ComPtr<IDCompositionAnimation> animation;
		LARGE_INTEGER begin {};
		begin.QuadPart = motion.start;
		if (FAILED(this->device->CreateAnimation(animation.GetAddressOf())) || FAILED(animation->SetAbsoluteBeginTime(begin)))
			return nullptr;
		for (const auto& part: dwindle::curveSegments(from, to, motion.seconds, motion.curve)) {
			if (FAILED(animation->AddCubic(part.begin, static_cast<float>(part.value), static_cast<float>(part.linear),
			                               static_cast<float>(part.quadratic), static_cast<float>(part.cubic))))
				return nullptr;
		}
		if (FAILED(animation->End(motion.seconds, static_cast<float>(to)))) return nullptr;
		return animation;
	}

	static void place(IDCompositionVisual2* visual, IDCompositionAnimation* x, double stillX, IDCompositionAnimation* y, double stillY) {
		if (x != nullptr) visual->SetOffsetX(x);
		else visual->SetOffsetX(static_cast<float>(stillX));
		if (y != nullptr) visual->SetOffsetY(y);
		else visual->SetOffsetY(static_cast<float>(stillY));
	}

	bool move(Desktop& desktop, const Motion& motion) const {
		desktop.motion = motion;
		const auto x = this->follow(motion, motion.from, motion.to);
		const auto y = this->follow(motion, motion.fromY, motion.toY);
		desktop.away = this->follow(motion, -motion.from, -motion.to);
		desktop.awayY = this->follow(motion, -motion.fromY, -motion.toY);
		place(desktop.visual.Get(), x.Get(), motion.to, y.Get(), motion.toY);
		if (desktop.fade == nullptr && motion.alphaFrom == 1 && motion.alphaTo == 1) return true;
		if (desktop.fade == nullptr
		    && (FAILED(this->device->CreateEffectGroup(desktop.fade.GetAddressOf())) || FAILED(desktop.visual->SetEffect(desktop.fade.Get()))))
			return false;
		const auto alpha = this->follow(motion, motion.alphaFrom, motion.alphaTo);
		return SUCCEEDED(alpha != nullptr ? desktop.fade->SetOpacity(alpha.Get()) : desktop.fade->SetOpacity(static_cast<float>(motion.alphaTo)));
	}

	// The visual holding the copy, with the part of the source to show brought to `rect`.
	bool fit(Entry& entry) const {
		const auto& window = entry.window;
		SIZE bitmap {};
		const auto raw = blur::windowRect(window.source);
		if (raw.isEmpty() || FAILED(DwmQueryThumbnailSourceSize(entry.copy.handle, &bitmap)) || bitmap.cx <= 0 || bitmap.cy <= 0)
			return false;
		const auto whole = QRect(0, 0, bitmap.cx, bitmap.cy);
		const auto visible = blur::frameOf(window.source);
		auto shown = window.region;
		auto content = QRect(QPoint(), raw.size());
		if (shown.isEmpty()) shown = visible.isEmpty() ? content : visible.translated(-raw.topLeft());
		// A picture with the size of the visible frame still counts its origin from the window's corner.
		if (bitmap.cx != raw.width() || bitmap.cy != raw.height()) {
			if (whole.size() != shown.size()) {
				shown = whole;
				content = whole;
			}
		}
		DWM_THUMBNAIL_PROPERTIES props {};
		props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | blur::COMPOSITION_THUMBNAIL;
		props.fVisible = TRUE;
		props.opacity = 255;
		props.rcSource = props.rcDestination = {0, 0, content.width(), content.height()};
		if (FAILED(DwmUpdateThumbnailProperties(entry.copy.handle, &props))) return false;

		const auto scaleX = static_cast<float>(window.rect.width()) / static_cast<float>(shown.width());
		const auto scaleY = static_cast<float>(window.rect.height()) / static_cast<float>(shown.height());
		D2D_MATRIX_3X2_F place {};
		place._11 = scaleX;
		place._22 = scaleY;
		place._31 = static_cast<float>(window.rect.x()) - static_cast<float>(shown.x()) * scaleX;
		place._32 = static_cast<float>(window.rect.y()) - static_cast<float>(shown.y()) * scaleY;
		return SUCCEEDED(entry.faded->SetTransform(place));
	}

	bool setFade(Entry& entry, const DimLevel& level) const {
		if (level.from == 1 && level.to == 1) return SUCCEEDED(entry.faded->SetEffect(nullptr));
		if (entry.fade == nullptr && FAILED(this->device->CreateEffectGroup(entry.fade.GetAddressOf()))) return false;
		return InactiveDim::applyLevel(this->plain.Get(), entry.fade.Get(), level) && SUCCEEDED(entry.faded->SetEffect(entry.fade.Get()));
	}

	bool setShade(Entry& entry) const {
		if (!entry.window.dim.has_value()) {
			return entry.shade == nullptr || SUCCEEDED(entry.shadeFade->SetOpacity(0.0f));
		}
		if (entry.shade == nullptr) {
			if (FAILED(this->device->CreateVisual(entry.shade.GetAddressOf()))
			    || FAILED(this->device->CreateEffectGroup(entry.shadeFade.GetAddressOf()))
			    || FAILED(entry.shade->SetContent(this->black.Get())) || FAILED(entry.shade->SetEffect(entry.shadeFade.Get()))
			    || FAILED(entry.container->AddVisual(entry.shade.Get(), FALSE, nullptr)))
				return false;
		}
		const auto& rect = entry.window.rect;
		D2D_MATRIX_3X2_F cover {};
		cover._11 = static_cast<float>(rect.width());
		cover._22 = static_cast<float>(rect.height());
		cover._31 = static_cast<float>(rect.x());
		cover._32 = static_cast<float>(rect.y());
		return SUCCEEDED(entry.shade->SetTransform(cover))
		    && InactiveDim::applyLevel(this->plain.Get(), entry.shadeFade.Get(), *entry.window.dim);
	}

	bool addVeil(Entry& entry) const {
		if (entry.window.veil <= 0) return true;
		D2D_MATRIX_3X2_F cover {};
		cover._11 = static_cast<float>(this->monitor.width());
		cover._22 = static_cast<float>(this->monitor.height());
		return SUCCEEDED(this->device->CreateVisual(entry.veil.GetAddressOf()))
		    && SUCCEEDED(this->device->CreateEffectGroup(entry.veilFade.GetAddressOf()))
		    && SUCCEEDED(entry.veil->SetContent(this->black.Get())) && SUCCEEDED(entry.veil->SetTransform(cover))
		    && SUCCEEDED(entry.veil->SetEffect(entry.veilFade.Get()))
		    && SUCCEEDED(entry.wallpaper->AddVisual(entry.veil.Get(), FALSE, nullptr));
	}

	void setVeil(const Entry& entry, const Motion& motion) const {
		if (entry.veilFade == nullptr) return;
		const auto fade = this->follow(motion, entry.window.veil * motion.alphaFrom, entry.window.veil * motion.alphaTo);
		if (fade != nullptr) entry.veilFade->SetOpacity(fade.Get());
		else entry.veilFade->SetOpacity(static_cast<float>(entry.window.veil * motion.alphaTo));
	}

	bool setUnder(Entry& entry, const QList<QPair<HWND, QRect>>& behind, const std::vector<Window>& windows, bool& renewed) {
		const auto& window = entry.window;
		auto* picture = behind.isEmpty() && this->backdrop.isEmpty() ? this->wallpaperPicture() : nullptr;
		// Once on screen it keeps the kind of blur it began with: both look the same, the change might not.
		if (entry.under != nullptr && behind.isEmpty() && entry.behind.isEmpty()) return true;
		if (entry.under != nullptr && entry.behind == behind) return true;
		if (entry.under != nullptr) {
			entry.container->RemoveVisual(entry.under.Get());
			blur::dropCopies(entry.underCopies, nullptr);
			entry.under.Reset();
			entry.wallpaper.Reset();
			entry.blur.Reset();
			entry.veil.Reset();
			entry.veilFade.Reset();
		}
		entry.behind = behind;
		if (!window.blurred) return true;
		renewed = true;
		if (FAILED(this->device->CreateVisual(entry.under.GetAddressOf()))
		    || FAILED(this->device->CreateVisual(entry.wallpaper.GetAddressOf()))
		    || FAILED(entry.under->AddVisual(entry.wallpaper.Get(), FALSE, nullptr)))
			return false;
		if (picture != nullptr) {
			if (FAILED(entry.wallpaper->SetContent(picture))) return false;
		} else {
			if (FAILED(this->device3->CreateGaussianBlurEffect(entry.blur.GetAddressOf()))
			    || FAILED(entry.blur->SetStandardDeviation(blur::DEVIATION)) || FAILED(entry.blur->SetBorderMode(D2D1_BORDER_MODE_HARD))
			    || FAILED(entry.under->SetEffect(entry.blur.Get())))
				return false;
			auto still = this->backdrop;
			if (still.isEmpty())
				for (auto* source: this->sources) still.append({.hwnd = source, .rect = blur::windowRect(source)});
			blur::addCopies(this->host, this->device.Get(), entry.wallpaper.Get(), still, this->monitor.topLeft(), entry.underCopies);
			if (entry.underCopies.empty() || !this->addVeil(entry)) return false;
			for (const auto& [hwnd, rect]: behind) {
				const auto found = std::ranges::find_if(windows, [hwnd](const Window& other) { return other.source == hwnd; });
				const auto raw = blur::windowRect(hwnd);
				const auto frame = blur::frameOf(hwnd);
				const auto inset = frame.isEmpty() ? QPoint() : frame.topLeft() - raw.topLeft();
				const auto alpha = found == windows.end() ? 1.0f : found->alpha.to;
				auto copy = blur::copyOf(this->host, this->device.Get(), hwnd, raw.size(), static_cast<BYTE>(std::lround(alpha * 255)));
				if (copy.visual == nullptr) continue;
				copy.visual->SetOffsetX(static_cast<float>(rect.x() - inset.x()));
				copy.visual->SetOffsetY(static_cast<float>(rect.y() - inset.y()));
				entry.under->AddVisual(copy.visual.Get(), FALSE, nullptr);
				entry.underCopies.push_back(std::move(copy));
			}
		}
		return SUCCEEDED(entry.container->AddVisual(entry.under.Get(), FALSE, entry.faded.Get()));
	}

	bool make(Entry& entry) const {
		entry.copy = blur::copyOf(this->host, this->device.Get(), entry.window.source, blur::windowRect(entry.window.source).size(), 255);
		return entry.copy.visual != nullptr && SUCCEEDED(this->device->CreateVisual(entry.container.GetAddressOf()))
		    && blur::roundedClip(this->device.Get(), entry.window.radius, entry.clip)
		    && SUCCEEDED(entry.container->SetClip(entry.clip.Get()))
		    && SUCCEEDED(this->device->CreateVisual(entry.faded.GetAddressOf()))
		    && SUCCEEDED(entry.faded->AddVisual(entry.copy.visual.Get(), FALSE, nullptr))
		    && SUCCEEDED(entry.container->AddVisual(entry.faded.Get(), FALSE, nullptr));
	}
};

SlideStage::SlideStage() = default;
SlideStage::~SlideStage() { this->detach(); }

bool SlideStage::wanted() {
	static const auto on = qEnvironmentVariableIntValue("RICEPORT_SLIDE_STAGE") == 1;
	return on;
}

qint64 SlideStage::ticks(std::chrono::steady_clock::time_point time) {
	LARGE_INTEGER frequency {};
	QueryPerformanceFrequency(&frequency);
	// steady_clock counts the same counter in nanoseconds.
	const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
	return (ns / 1000000000) * frequency.QuadPart + (ns % 1000000000) * frequency.QuadPart / 1000000000;
}

bool SlideStage::attached() const { return this->impl != nullptr; }
bool SlideStage::showing() const { return this->impl != nullptr && !this->impl->desktops.empty(); }

bool SlideStage::attach(HWND host, IDCompositionDesktopDevice* device, IDCompositionVisual2* root, ID3D11Device* d3d,
                        const QRect& monitor, const QList<HWND>& sources, bool still) {
	this->detach();
	if (host == nullptr || device == nullptr || root == nullptr || d3d == nullptr || sources.isEmpty()) return false;
	auto made = std::make_unique<Impl>();
	made->host = host;
	made->device = device;
	made->root = root;
	made->monitor = monitor;
	made->sources = sources;
	if (FAILED(made->device.As(&made->device3)) || FAILED(made->device.As(&made->plain))
	    || FAILED(device->CreateVisual(made->base.GetAddressOf()))
	    || FAILED(root->AddVisual(made->base.Get(), FALSE, nullptr)) || !made->makeBlack(d3d))
	{
		qCWarning(logSlideStage) << "Could not build the slide's stage; the old slide stays";
		return false;
	}
	made->d3d = d3d;
	made->wallpaper = std::make_unique<BlurredWallpaper>();
	if (still) made->wallpaper->start(device, d3d, sources.last(), monitor);
	this->impl = std::move(made);
	return true;
}

void SlideStage::detach() {
	if (this->impl == nullptr) return;
	this->impl->root->RemoveVisual(this->impl->base.Get());
	this->impl->device->Commit();
	this->impl.reset();
}

bool SlideStage::show(const std::vector<Window>& windows, const std::vector<Motion>& motions) {
	if (this->impl == nullptr || motions.empty()) return false;
	auto& impl = *this->impl;
	QElapsedTimer timer;
	timer.start();
	impl.wallpaper->setBusy(true);
	auto fine = true;

	for (auto it = impl.entries.begin(); it != impl.entries.end();) {
		const auto& key = it->first;
		const auto kept = std::ranges::any_of(windows, [&key](const Window& window) {
			return window.desktop == key.first && window.source == key.second;
		});
		if (kept) {
			++it;
			continue;
		}
		if (const auto desktop = impl.desktops.find(key.first); desktop != impl.desktops.end()) {
			desktop->second.visual->RemoveVisual(it->second.container.Get());
			desktop->second.order.removeAll(key.second);
		}
		Impl::release(it->second);
		it = impl.entries.erase(it);
	}
	for (auto it = impl.desktops.begin(); it != impl.desktops.end();) {
		const auto kept = std::ranges::any_of(motions, [&it](const Motion& motion) { return motion.desktop == it->first; });
		if (kept) {
			++it;
			continue;
		}
		impl.base->RemoveVisual(it->second.visual.Get());
		it = impl.desktops.erase(it);
	}

	QList<qsizetype> turned;
	for (const auto& motion: motions) {
		auto& desktop = impl.desktops[motion.desktop];
		if (desktop.visual == nullptr) {
			fine = fine && SUCCEEDED(impl.device->CreateVisual(desktop.visual.GetAddressOf()))
			    && SUCCEEDED(impl.base->AddVisual(desktop.visual.Get(), FALSE, nullptr));
			if (!fine) break;
		} else if (desktop.motion == motion) {
			continue;
		}
		fine = fine && impl.move(desktop, motion);
		turned.append(motion.desktop);
	}

	auto added = 0;
	std::map<qsizetype, QList<HWND>> order;
	for (const auto& window: windows) {
		if (!fine) break;
		const auto found = impl.desktops.find(window.desktop);
		if (found == impl.desktops.end()) continue;
		auto& desktop = found->second;
		const auto key = Impl::Key(window.desktop, window.source);
		auto place = impl.entries.find(key);
		const auto fresh = place == impl.entries.end();
		if (fresh) {
			Impl::Entry entry;
			entry.window = window;
			if (!impl.make(entry)) {
				qCWarning(logSlideStage) << "No copy of" << window.source << "for the slide";
				Impl::release(entry);
				continue;
			}
			place = impl.entries.emplace(key, std::move(entry)).first;
			++added;
		}
		auto& entry = place->second;
		const auto before = std::exchange(entry.window, window);
		if (fresh || before.rect != window.rect || before.region != window.region) {
			blur::placeClip(entry.clip.Get(), window.rect);
			fine = fine && impl.fit(entry);
		}
		if (fresh || !(before.alpha == window.alpha)) fine = fine && impl.setFade(entry, window.alpha);

		QList<QPair<HWND, QRect>> behind;
		if (window.seesWindows)
			for (const auto& other: windows) {
				if (&other == &window) break;
				if (other.desktop == window.desktop && other.rect.intersects(window.rect)) behind.append({other.source, other.rect});
			}
		auto renewed = false;
		fine = fine && impl.setUnder(entry, behind, windows, renewed);
		if (fresh || before.dim != window.dim || before.rect != window.rect) fine = fine && impl.setShade(entry);
		if (entry.wallpaper != nullptr && (renewed || turned.contains(window.desktop))) {
			Impl::place(entry.wallpaper.Get(), desktop.away.Get(), -desktop.motion.to, desktop.awayY.Get(), -desktop.motion.toY);
			impl.setVeil(entry, desktop.motion);
		}
		order[window.desktop].append(window.source);
	}
	for (auto& [index, desktop]: impl.desktops) {
		const auto& wanted = order[index];
		if (!fine || desktop.order == wanted) continue;
		desktop.visual->RemoveAllVisuals();
		for (auto* source: wanted) desktop.visual->AddVisual(impl.entries.at({index, source}).container.Get(), FALSE, nullptr);
		desktop.order = wanted;
	}
	if (!fine) {
		qCWarning(logSlideStage) << "The slide's stage failed; the old slide takes over";
		this->clear();
		return false;
	}
	const auto committed = SUCCEEDED(impl.device->Commit());
	const auto live = std::ranges::count_if(impl.entries, [](const auto& item) { return item.second.blur != nullptr; });
	qCInfo(logSlideStage) << "Stage:" << impl.desktops.size() << "desktops" << impl.entries.size() << "windows," << added << "new,"
	                      << live << "with live blur, in" << static_cast<double>(timer.nsecsElapsed()) / 1e6 << "ms";
	return committed;
}

void SlideStage::setBackdrop(const QList<blur::Behind>& windows) {
	if (this->impl != nullptr) this->impl->backdrop = windows;
}

void SlideStage::clear() {
	if (this->impl == nullptr) return;
	auto& impl = *this->impl;
	impl.wallpaper->setBusy(false);
	if (impl.desktops.empty() && impl.entries.empty()) return;
	impl.base->RemoveAllVisuals();
	for (auto& [key, entry]: impl.entries) Impl::release(entry);
	impl.entries.clear();
	impl.desktops.clear();
	impl.device->Commit();
}

} // namespace qs::windows
