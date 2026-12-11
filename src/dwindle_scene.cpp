#include "dwindle_scene.hpp"

#include "drag_stage.hpp"
#include "hypr_animation_styles.hpp"
#include "elevated_helper/client.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <d3d11.h>
#include <dcomp.h>
#include <dcompanimation.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <qimage.h>
#include <qloggingcategory.h>
#include <qset.h>
#include <qcoreapplication.h>
#include <qtimer.h>

#include "dwindle_scene_geometry.hpp"
#include "focus_shadow.hpp"
#include "blur_layer.hpp"
#include "blur_sources.hpp"
#include "blurred_wallpaper.hpp"
#include "hypr_blur.hpp"
#include "hypr_options.hpp"
#include "inactive_dim.hpp"
#include "key_input.hpp"
#include "leave_watch.hpp"
#include "live_capture.hpp"
#include "panel_stack.hpp"
#include "scratchpad.hpp"
#include "thumbnail_alpha.hpp"
#include "tiling.hpp"
#include "util.hpp"
#include "window_decorations.hpp"
#include "window_motion.hpp"
#include "window_tracker.hpp"

namespace qs::windows {

namespace {

using Microsoft::WRL::ComPtr;

Q_LOGGING_CATEGORY(logDwindleScene, "quickshell.windows.dwindle.scene", QtWarningMsg);

constexpr double SwitchFadeSeconds = 0.3;
constexpr double CloseFrameLifetime = 1.0;
constexpr double CloseSourceHold = 0.16;
constexpr double CachedCloseLifetime = 4.0;
constexpr qint64 CloseCacheBudget = 32 * 1024 * 1024;
constexpr auto SettleMs = 55;
constexpr double JoinGrace = 0.12;
constexpr double CoverHold = 0.7;
constexpr int ReleaseRetries = 12;
constexpr int ArrivalRetries = 90;
constexpr double OcclusionMoveGrace = 0.05;
constexpr double OcclusionStageLimit = 0.33;

bool& sceneDuringDrag() {
	static auto during = false;
	return during;
}

std::function<bool(HWND)>& occlusionStager() {
	static auto* stage = new std::function<bool(HWND)>();
	return *stage;
}

std::function<void(const QList<HWND>&)>& releaser() {
	static auto* release = new std::function<void(const QList<HWND>&)>();
	return *release;
}

std::function<void(HMONITOR)>& hiddenCallback() {
	static auto* callback = new std::function<void(HMONITOR)>();
	return *callback;
}

std::function<void(HMONITOR)>& placementOpener() {
	static auto* callback = new std::function<void(HMONITOR)>();
	return *callback;
}

std::map<HWND, std::shared_ptr<LiveCapture>>& handedPictures() {
	static auto* pictures = new std::map<HWND, std::shared_ptr<LiveCapture>>();
	return *pictures;
}

// A picture no scene has asked for by now is not wanted.
constexpr int HandedPictureMs = 500;

// How long a window may wait for its first captured picture before it is placed anyway.
constexpr qint64 FirstPictureWaitMs = 80;
// How long a new window may take to draw itself before its opening animation starts without a picture.
constexpr qint64 OpeningWaitMs = 800;
// How long a new window that only paints one opaque colour may go on to draw something over it.
constexpr qint64 BlankWaitMs = 150;
// How long a new window may take to reach its tile's size before its own size is taken as final.
constexpr qint64 OpeningSizeWaitMs = 200;
// A new window whose picture is only painted in part may take this long to paint the rest.
constexpr qint64 HalfPaintedWaitMs = 1500;
// The corner is taken further in: windows have theirs rounded.
constexpr LONG CornerInset = 24;
// How long a window that grows waits for a first picture of itself, whose last pixels fill what its box gains.
constexpr qint64 GrowthWaitMs = 100;
// The scene ticks every 9 ms; past this one tick took the time of two or more.
constexpr qint64 LateTickMs = 25;
constexpr auto OverlayClass = L"Quickshell.DwindleComposition";
constexpr auto FloorClass = L"Riceport.SceneFloor";
constexpr WORD SharedThumbnailOrdinal = 147;
constexpr DWORD SharedThumbnailKind = 2;
constexpr DWORD CompositionThumbnail = 0x04000000;

using CreateThumbnailVisual = HRESULT(WINAPI*)(
    HWND, HWND, DWORD, DWM_THUMBNAIL_PROPERTIES*, void*, void**, HTHUMBNAIL*
);

HRESULT createThumbnail(
    HWND host,
    HWND source,
    IDCompositionDesktopDevice* device,
    DWM_THUMBNAIL_PROPERTIES* properties,
    IDCompositionVisual** visual,
    HTHUMBNAIL* thumbnail
) {
	static auto create = reinterpret_cast<CreateThumbnailVisual>(
	    GetProcAddress(GetModuleHandleW(L"dwmapi.dll"), MAKEINTRESOURCEA(SharedThumbnailOrdinal))
	);
	if (create == nullptr) return E_NOTIMPL;
	__try {
		return create(host, source, SharedThumbnailKind, properties, device,
		              reinterpret_cast<void**>(visual), thumbnail);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return E_FAIL;
	}
}

bool succeeded(HRESULT result, const char* operation) {
	if (SUCCEEDED(result)) return true;
	qCDebug(logDwindleScene) << operation << Qt::hex << result;
	return false;
}

QRect frame(HWND window) {
	RECT r {};
	if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))))
		return {};
	return {r.left, r.top, r.right - r.left, r.bottom - r.top};
}

bool cloaked(HWND window) {
	DWORD value = 0;
	return SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &value, sizeof(value)))
	    && value != 0;
}

QRect sceneViewport(HMONITOR monitor, const QRect& work) {
	MONITORINFO info {};
	info.cbSize = sizeof(info);
	if (!GetMonitorInfoW(monitor, &info)) return work;
	const auto& bounds = info.rcMonitor;
	const QRect viewport(bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top);
	return viewport.contains(work) ? viewport : work;
}

float windowRadius(HWND hwnd) {
	auto region = CreateRectRgn(0, 0, 0, 0);
	if (region != nullptr) {
		RECT box {};
		const auto shaped = GetWindowRgn(hwnd, region) == COMPLEXREGION
		                 && GetRgnBox(region, &box) != ERROR;
		int inset = 0;
		if (shaped) {
			const auto limit = std::min(64L, (box.right - box.left) / 2);
			while (inset < limit && !PtInRegion(region, box.left + inset, box.top)) ++inset;
		}
		DeleteObject(region);
		if (inset > 0) return static_cast<float>(inset);
	}
	DWM_WINDOW_CORNER_PREFERENCE preference = DWMWCP_DEFAULT;
	DwmGetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &preference, sizeof(preference));
	if (preference == DWMWCP_DONOTROUND) return 0;
	const auto smallCorner = preference == DWMWCP_ROUNDSMALL;
	const auto dpi = GetDpiForWindow(hwnd);
	const auto scale = dpi == 0 ? 1.0f : dpi / 96.0f;
	const auto override = DecorationManager::instance()->cornerRadiusOverride();
	if (override > 0) return override * scale * (smallCorner ? 0.5f : 1.0f);

	bool configured = false;
	const auto radius = qEnvironmentVariableIntValue(
	    smallCorner ? "II_DWINDLE_SMALL_CORNER_RADIUS" : "II_DWINDLE_CORNER_RADIUS", &configured
	);
	const auto dip = configured && radius >= 0 && radius <= 64 ? radius : (smallCorner ? 4 : 8);
	return dip * scale;
}

QImage captureWorkspace(const QRect& work, HWND window = nullptr) {
	if (qint64(work.width()) * work.height() > 3840LL * 2160) return {};
	auto* screen = GetDC(nullptr);
	if (screen == nullptr) return {};
	auto* memory = CreateCompatibleDC(screen);
	BITMAPINFO info {};
	info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	info.bmiHeader.biWidth = work.width();
	info.bmiHeader.biHeight = -work.height();
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	void* pixels = nullptr;
	auto* bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
	QImage image;
	if (memory != nullptr && bitmap != nullptr) {
		auto* previous = SelectObject(memory, bitmap);
		const auto copied = previous != nullptr
		                 && (window != nullptr
		                         ? PrintWindow(window, memory, PW_RENDERFULLCONTENT)
		                         : BitBlt(memory, 0, 0, work.width(), work.height(), screen,
		                                  work.x(), work.y(), SRCCOPY));
		if (copied) {
			GdiFlush();
			image = QImage(static_cast<uchar*>(pixels), work.width(), work.height(), QImage::Format_RGB32)
			            .copy();
		}
		if (previous != nullptr) SelectObject(memory, previous);
	}
	if (bitmap != nullptr) DeleteObject(bitmap);
	if (memory != nullptr) DeleteDC(memory);
	ReleaseDC(nullptr, screen);
	return image;
}

std::atomic_bool& closeCaptureBusy() {
	static auto* busy = new std::atomic_bool(false);
	return *busy;
}

QImage captureWindowPixels(HWND window, const QRect& raw, const QRect& visible) {
	auto image = captureWorkspace(raw, window);
	if (image.isNull()) return {};

	image = image.copy(visible.translated(-raw.topLeft()));
	const auto sample = [&image](int x, int y) {
		return image.pixel(image.width() * x / 8, image.height() * y / 8) & 0xffffff;
	};
	if (sample(4, 4) == 0 && sample(2, 2) == 0 && sample(6, 2) == 0
	    && sample(2, 6) == 0 && sample(6, 6) == 0)
		return {};
	return image;
}

template<typename Work>
bool startCloseCapture(Work work) {
	if (closeCaptureBusy().exchange(true)) return false;
	try {
		std::thread([work = std::move(work)]() mutable {
			work();
			closeCaptureBusy().store(false);
		}).detach();
	} catch (const std::system_error&) {
		closeCaptureBusy().store(false);
		return false;
	}
	return true;
}

QImage captureWindowForClose(HWND window, const QSize& expectedSize) {
	DWORD affinity = 0;
	if (IsHungAppWindow(window) || (GetWindowDisplayAffinity(window, &affinity) && affinity != WDA_NONE))
		return {};

	RECT rect {};
	const auto visible = frame(window);
	if (visible.size() != expectedSize || !GetWindowRect(window, &rect)) return {};
	const QRect raw(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top);
	if (!raw.contains(visible)) return {};

	std::promise<QImage> result;
	auto future = result.get_future();
	if (!startCloseCapture([window, raw, visible, result = std::move(result)]() mutable {
		    result.set_value(captureWindowPixels(window, raw, visible));
	    })) return {};

	if (future.wait_for(std::chrono::milliseconds(25)) != std::future_status::ready) return {};
	return future.get();
}

bool clickThroughOverlay(HWND window) {
	const auto style = GetWindowLongPtrW(window, GWL_EXSTYLE);
	return (style & WS_EX_TRANSPARENT) != 0 && (style & WS_EX_LAYERED) != 0;
}

bool isUncovered(HWND window, const QRect& bounds, HWND host, bool overlaysCount = true) {
	DWORD affinity = 0;
	if (GetWindowDisplayAffinity(window, &affinity) && affinity != WDA_NONE) return false;
	for (auto* above = GetWindow(window, GW_HWNDPREV); above != nullptr; above = GetWindow(above, GW_HWNDPREV)) {
		if (!overlaysCount && clickThroughOverlay(above)) continue;
		if (above != host && IsWindowVisible(above) && !IsIconic(above)
		    && !cloaked(above) && frame(above).intersects(bounds))
			return false;
	}
	return true;
}

bool diagnosticsEnabled() {
	static const auto enabled = qEnvironmentVariableIntValue("II_DWINDLE_DIAGNOSTICS") == 1;
	return enabled;
}

qint64 counter() {
	LARGE_INTEGER value {};
	QueryPerformanceCounter(&value);
	return value.QuadPart;
}

qint64 frequency() {
	static const auto value = [] {
		LARGE_INTEGER result {};
		QueryPerformanceFrequency(&result);
		return result.QuadPart;
	}();
	return value;
}

LRESULT CALLBACK overlayProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	switch (message) {
	case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
		case WM_NCHITTEST: return HTTRANSPARENT;
	default: return DefWindowProcW(hwnd, message, wParam, lParam);
	}
}

HWND createHost(const QRect& r) {
	auto* module = GetModuleHandleW(nullptr);
	static const bool registered = [module] {
		WNDCLASSW windowClass {};
		windowClass.hInstance = module;
		windowClass.lpfnWndProc = overlayProc;
		windowClass.lpszClassName = OverlayClass;
		return RegisterClassW(&windowClass) != 0;
	}();
	if (!registered) return nullptr;
	auto* window = CreateWindowExW(
	    WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
	    OverlayClass, L"", WS_POPUP, r.x(), r.y(), r.width(), r.height(),
	    nullptr, nullptr, module, nullptr
	);
	BOOL disable = TRUE;
	if (window != nullptr)
		DwmSetWindowAttribute(window, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));
	return window;
}

// A plain black window right under the scene. The scene paints everything it covers, but DWM cannot know that: without
// something opaque there it goes on drawing the whole desktop behind in every frame of the animation.
HWND createFloor() {
	auto* module = GetModuleHandleW(nullptr);
	static const bool registered = [module] {
		WNDCLASSW windowClass {};
		windowClass.hInstance = module;
		windowClass.lpfnWndProc = overlayProc;
		windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
		windowClass.lpszClassName = FloorClass;
		return RegisterClassW(&windowClass) != 0;
	}();
	if (!registered) return nullptr;
	auto* window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, FloorClass, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, module, nullptr);
	BOOL disable = TRUE;
	if (window != nullptr) DwmSetWindowAttribute(window, DWMWA_TRANSITIONS_FORCEDISABLED, &disable, sizeof(disable));
	return window;
}

struct Thumbnail {
	ComPtr<IDCompositionVisual> visual;
	HTHUMBNAIL handle = nullptr;
	QRect sourceCrop;
	QRect sourceRect;
	QPoint contentOffset;
	BYTE alpha = 255;

	~Thumbnail() {
		if (this->handle != nullptr) DwmUnregisterThumbnail(this->handle);
	}
};

struct Shade {
	ComPtr<IDCompositionVisual> visual;
	ComPtr<IDCompositionEffectGroup> effect;
	DimLevel level;
	bool muted = false;
	float baked = 0.0f;
};

struct AnimatedFrame {
	QRectF from;
	QRect target;
	qint64 start = 0;
	qint64 popStart = 0;
	// The timing of this move: windowsMove, or windowsIn until the window has finished opening.
	dwindle::Timing motion = dwindle::animations().move;
	qint64 opensUntil = 0;

	[[nodiscard]] QRectF at(qint64 now) const {
		if (this->motion.seconds <= 0) return this->target;
		auto elapsed = static_cast<double>(now - this->start) / frequency();
		return dwindle::interpolate(this->from, this->target, std::clamp(elapsed / this->motion.seconds, 0.0, 1.0), this->motion.curve);
	}

	[[nodiscard]] QRectF shownAt(qint64 now) const {
		auto bounds = this->at(now);
		if (this->popStart == 0) return bounds;
		const auto elapsed = static_cast<double>(now - this->popStart) / frequency();
		const auto& pop = dwindle::animations();
		const auto eased = dwindle::ease(elapsed / pop.popIn.seconds, pop.popIn.curve);
		const auto scaleX = pop.popInScaleX + (1.0 - pop.popInScaleX) * eased;
		const auto scaleY = pop.popInScaleY + (1.0 - pop.popInScaleY) * eased;
		const auto center = bounds.center();
		bounds.setSize(QSizeF(bounds.width() * scaleX, bounds.height() * scaleY));
		bounds.moveCenter(center);
		return bounds;
	}
};

struct DragTile {
	HWND window;
	AnimatedFrame frame;
	int order;
};

struct DragScene {
	QRect work;
	QList<DragTile> tiles;
};

struct DragScenes {
	std::mutex mutex;
	std::map<HWND, DragScene> byHost;
};

DragScenes& dragScenes() {
	static DragScenes scenes;
	return scenes;
}

// The last pixels of a picture repeated past its right and bottom edges, inside the picture's own visual.
struct Edges {
	std::vector<ComPtr<IDCompositionVisual>> strips;
	ComPtr<IDCompositionSurface> surface;
	SIZE size {};
	bool wider = false;
	bool taller = false;
	// What of the picture they are made from, when it could be read.
	LiveCapture::Borders borders;
	IDCompositionSurface* from = nullptr;
	int made = 0;
};

// A copy of a tile lower in the scene, shown inside a blurred tile's backdrop so the blur takes in
// the windows behind it, not only the wallpaper. It is moved with the same animations as the tile.
struct Mirror {
	HWND window = nullptr;
	Thumbnail source;
	ComPtr<IDCompositionVisual> container;
	ComPtr<IDCompositionRectangleClip> clip;
	// Follows its window's tile fade, so the blur loses the window as the window itself fades out.
	ComPtr<IDCompositionEffectGroup> fade;
	// The picture its window's tile is stretching, in place of the live copy: that one shows the real window,
	// already as big as it will end, and the blur would not match what is seen around it.
	ComPtr<IDCompositionVisual> picture;
	ComPtr<IDCompositionSurface> pictureSurface;
	ComPtr<IDCompositionScaleTransform> pictureScale;
	ComPtr<IDCompositionEffectGroup> pictureFade;
	float pictureAlpha = -1.0f;
	SIZE pictureSize {};
	QRectF pictureFrom;
	QRect pictureTarget;
	qint64 pictureStart = -1;
	bool picturing = false;
};

struct Tile: AnimatedFrame {
	// A bigger place it will go to as soon as there is a picture of it to repeat the last pixels of: until then it
	// goes on where it was going. As in Hyprland, it does not wait for its app to paint the new size.
	struct Growth {
		QRect target;
		std::optional<float> cornerRadius;
		qint64 since = 0;
	};
	std::optional<Growth> growth;
	[[nodiscard]] QRect goal() const { return this->growth.has_value() ? this->growth->target : this->target; }
	Thumbnail source;
	Thumbnail blurSource;
	// What lies behind the window, blurred. It and the window (`body`) fade each on its own, one over the other, as
	// Hyprland draws them: faded as one, half of a window half open would be the wallpaper with no blur at all.
	ComPtr<IDCompositionVisual> blurVisual;
	// The live blur in `blurVisual`, with the copies of the windows below. Null while the blur is only a picture of
	// the wallpaper, as Hyprland has it under tiled windows.
	ComPtr<IDCompositionVisual> liveBlur;
	ComPtr<IDCompositionGaussianBlurEffect> blurEffect;
	ComPtr<IDCompositionVisual> blurPicture;
	std::vector<std::unique_ptr<Mirror>> mirrors;
	Shade shade;
	ComPtr<IDCompositionVisual> container;
	ComPtr<IDCompositionVisual> body;
	ComPtr<IDCompositionRectangleClip> clip;
	ComPtr<IDCompositionVisual> liveFrame;
	ComPtr<IDCompositionVisual> livePixels;
	ComPtr<IDCompositionRectangleClip> liveClip;
	QSize liveSize;
	QPoint liveOffset;
	ComPtr<IDCompositionScaleTransform> liveScale;
	ComPtr<IDCompositionVisual> placeholder;
	ComPtr<IDCompositionVisual> closeSource;
	qint64 closeSourceUntil = 0;
	ComPtr<IDCompositionVisual> hiddenSource;
	// The window's own pictures while it animates, each scaled by the size it came with.
	std::shared_ptr<LiveCapture> capture;
	// The real window keeps its old frame until the capture's first picture, which is then a whole one.
	bool holdsPlacement = false;
	qint64 captureStarted = 0;
	// A new window, out of sight until its first whole picture; then its opening animation starts.
	bool opening = false;
	QRect openingTarget;
	qint64 openingSizedSince = 0;
	LiveCapture::Look capturedLook = LiveCapture::Look::Empty;
	ComPtr<IDCompositionVisual> captured;
	// Holds the picture: `captured` scales and fades it together with its repeated edges.
	ComPtr<IDCompositionVisual> capturedPixels;
	ComPtr<IDCompositionSurface> capturedSurface;
	SIZE capturedSize {};
	ComPtr<IDCompositionScaleTransform> capturedScale;
	Edges capturedPast;
	// The capture comes without the window's layered opacity, so the copy applies it.
	ComPtr<IDCompositionEffectGroup> capturedFade;
	float capturedAlpha = -1.0f;
	// The edges of the last picture shown; a resized window can arrive with its old content and a hole.
	int capturedEdges[5] {-1, -1, -1, -1, -1};
	qint64 capturedRefusedSince = 0;
	ComPtr<IDCompositionVisual> retained;
	ComPtr<IDCompositionScaleTransform> retainedScale;
	QSize retainedSize;
	float retainedLevel = 0.0f;
	float radius = 0;
	float radiusFrom = 0;
	[[nodiscard]] float radiusAt(qint64 now) const {
		if (this->motion.seconds <= 0) return this->radius;
		const auto progress = static_cast<double>(now - this->start) / (this->motion.seconds * frequency());
		return std::lerp(this->radiusFrom, this->radius, static_cast<float>(dwindle::ease(progress, this->motion.curve)));
	}
	IDCompositionVisual* visibleContent = nullptr;
	bool fadingIn = false;
	qint64 fadeStart = 0;
	// A window that is gone, on its way out. It leaves as it was last seen: in a box of `leavingSize`, with its
	// content scaled by `leavingScale`.
	bool leaving = false;
	QSizeF leavingSize;
	QSizeF leavingScale {1, 1};
	bool closingReflow = false;
	DwindleFullscreen fullscreen = DwindleFullscreen::None;
	// Behind a fullscreen window there is nothing to see, as Wayland has it: black, however translucent it is.
	ComPtr<IDCompositionVisual> black;
	ComPtr<IDCompositionEffectGroup> blackFade;
	float blackTarget = 0.0f;
	bool floating = false;
	int order = 0;
	bool waitingForSize = false;
	ComPtr<IDCompositionScaleTransform> pop;
	ComPtr<IDCompositionEffectGroup> fade;
	float opacityFrom = 1.0f;
	float opacityTarget = 1.0f;
	qint64 opacityStart = 0;

	[[nodiscard]] float opacityAt(qint64 now) const {
		if (this->opacityStart == 0) return this->opacityTarget;
		const auto elapsed = static_cast<double>(now - this->opacityStart) / (SwitchFadeSeconds * frequency());
		return std::lerp(this->opacityFrom, this->opacityTarget,
		                 static_cast<float>(dwindle::ease(elapsed, dwindle::Curve {})));
	}

	ComPtr<IDCompositionVisual> diagnosticMarker;
	qint64 occlusionRequested = 0;
	int diagnosticState = -1;
	QSize diagnosticSize;
	QPoint diagnosticOffset;
};

struct FloatingCopy {
	// Its real window is above the scene (a window held by Super+drag): the copy stays invisible,
	// or the real window's own blur would show its copy behind it.
	bool underReal = false;
	Thumbnail source;
	ComPtr<IDCompositionVisual> container;
	ComPtr<IDCompositionRectangleClip> clip;
	ComPtr<IDCompositionEffectGroup> fade;
	Shade shade;
	QRect shown;
	float opacityFrom = 1.0f;
	float opacityTarget = 1.0f;
	qint64 opacityStart = 0;

	[[nodiscard]] float opacityAt(qint64 now) const {
		if (this->opacityStart == 0) return this->opacityTarget;
		const auto elapsed = static_cast<double>(now - this->opacityStart) / (SwitchFadeSeconds * frequency());
		return std::lerp(this->opacityFrom, this->opacityTarget,
		                 static_cast<float>(dwindle::ease(elapsed, dwindle::Curve {})));
	}
};

struct Underlay {
	// The blurred wallpaper the window shows at rest, drawn under the still copy.
	Thumbnail blurSource;
	ComPtr<IDCompositionVisual> blurContainer;
	ComPtr<IDCompositionRectangleClip> blurClip;
	ComPtr<IDCompositionVisual> blurVisual;
	ComPtr<IDCompositionGaussianBlurEffect> blurEffect;
	Thumbnail source;
	QRect shown;
	QRect crop;
	Shade shade;
	ComPtr<IDCompositionVisual> frame;
	ComPtr<IDCompositionRectangleClip> clip;
};

struct CloseFrame {
	QImage pixels;
	QRect bounds;
	float radius;
	qint64 captured;
	float opacity = 1.0f;
	// The window's own picture, with its transparency: the scene's copy of it, or the one kept from before.
	ComPtr<IDCompositionSurface> surface;
	ComPtr<ID3D11Texture2D> texture;
	SIZE size {};
	float alpha = 1.0f;
	bool blurred = false;
	LiveCapture::Borders borders;
	// Still opening when it went, with its content scaled to its box.
	bool opening = false;
	bool floating = false;
	[[nodiscard]] bool ready(HWND hwnd) const { return !IsWindowVisible(hwnd); }
};

struct CachedCloseFrame {
	DWORD pid;
	CloseFrame frame;
};

constexpr std::size_t MaxHiddenFrames = 6;
std::vector<std::pair<HWND, CachedCloseFrame>> gHiddenFrames; // NOLINT

DWORD processOf(HWND window) {
	DWORD pid = 0;
	GetWindowThreadProcessId(window, &pid);
	return pid;
}

void rememberHiddenFrame(HWND window, const CloseFrame& frame) {
	std::erase_if(gHiddenFrames, [window](const auto& entry) { return entry.first == window || !IsWindow(entry.first); });
	if (frame.pixels.isNull()) return;
	if (gHiddenFrames.size() >= MaxHiddenFrames) gHiddenFrames.erase(gHiddenFrames.begin());
	gHiddenFrames.emplace_back(window, CachedCloseFrame {processOf(window), frame});
}

std::optional<CloseFrame> takeHiddenFrame(HWND window) {
	auto found = std::ranges::find_if(gHiddenFrames, [window](const auto& entry) { return entry.first == window; });
	if (found == gHiddenFrames.end()) return std::nullopt;
	auto entry = std::move(found->second);
	gHiddenFrames.erase(found);
	if (entry.pid != processOf(window)) return std::nullopt;
	return std::move(entry.frame);
}

struct CloseCache {
	std::mutex mutex;
	std::map<HWND, CachedCloseFrame> frames;
	qint64 bytes = 0;
	quint64 generation = 0;
};

CloseCache& closeCache() {
	static auto* cache = new CloseCache;
	return *cache;
}

void forgetCachedFrame(CloseCache& cache, std::map<HWND, CachedCloseFrame>::iterator it) {
	cache.bytes -= it->second.frame.pixels.sizeInBytes();
	cache.frames.erase(it);
}

// The last picture of each window on show, so that one that is suddenly gone can still be seen closing.
struct KeptPicture {
	std::shared_ptr<LiveCapture> capture;
	qint64 captureStarted = 0;
	ComPtr<ID3D11Texture2D> texture;
	SIZE size {};
	QSize bounds;
	DWORD pid = 0;
	float radius = 0.0f;
	float alpha = 1.0f;
	bool blurred = false;
	qint64 wanted = 0;
};

std::map<HWND, KeptPicture>& keptPictures() {
	static auto* pictures = new std::map<HWND, KeptPicture>();
	return *pictures;
}

// One capture per window, read by every scene that moves it and by the picture kept for its closing. It lives on a
// while after the last of them lets it go, for the next animation: setting a capture up is what costs, twice the
// copies of the whole system for three windows twice a second, while one that goes on costs nothing as long as its
// window does not draw (measured on 11-dic-2026, `research/pruebas/desenfoque-barato/copias.cpp`).
struct SharedCapture {
	std::shared_ptr<LiveCapture> keeper;
	DWORD pid = 0;
	qint64 used = 0;
};

std::map<HWND, SharedCapture>& sharedCaptures() {
	static auto* captures = new std::map<HWND, SharedCapture>();
	return *captures;
}

constexpr qint64 SharedCaptureMs = 3000;

SharedCapture* sharedCaptureOf(HWND window) {
	auto& captures = sharedCaptures();
	const auto found = captures.find(window);
	if (found == captures.end()) return nullptr;
	if (found->second.pid == processOf(window) && !found->second.keeper->failed()) return &found->second;
	captures.erase(found);
	return nullptr;
}

// A reader of the window's capture, set up now unless there is one already. Null when it cannot be read.
std::shared_ptr<LiveCapture> shareCapture(HWND window) {
	auto* shared = sharedCaptureOf(window);
	if (shared == nullptr) {
		auto keeper = DwindleScene::watchPicture(window);
		if (keeper == nullptr) return nullptr;
		shared = &sharedCaptures().insert_or_assign(window, SharedCapture {.keeper = std::move(keeper), .pid = processOf(window)}).first->second;
		qCDebug(logDwindleScene) << "Capture of" << window << "set up";
	}
	shared->used = counter();
	return shared->keeper->share();
}

// A capture made for something else goes on as the window's shared one, unless it has one already.
void adoptCapture(HWND window, const LiveCapture& capture) {
	if (capture.failed() || sharedCaptureOf(window) != nullptr) return;
	sharedCaptures().insert_or_assign(window, SharedCapture {.keeper = capture.share(), .pid = processOf(window), .used = counter()});
}

bool blursBehind(HWND window) {
	// Windows whose blur another layer draws at rest (special windows over their xray patch) count too.
	return GetPropW(window, L"qs.blur") != nullptr || HyprBlur::instance()->drawnElsewhere(window);
}

struct ClosingTile {
	std::unique_ptr<Tile> tile;
	QRect bounds;
	qint64 end;
};

struct Graphics {
	ComPtr<IDXGIDevice> dxgi;
	ComPtr<ID3D11DeviceContext> context;

	Graphics() {
		ComPtr<ID3D11Device> device;
		if (succeeded(D3D11CreateDevice(
		        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		        nullptr, 0, D3D11_SDK_VERSION, device.GetAddressOf(), nullptr, this->context.GetAddressOf()
		    ), "D3D11CreateDevice"))
			succeeded(device.As(&this->dxgi), "IDXGIDevice");
	}
};

Graphics& graphics() {
	static Graphics shared;
	return shared;
}

class Scene {
public:
	explicit Scene(const QRect& work, HWND dim, HMONITOR monitor): work(work), dim(dim), monitor(monitor) {
		this->idle.setSingleShot(true);
		QObject::connect(&this->idle, &QTimer::timeout, &this->idle, [this] { this->settle(); });
		this->closeExpiry.setSingleShot(true);
		QObject::connect(&this->closeExpiry, &QTimer::timeout, &this->closeExpiry, [this] {
			this->closeFrames.clear();
		});
		this->sample.setTimerType(Qt::PreciseTimer);
		this->sample.setInterval(9);
		QObject::connect(&this->sample, &QTimer::timeout, &this->sample, [this] { this->refresh(); });
	}

	~Scene() { this->hide(); }

	bool show(QList<DwindleTile> plan, const QRect& layoutWork, HWND focused, bool instant = false);
	void snapshotClose(HWND window);
	void holdCloseSource(HWND window);
	void acceptCachedClose(HWND window, CloseFrame frame);
	[[nodiscard]] bool hasClosingTile() const;
	void hold();
	void hide();
	void stopTimers() {
		this->idle.stop();
		this->sample.stop();
		this->closeExpiry.stop();
	}
	[[nodiscard]] bool visible() const { return this->host != nullptr; }
	[[nodiscard]] bool ownsPlacement() const {
		return this->visible() && !this->released && !this->finishing;
	}
	[[nodiscard]] bool matches(const QList<DwindleTile>& plan) const;
	[[nodiscard]] bool shows(HWND window) const { return this->visible() && this->tiles.contains(window); }
	[[nodiscard]] bool waitsForPicture(HWND window) const {
		if (!this->ownsPlacement()) return false;
		const auto found = this->tiles.find(window);
		if (found == this->tiles.end() || found->second->opening) return false;
		return found->second->holdsPlacement || this->awaitingPictures;
	}
	[[nodiscard]] bool lacksPicture(HWND window) const {
		if (!this->ownsPlacement()) return false;
		const auto found = this->tiles.find(window);
		return found != this->tiles.end() && found->second->capture != nullptr && !found->second->capture->failed()
		    && found->second->captured == nullptr;
	}
	[[nodiscard]] bool showsPicture(HWND window) const {
		if (!this->ownsPlacement() || !IsWindowVisible(this->host)) return false;
		const auto found = this->tiles.find(window);
		return found != this->tiles.end() && found->second->captured != nullptr
		    && found->second->visibleContent == found->second->captured.Get();
	}
	[[nodiscard]] bool picturesOpening(HWND window) const {
		if (!this->ownsPlacement()) return false;
		const auto found = this->tiles.find(window);
		return found != this->tiles.end() && found->second->opening;
	}
	[[nodiscard]] bool hasOpenings() const {
		return this->visible() && std::ranges::any_of(this->tiles, [](const auto& entry) { return entry.second->opening; });
	}
	[[nodiscard]] QRect frameForDrag(HWND window) const;
	[[nodiscard]] HWND hostWindow() const { return this->host; }
	[[nodiscard]] HWND focusedWindow() const { return this->focused; }
	[[nodiscard]] bool held() const { return this->focused != nullptr && this->released; }

	QRect work;
	HWND dim = nullptr;
	HMONITOR monitor = nullptr;

private:
	QRect visibleWork;
	bool prepare(const QList<DwindleTile>& plan);
	bool addShade(Shade& shade, HWND window, IDCompositionVisual* parent);
	bool syncShade(Shade& shade, HWND window);
	static bool syncAlpha(Thumbnail& thumb, HWND window);
	bool paintShade(Shade& shade);
	void muteUnderlay(bool mute);
	bool addUnderlay(const QList<DwindleTile>& plan);
	void addUnderlayBlur(Underlay& under, HWND window, const QRect& visible, float radius);
	[[nodiscard]] QList<HWND> floatingWindows(HWND cover) const;
	void copyFloating(qint64 now, HWND cover, bool uncovering);
	bool followFloating(HWND window, FloatingCopy& copy);
	[[nodiscard]] bool aboveHost(HWND window) const;
	bool hideFloatsUnderReal(qint64 now);
	void dropFloating();
	[[nodiscard]] bool staysAbove(HWND hwnd) const;
	bool fadePanels(bool fullscreen, qint64 now, bool instant = false);
	void dropPanels();
	void publishDragScene() const;
	bool makeTileColor();
	bool addDiagnosticMarker(Tile& tile);
	void inspectParticipants(qint64 now);
	ComPtr<IDCompositionSurface> upload(const QImage& image);
	bool addTile(Tile& tile, const DwindleTile& placement, const QImage& before);
	bool awaitSize(Tile& tile);
	bool setTileContent(Tile& tile, IDCompositionVisual* content);
	bool blackVisual(ComPtr<IDCompositionVisual>& visual);
	bool blacken(Tile& tile, qint64 now, bool instant);
	bool attachPlaceholder(Tile& tile);
	bool attachCloseContent(Tile& tile, const CloseFrame& close);
	void retain(Tile& tile, const DwindleTile& placement, const QImage& before, bool dimmed);
	bool retainedVisible(Tile& tile, bool visible);
	bool resizeLiveClip(Tile& tile);
	bool alignLiveReflow(Tile& tile);
	bool stretchLive(Tile& tile);
	bool stretchRetained(Tile& tile);
	void startCapture(Tile& tile, HWND window);
	bool takeCapture(Tile& tile, HWND window);
	bool attachCaptured(Tile& tile);
	bool seedCapture(Tile& tile, HWND window);
	static bool syncCapturedAlpha(Tile& tile, HWND window);
	bool stretchCaptured(Tile& tile);
	// How much the content is scaled at each end of the tile's animation.
	struct ContentScale {
		float fromX = 1.0f;
		float toX = 1.0f;
		float fromY = 1.0f;
		float toY = 1.0f;
		// A picture bigger than the box is cut, not shrunk.
		bool neverDown = false;
	};
	// Hyprland's render:expand_undersized_textures: a picture smaller than its box goes on past its edges; with it
	// off, it is stretched to the box.
	[[nodiscard]] static bool expandsEdges() { return hypr::optionValue(QStringLiteral("render:expand_undersized_textures")).toBool(); }
	bool animateScale(float from, float to, bool neverDown, const Tile& tile, auto setter);
	[[nodiscard]] static ContentScale contentScale(const Tile& tile, double width, double height);
	bool scaleContent(IDCompositionVisual* content, ComPtr<IDCompositionScaleTransform>& scale, const Tile& tile, double width, double height);
	bool extendEdges(Tile& tile);
	[[nodiscard]] static QSizeF boxOf(const Tile& tile);
	bool startGrowths(qint64 now);
	void openPlacements(qint64 now, bool all);
	[[nodiscard]] static bool openingReady(Tile& tile, HWND window, qint64 now);
	bool waitForPictures(const QList<DwindleTile>& plan, qint64 now, bool fresh);
	void retainMoving(Tile& tile, HWND window, const QRect& target, qint64 now, QImage& screen);
	bool goLiveWhenRepainted(Tile& tile, HWND window);
	bool update(Tile& tile, const QRectF& from, const QRect& target, qint64 now,
	            std::optional<float> cornerRadius);
	bool pop(Tile& tile, const QRect& target, qint64 now, bool closing, float initialOpacity);
	bool open(Tile& tile, const QRect& target, qint64 now, float initialOpacity, std::optional<float> cornerRadius);
	bool startCloseVisual(HWND window, std::unique_ptr<Tile> tile, const QRect& bounds,
	                      qint64 now, float opacity);
	void closeVisibleTile(HWND window, const Tile& tile);
	bool addClosingTiles(qint64 now);
	bool putTile(Tile& tile);
	bool raiseTile(Tile& tile);
	bool addLeavingTile(HWND window, const CloseFrame& close, qint64 now);
	bool removeFinishedClosingTiles(qint64 now);
	bool addSource(Thumbnail& thumb, HWND window, const QRect& crop = {});
	bool makeBody(Tile& tile);
	bool shareFade(Tile& tile);
	bool addBlur(Tile& tile, HWND window, bool floating);
	bool attachBlur(Tile& tile, bool live);
	bool blursLive(bool floating);
	IDCompositionSurface* wallpaperPicture();
	bool fadeLeavingBlur(Tile& tile, float from, qint64 now);
	Mirror* mirrorIn(Tile& owner, HWND window, const Tile& source, bool& created);
	bool animateMirror(Mirror& mirror, const Tile& source);
	bool fadeMirror(Mirror& mirror, const Tile& source);
	void fadeMirrors();
	void syncMirrors(Tile& tile);
	bool syncPicture(Mirror& mirror, const Tile& source);
	bool syncPictures();
	void syncLeavingMirrors();
	void pruneMirrors();
	void underlayMirror(Tile& owner, HWND window, const Underlay& under);
	bool refreshMirror(Mirror& mirror);
	bool setNativeSize(Thumbnail& thumb, HWND window);
	void refresh();
	void settle();
	bool raise();
	void layFloor();
	void liftFloor() const;
	void keepBarAbove();
	void hideFront();
	bool showFront();
	void syncHoldBlur();
	void dropHoldBlur();
	bool holdNow();
	[[nodiscard]] HWND activeTile() const;
	[[nodiscard]] HWND coveringHost() const;
	HWND raisedUnder = nullptr;
	[[nodiscard]] QList<HWND> occludingTiles() const;
	bool parkOccluders(qint64 now);
	bool animate(float from, float to, qint64 time, auto setter, double duration = dwindle::animations().move.seconds,
	             const dwindle::Curve& curve = dwindle::animations().move.curve);

	HWND host = nullptr;
	// See createFloor(). Laid once the scene is seen and lifted before it goes, so it is never seen itself.
	HWND floor = nullptr;
	HWND focused = nullptr;
	HWND hiddenFront = nullptr;
	// New windows join the scene out of sight and everything waits for their first picture.
	bool picturesOpenings = false;
	bool awaitingPictures = false;
	// How this scene kept its pace, for the record.
	qint64 sceneStarted = 0;
	qint64 lastTick = 0;
	qint64 worstTick = 0;
	int ticks = 0;
	int lateTicks = 0;
	QSet<HWND> coveredFloats;
	HWND backdropWindow = nullptr;
	QRect backdropCrop;
	HMONITOR barMonitor = nullptr;
	ComPtr<IDCompositionDesktopDevice> desktopDevice;
	ComPtr<IDCompositionDevice> device;
	ComPtr<IDCompositionTarget> target;
	ComPtr<IDCompositionVisual> root;
	ComPtr<IDCompositionSurface> tileColor;
	ComPtr<IDCompositionSurface> diagnosticColor;
	ComPtr<IDCompositionSurface> blackColor;
	// The blurred wallpaper, for the tiles of this scene. Looked for once.
	std::optional<ComPtr<IDCompositionSurface>> blurredWallpaper;
	std::unique_ptr<MovingWallpaper> movingWallpaper;
	// The same black while the scene waits under the fullscreen window, with its tile out of sight.
	ComPtr<IDCompositionVisual> holdBlack;
	ComPtr<IDCompositionVisual> handoffFrame;
	Thumbnail backdrop;
	// Held special window with xray: the blurred wallpaper, on top of the scene, right under it.
	struct HoldBlur {
		Thumbnail source;
		ComPtr<IDCompositionVisual> container;
		ComPtr<IDCompositionRectangleClip> clip;
		ComPtr<IDCompositionVisual> blur;
		ComPtr<IDCompositionGaussianBlurEffect> effect;
		HWND window = nullptr;
		QRect rect;
		float radius = 0.0f;
	};
	std::unique_ptr<HoldBlur> holdBlur;
	std::vector<std::unique_ptr<Thumbnail>> panelCopies;
	ComPtr<IDCompositionVisual> panelGroup;
	ComPtr<IDCompositionEffectGroup> panelFade;
	float panelFrom = 0.0f;
	float panelTarget = 0.0f;
	qint64 panelStart = 0;
	std::map<HWND, std::unique_ptr<Underlay>> underlay;
	std::map<HWND, std::unique_ptr<FloatingCopy>> floats;
	ComPtr<IDCompositionVisual> dimVisual;
	ComPtr<IDCompositionEffectGroup> dimFade;
	ComPtr<IDCompositionSurface> dimColor;
	std::map<HWND, std::unique_ptr<Tile>> tiles;
	int lastTileOrder = 0;
	std::map<HWND, CloseFrame> closeFrames;
	std::vector<ClosingTile> closingTiles;
	QTimer closeExpiry;
	QTimer idle;
	QTimer sample;
	int retries = 0;
	HWND stranger = nullptr;
	qint64 strangerSince = 0;
	qint64 holdUntil = 0;
	qint64 occlusionStarted = 0;
	QImage coverFrame;
	bool beforeDimmed = true;
	bool released = false;
	bool finishing = false;
	bool hurrying = false;
	void release();

public:
	void finish(bool hurry = false);
	void letGo(HWND window);
};

HWND backdropFor(const QRect& work, HWND host, HWND skip) {
	HWND found = nullptr;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (hwnd == host || hwnd == skip || !IsWindowVisible(hwnd) || cloaked(hwnd) || !frame(hwnd).contains(work)
		    || !PanelStack::instance()->isWallpaper(hwnd))
			continue;
		if (hwnd != GetShellWindow()) return hwnd;
		found = hwnd;
	}
	return found;
}

bool Scene::prepare(const QList<DwindleTile>& plan) {
	if (this->host != nullptr) return true;
	this->host = createHost(this->work);
	if (this->host == nullptr) {
		qCDebug(logDwindleScene) << "Overlay creation failed" << GetLastError();
		return false;
	}
	this->backdropWindow = backdropFor(this->work, this->host, this->dim);
	if (this->backdropWindow == nullptr) {
		qCDebug(logDwindleScene) << "No desktop background source for" << this->work;
		return false;
	}

	auto& graphics = qs::windows::graphics();
	if (graphics.dxgi == nullptr
	    || !succeeded(DCompositionCreateDevice3(graphics.dxgi.Get(),
	                                            IID_PPV_ARGS(this->desktopDevice.GetAddressOf())),
	                  "DCompositionCreateDevice3")
	    || !succeeded(this->desktopDevice.As(&this->device), "IDCompositionDevice")
	    || !succeeded(this->device->CreateTargetForHwnd(this->host, TRUE, this->target.GetAddressOf()),
	                  "CreateTargetForHwnd")
	    || !succeeded(this->device->CreateVisual(this->root.GetAddressOf()), "CreateVisual")
	    || !succeeded(this->target->SetRoot(this->root.Get()), "SetRoot")
	    || !this->makeTileColor())
		return false;

	const auto crop = this->work.translated(-frame(this->backdropWindow).topLeft());
	this->backdropCrop = crop;
	if (!this->addSource(this->backdrop, this->backdropWindow, crop)) {
		qCDebug(logDwindleScene) << "Could not attach desktop background" << crop;
		return false;
	}
	if (!succeeded(this->root->AddVisual(this->backdrop.visual.Get(), TRUE, nullptr), "Add backdrop"))
		return false;
	return this->dim == nullptr || this->addUnderlay(plan);
}

bool Scene::addUnderlay(const QList<DwindleTile>& plan) {
	D2D_MATRIX_3X2_F stretch {};
	stretch._11 = static_cast<float>(this->work.width());
	stretch._22 = static_cast<float>(this->work.height());
	const auto level = static_cast<float>(Scratchpad::instance()->dimLevel()) / 255.0f;
	if (this->dimColor == nullptr
	    || !succeeded(this->device->CreateVisual(this->dimVisual.GetAddressOf()), "Dim visual")
	    || !succeeded(this->device->CreateEffectGroup(this->dimFade.GetAddressOf()), "Dim effect")
	    || FAILED(this->dimFade->SetOpacity(level)) || FAILED(this->dimVisual->SetContent(this->dimColor.Get()))
	    || FAILED(this->dimVisual->SetTransform(stretch)) || FAILED(this->dimVisual->SetEffect(this->dimFade.Get())))
		return false;

	QList<HWND> windows;
	auto* tiling = TilingManager::active();
	auto* tracker = WindowTracker::instance();
	auto covered = false;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr && hwnd != this->backdropWindow;
	     hwnd = GetWindow(hwnd, GW_HWNDNEXT))
	{
		if (hwnd == this->dim) {
			windows.prepend(hwnd);
			continue;
		}
		if (covered || hwnd == this->host || !IsWindowVisible(hwnd) || IsIconic(hwnd) || cloaked(hwnd)) continue;
		if (Scratchpad::instance()->containsWindow(hwnd)) continue;
		if (std::ranges::any_of(plan, [hwnd](const auto& tile) { return tile.window == hwnd; })) continue;
		DWORD pid = 0;
		GetWindowThreadProcessId(hwnd, &pid);
		if (isRiceportProcess(pid)) continue;
		RECT raw {};
		if (!GetWindowRect(hwnd, &raw)) continue;
		const QRect bounds(raw.left, raw.top, raw.right - raw.left, raw.bottom - raw.top);
		if (!bounds.intersects(this->work)) continue;
		windows.prepend(hwnd);
		covered = tiling != nullptr && tiling->covers(tracker->windowFor(hwnd));
	}
	for (auto* hwnd: windows) {
		if (hwnd == this->dim) {
			if (!succeeded(this->root->AddVisual(this->dimVisual.Get(), FALSE, nullptr), "Add dim")) return false;
			continue;
		}
		RECT raw {};
		if (!GetWindowRect(hwnd, &raw)) continue;
		const QRect bounds(raw.left, raw.top, raw.right - raw.left, raw.bottom - raw.top);
		const auto shown = bounds.intersected(this->work);
		auto under = std::make_unique<Underlay>();
		if (!this->addSource(under->source, hwnd, shown.translated(-bounds.topLeft()))) continue;
		const auto visible = frame(hwnd);
		const auto radius = windowRadius(hwnd);
		this->addUnderlayBlur(*under, hwnd, visible, radius);
		if (FAILED(under->source.visual->SetOffsetX(static_cast<float>(shown.x() - this->work.x())))
		    || FAILED(under->source.visual->SetOffsetY(static_cast<float>(shown.y() - this->work.y())))
		    || FAILED(this->root->AddVisual(under->source.visual.Get(), FALSE, nullptr))
		    || FAILED(this->device->CreateVisual(under->frame.GetAddressOf()))
		    || FAILED(this->device->CreateRectangleClip(under->clip.GetAddressOf()))
		    || FAILED(under->frame->SetOffsetX(static_cast<float>(visible.x() - this->work.x())))
		    || FAILED(under->frame->SetOffsetY(static_cast<float>(visible.y() - this->work.y())))
		    || FAILED(under->clip->SetLeft(0.0f)) || FAILED(under->clip->SetTop(0.0f))
		    || FAILED(under->clip->SetRight(static_cast<float>(visible.width())))
		    || FAILED(under->clip->SetBottom(static_cast<float>(visible.height())))
		    || FAILED(under->clip->SetTopLeftRadiusX(radius)) || FAILED(under->clip->SetTopLeftRadiusY(radius))
		    || FAILED(under->clip->SetTopRightRadiusX(radius)) || FAILED(under->clip->SetTopRightRadiusY(radius))
		    || FAILED(under->clip->SetBottomLeftRadiusX(radius))
		    || FAILED(under->clip->SetBottomLeftRadiusY(radius))
		    || FAILED(under->clip->SetBottomRightRadiusX(radius))
		    || FAILED(under->clip->SetBottomRightRadiusY(radius))
		    || FAILED(under->frame->SetClip(under->clip.Get()))
		    || !this->addShade(under->shade, hwnd, under->frame.Get())
		    || FAILED(this->root->AddVisual(under->frame.Get(), FALSE, nullptr)))
			return false;
		under->shown = shown;
		under->crop = shown.translated(-bounds.topLeft());
		this->underlay.emplace(hwnd, std::move(under));
	}
	return true;
}

void Scene::addUnderlayBlur(Underlay& under, HWND window, const QRect& visible, float radius) {
	auto* tracked = WindowTracker::instance()->windowFor(window);
	const auto blurred = GetPropW(window, L"qs.blur") != nullptr || HyprBlur::wanted(tracked);
	if (!blurred || this->backdropWindow == nullptr) return;
	const auto rect = visible.translated(-this->work.topLeft());
	ComPtr<IDCompositionDevice3> device3;
	if (FAILED(this->desktopDevice.As(&device3))
	    || !this->addSource(under.blurSource, this->backdropWindow, this->backdropCrop)
	    || FAILED(this->device->CreateVisual(under.blurContainer.GetAddressOf()))
	    || FAILED(this->device->CreateRectangleClip(under.blurClip.GetAddressOf()))
	    || FAILED(under.blurClip->SetLeft(static_cast<float>(rect.left())))
	    || FAILED(under.blurClip->SetTop(static_cast<float>(rect.top())))
	    || FAILED(under.blurClip->SetRight(static_cast<float>(rect.left() + rect.width())))
	    || FAILED(under.blurClip->SetBottom(static_cast<float>(rect.top() + rect.height())))
	    || FAILED(under.blurClip->SetTopLeftRadiusX(radius)) || FAILED(under.blurClip->SetTopLeftRadiusY(radius))
	    || FAILED(under.blurClip->SetTopRightRadiusX(radius)) || FAILED(under.blurClip->SetTopRightRadiusY(radius))
	    || FAILED(under.blurClip->SetBottomLeftRadiusX(radius)) || FAILED(under.blurClip->SetBottomLeftRadiusY(radius))
	    || FAILED(under.blurClip->SetBottomRightRadiusX(radius)) || FAILED(under.blurClip->SetBottomRightRadiusY(radius))
	    || FAILED(under.blurContainer->SetClip(under.blurClip.Get()))
	    || FAILED(this->device->CreateVisual(under.blurVisual.GetAddressOf()))
	    || FAILED(under.blurVisual->AddVisual(under.blurSource.visual.Get(), FALSE, nullptr))
	    || FAILED(device3->CreateGaussianBlurEffect(under.blurEffect.GetAddressOf()))
	    || FAILED(under.blurEffect->SetStandardDeviation(12.0f))
	    || FAILED(under.blurEffect->SetBorderMode(D2D1_BORDER_MODE_HARD))
	    || FAILED(under.blurVisual->SetEffect(under.blurEffect.Get()))
	    || FAILED(under.blurContainer->AddVisual(under.blurVisual.Get(), FALSE, nullptr))
	    || FAILED(this->root->AddVisual(under.blurContainer.Get(), FALSE, nullptr)))
	{
		qCDebug(logDwindleScene) << "Blur under still" << window << "unavailable";
		under.blurContainer.Reset();
		return;
	}
	qCDebug(logDwindleScene) << "Blur under still" << window;
}

ComPtr<IDCompositionSurface> Scene::upload(const QImage& image) {
	ComPtr<IDCompositionSurface> content;
	if (image.isNull() || FAILED(this->device->CreateSurface(
	        image.width(), image.height(), DXGI_FORMAT_B8G8R8A8_UNORM,
	        DXGI_ALPHA_MODE_IGNORE, content.GetAddressOf()
	    ))) return {};
	ComPtr<IDXGISurface> surface;
	POINT offset {};
	if (!succeeded(content->BeginDraw(nullptr, IID_PPV_ARGS(surface.GetAddressOf()), &offset),
	               "BeginDraw")) return {};

	ComPtr<ID3D11Texture2D> texture;
	auto copied = succeeded(surface.As(&texture), "Workspace texture");
	if (copied) {
		const D3D11_BOX region {
		    static_cast<UINT>(offset.x), static_cast<UINT>(offset.y), 0,
		    static_cast<UINT>(offset.x + image.width()), static_cast<UINT>(offset.y + image.height()), 1,
		};
		graphics().context->UpdateSubresource(texture.Get(), 0, &region, image.constBits(),
		                                      static_cast<UINT>(image.bytesPerLine()), 0);
	}
	if (!succeeded(content->EndDraw(), "EndDraw") || !copied) return {};
	return content;
}

bool Scene::addShade(Shade& shade, HWND window, IDCompositionVisual* parent) {
	D2D_MATRIX_3X2_F stretch {};
	stretch._11 = static_cast<float>(this->work.width() + 2);
	stretch._22 = static_cast<float>(this->work.height() * 2);
	shade.level = InactiveDim::levelOf(window);
	return SUCCEEDED(this->device->CreateVisual(shade.visual.GetAddressOf()))
	    && SUCCEEDED(this->device->CreateEffectGroup(shade.effect.GetAddressOf()))
	    && InactiveDim::applyLevel(this->device.Get(), shade.effect.Get(), shade.level)
	    && SUCCEEDED(shade.visual->SetContent(this->dimColor.Get()))
	    && SUCCEEDED(shade.visual->SetTransform(stretch))
	    && SUCCEEDED(shade.visual->SetEffect(shade.effect.Get()))
	    && SUCCEEDED(parent->AddVisual(shade.visual.Get(), FALSE, nullptr));
}

bool Scene::syncShade(Shade& shade, HWND window) {
	if (shade.effect == nullptr || shade.muted) return false;
	const auto level = InactiveDim::levelOf(window);
	if (level == shade.level) return false;
	shade.level = level;
	return this->paintShade(shade);
}

bool Scene::paintShade(Shade& shade) {
	if (shade.effect == nullptr) return false;
	if (shade.muted) return SUCCEEDED(shade.effect->SetOpacity(0.0f));
	if (shade.baked <= 0.0f) return InactiveDim::applyLevel(this->device.Get(), shade.effect.Get(), shade.level);
	const auto extra = std::max(0.0f, (shade.level.to - shade.baked) / (1.0f - shade.baked));
	return SUCCEEDED(shade.effect->SetOpacity(extra));
}

void Scene::muteUnderlay(bool mute) {
	for (auto& [hwnd, under]: this->underlay) {
		if (std::exchange(under->shade.muted, mute) == mute) continue;
		this->paintShade(under->shade);
	}
}

bool Scene::makeTileColor() {
	auto black = QImage(1, 1, QImage::Format_RGB32);
	black.fill(0xff000000);
	this->dimColor = this->upload(black);
	if (this->dimColor == nullptr) return false;
	auto image = QImage(1, 1, QImage::Format_RGB32);
	image.fill(0xff202020);
	this->tileColor = this->upload(image);
	return this->tileColor != nullptr;
}

// A window that has left the screen is forgotten by the rules, whose opacity then reads as full: its copy keeps the
// one it had, which is also where Hyprland fades a closing window from.
bool Scene::syncAlpha(Thumbnail& thumb, HWND window) {
	if (thumb.handle == nullptr || !IsWindowVisible(window)) return false;
	const auto alpha = thumbnailOpacity(window, DecorationManager::opacityOf(window).now());
	if (alpha == thumb.alpha) return false;
	DWM_THUMBNAIL_PROPERTIES props {};
	props.dwFlags = DWM_TNP_OPACITY | CompositionThumbnail;
	props.opacity = alpha;
	if (FAILED(DwmUpdateThumbnailProperties(thumb.handle, &props))) return false;
	thumb.alpha = alpha;
	return true;
}

bool Scene::addSource(Thumbnail& thumb, HWND window, const QRect& crop) {
	thumb.alpha = thumbnailOpacity(window, DecorationManager::opacityOf(window).now());
	DWM_THUMBNAIL_PROPERTIES props {};
	props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_RECTDESTINATION
	             | DWM_TNP_RECTSOURCE | CompositionThumbnail;
	props.fSourceClientAreaOnly = FALSE;
	props.fVisible = TRUE;
	props.opacity = thumb.alpha;
	const auto source = crop.isEmpty() ? QRect(QPoint(), frame(window).size()) : crop;
	if (source.isEmpty() || source.x() < 0 || source.y() < 0) return false;
	props.rcSource = {source.x(), source.y(), source.x() + source.width(), source.y() + source.height()};
	props.rcDestination = {0, 0, source.width(), source.height()};
	auto result = createThumbnail(this->host, window, this->desktopDevice.Get(), &props,
	                              thumb.visual.GetAddressOf(), &thumb.handle);
	if (FAILED(result) || thumb.visual == nullptr || thumb.handle == nullptr) {
		qCDebug(logDwindleScene) << "Shared thumbnail unavailable" << source << Qt::hex << result;
		return false;
	}
	return !crop.isEmpty() || this->setNativeSize(thumb, window);
}

bool Scene::setNativeSize(Thumbnail& thumb, HWND window) {
	SIZE size {};
	if (!succeeded(DwmQueryThumbnailSourceSize(thumb.handle, &size), "DwmQueryThumbnailSourceSize")
	    || size.cx <= 0 || size.cy <= 0)
		return false;
	auto crop = QRect(0, 0, size.cx, size.cy);
	auto source = crop;
	RECT raw {};
	const auto visible = frame(window);
	thumb.contentOffset = {};
	if (!visible.isEmpty() && GetWindowRect(window, &raw)) {
		const auto inner = visible.translated(-raw.left, -raw.top);
		const auto rawSize = QSize(raw.right - raw.left, raw.bottom - raw.top);
		if (crop.size() == rawSize && crop.contains(inner)) {
			crop = inner;
		} else if (crop.size() == visible.size() && QRect(QPoint(), rawSize).contains(inner)) {
			thumb.contentOffset = -inner.topLeft();
			source = QRect(QPoint(), rawSize);
		}
	}
	if (crop == thumb.sourceCrop && source == thumb.sourceRect) return true;
	DWM_THUMBNAIL_PROPERTIES props {};
	props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_RECTDESTINATION
	             | DWM_TNP_RECTSOURCE | CompositionThumbnail;
	props.fVisible = TRUE;
	props.opacity = thumb.alpha;
	props.rcDestination = {0, 0, source.width(), source.height()};
	props.rcSource = {source.x(), source.y(), source.x() + source.width(), source.y() + source.height()};
	if (source != crop && FAILED(DwmUpdateThumbnailProperties(thumb.handle, &props))) {
		source = crop;
		props.rcDestination = {0, 0, crop.width(), crop.height()};
		props.rcSource = {crop.x(), crop.y(), crop.x() + crop.width(), crop.y() + crop.height()};
	}
	if (!succeeded(DwmUpdateThumbnailProperties(thumb.handle, &props), "DwmUpdateThumbnailProperties"))
		return false;
	thumb.sourceCrop = crop;
	thumb.sourceRect = source;
	return true;
}

bool Scene::animate(float from, float to, qint64 time, auto setter, double duration, const dwindle::Curve& curve) {
	if (from == to || duration <= 0) return SUCCEEDED(setter(to));
	ComPtr<IDCompositionAnimation> animation;
	LARGE_INTEGER begin {};
	begin.QuadPart = time;
	if (FAILED(this->device->CreateAnimation(animation.GetAddressOf()))
	    || FAILED(animation->SetAbsoluteBeginTime(begin)))
		return false;
	for (const auto& segment: dwindle::curveSegments(from, to, duration, curve)) {
		if (FAILED(animation->AddCubic(
		        segment.begin, static_cast<float>(segment.value), static_cast<float>(segment.linear),
		        static_cast<float>(segment.quadratic), static_cast<float>(segment.cubic)
		    )))
			return false;
	}
	return SUCCEEDED(animation->End(duration, to)) && SUCCEEDED(setter(animation.Get()));
}

bool Scene::addDiagnosticMarker(Tile& tile) {
	if (!diagnosticsEnabled()) return true;
	if (this->diagnosticColor == nullptr) {
		auto color = QImage(12, 12, QImage::Format_RGB32);
		color.fill(0xffff00ff);
		this->diagnosticColor = this->upload(color);
		if (this->diagnosticColor == nullptr) return false;
	}
	return SUCCEEDED(this->device->CreateVisual(tile.diagnosticMarker.GetAddressOf()))
	    && SUCCEEDED(tile.diagnosticMarker->SetContent(this->diagnosticColor.Get()))
	    && SUCCEEDED(tile.diagnosticMarker->SetOffsetX(24.0f))
	    && SUCCEEDED(tile.diagnosticMarker->SetOffsetY(24.0f))
	    && SUCCEEDED(tile.body->AddVisual(tile.diagnosticMarker.Get(), FALSE, nullptr));
}

// On top, but for a tiled window under those tiled ones on their way out: Hyprland draws them after every other tiled
// window, the active one too, and only then the floating ones.
bool Scene::putTile(Tile& tile) {
	IDCompositionVisual* under = nullptr;
	if (!tile.floating && tile.fullscreen == DwindleFullscreen::None) {
		const auto lowest = std::ranges::find_if(this->closingTiles, [](const auto& closing) { return !closing.tile->floating; });
		if (lowest != this->closingTiles.end()) under = lowest->tile->container.Get();
	}
	return SUCCEEDED(this->root->AddVisual(tile.container.Get(), FALSE, under));
}

bool Scene::raiseTile(Tile& tile) {
	if (FAILED(this->root->RemoveVisual(tile.container.Get())) || !this->putTile(tile)) return false;
	tile.order = ++this->lastTileOrder;
	this->syncMirrors(tile);
	return true;
}

bool Scene::addTile(Tile& tile, const DwindleTile& placement, const QImage& before) {
	tile.radius = tile.radiusFrom = windowRadius(placement.window);
	tile.waitingForSize = placement.previous.isEmpty();
	if (!this->addSource(tile.source, placement.window)
	    || FAILED(this->device->CreateVisual(tile.container.GetAddressOf()))
	    || FAILED(this->device->CreateVisual(tile.liveFrame.GetAddressOf()))
	    || FAILED(this->device->CreateVisual(tile.livePixels.GetAddressOf()))
	    || FAILED(this->device->CreateRectangleClip(tile.liveClip.GetAddressOf()))
	    || FAILED(tile.liveClip->SetLeft(0.0f))
	    || FAILED(tile.liveClip->SetTop(0.0f))
	    || !this->resizeLiveClip(tile)
	    || FAILED(tile.liveFrame->SetClip(tile.liveClip.Get()))
	    || FAILED(tile.livePixels->AddVisual(tile.source.visual.Get(), FALSE, nullptr))
	    || FAILED(tile.liveFrame->AddVisual(tile.livePixels.Get(), FALSE, nullptr))
	    || FAILED(this->device->CreateRectangleClip(tile.clip.GetAddressOf()))
	    || FAILED(tile.clip->SetLeft(0.0f))
	    || FAILED(tile.clip->SetTop(0.0f))
	    || FAILED(tile.container->SetClip(tile.clip.Get()))
	    || FAILED(this->device->CreateEffectGroup(tile.fade.GetAddressOf()))
	    || FAILED(tile.fade->SetOpacity(1.0f))
	    || !this->makeBody(tile)
	    || !this->addShade(tile.shade, placement.window, tile.body.Get()))
		return false;
	tile.floating = placement.floating;
	tile.fullscreen = placement.fullscreen;
	if (!this->putTile(tile)) return false;
	this->addBlur(tile, placement.window, placement.floating);

	if (!tile.waitingForSize) {
		this->retain(tile, placement, before, this->beforeDimmed);
		if (!this->setTileContent(tile, tile.liveFrame.Get())) return false;
		this->startCapture(tile, placement.window);
		return true;
	}
	if (DwindleScene::stretchesContent()) {
		tile.waitingForSize = false;
		if (!this->setTileContent(tile, tile.liveFrame.Get())) return false;
		if (!this->picturesOpenings) return true;
		this->startCapture(tile, placement.window);
		if (tile.capture == nullptr) return true;
		tile.holdsPlacement = false;
		tile.opening = true;
		return SUCCEEDED(tile.fade->SetOpacity(0.0f));
	}
	if (!this->awaitSize(tile)) return false;
	if (auto hidden = takeHiddenFrame(placement.window)) {
		const auto& pixels = hidden->pixels;
		if (std::abs(pixels.width() - placement.target.width()) <= 4
		    && std::abs(pixels.height() - placement.target.height()) <= 4)
		{
			auto surface = this->upload(pixels);
			if (surface != nullptr && SUCCEEDED(this->device->CreateVisual(tile.hiddenSource.GetAddressOf()))
			    && SUCCEEDED(tile.hiddenSource->SetContent(surface.Get()))
			    && this->setTileContent(tile, tile.hiddenSource.Get()))
			{
				qCDebug(logDwindleScene) << "Opening" << placement.window << "with its picture from when it was hidden";
				return true;
			}
			tile.hiddenSource.Reset();
			return this->attachPlaceholder(tile);
		}
	}
	return true;
}

bool Scene::makeBody(Tile& tile) {
	return SUCCEEDED(this->device->CreateVisual(tile.body.GetAddressOf()))
	    && SUCCEEDED(tile.container->AddVisual(tile.body.Get(), FALSE, nullptr)) && this->shareFade(tile);
}

// One opacity for both, applied to each apart.
bool Scene::shareFade(Tile& tile) {
	return SUCCEEDED(tile.body->SetEffect(tile.fade.Get()))
	    && (tile.blurVisual == nullptr || SUCCEEDED(tile.blurVisual->SetEffect(tile.fade.Get())));
}

// Hyprland's shouldUseNewBlurOptimizations(): under a tiled window the blur is always the wallpaper's, made
// beforehand; only floating and special windows blur what is behind them live. Here it also spares each tile a blur
// with a copy of every other tile in it, which DWM left out of some frames when many opened in a row.
bool Scene::blursLive(bool floating) {
	const auto still = hypr::optionValue(QStringLiteral("decoration:blur:xray")).toBool()
	                || (hypr::optionValue(QStringLiteral("decoration:blur:new_optimizations")).toBool() && !floating && this->dim == nullptr);
	return !still || this->wallpaperPicture() == nullptr;
}

bool Scene::addBlur(Tile& tile, HWND window, bool floating) {
	if (!blursBehind(window) || this->backdropWindow == nullptr) return false;
	const auto live = this->blursLive(floating);
	const auto attached = this->attachBlur(tile, live);
	qCDebug(logDwindleScene) << "Blur under" << window << (attached ? live ? "live" : "from the picture" : "unavailable");
	return attached;
}

IDCompositionSurface* Scene::wallpaperPicture() {
	if (!this->blurredWallpaper)
		this->blurredWallpaper = BlurredWallpaper::copyFor(this->device.Get(), graphics().context.Get(), this->backdropWindow, this->work);
	if (*this->blurredWallpaper == nullptr && this->movingWallpaper == nullptr) {
		this->movingWallpaper = MovingWallpaper::follow(this->device.Get(), graphics().context.Get(), this->backdropWindow, this->work);
		if (this->movingWallpaper != nullptr) this->blurredWallpaper = this->movingWallpaper->picture();
	}
	return this->blurredWallpaper->Get();
}

bool Scene::attachBlur(Tile& tile, bool live) {
	const auto drop = [&tile] {
		if (tile.blurVisual != nullptr) tile.container->RemoveVisual(tile.blurVisual.Get());
		tile.blurVisual.Reset();
		tile.blurPicture.Reset();
		tile.liveBlur.Reset();
		tile.blurEffect.Reset();
		return false;
	};
	if (FAILED(this->device->CreateVisual(tile.blurVisual.GetAddressOf()))
	    || FAILED(tile.container->AddVisual(tile.blurVisual.Get(), TRUE, nullptr)) || !this->shareFade(tile))
		return drop();
	// Under a live blur too: whenever DWM leaves the live one out of a frame, this is what shows.
	if (auto* picture = this->wallpaperPicture(); picture != nullptr
	    && (FAILED(this->device->CreateVisual(tile.blurPicture.GetAddressOf())) || FAILED(tile.blurPicture->SetContent(picture))
	        || FAILED(tile.blurVisual->AddVisual(tile.blurPicture.Get(), TRUE, nullptr))))
		return drop();
	if (!live) return true;
	ComPtr<IDCompositionDevice3> device3;
	if (FAILED(this->desktopDevice.As(&device3))
	    || !this->addSource(tile.blurSource, this->backdropWindow, this->backdropCrop)
	    || FAILED(this->device->CreateVisual(tile.liveBlur.GetAddressOf()))
	    || FAILED(tile.liveBlur->AddVisual(tile.blurSource.visual.Get(), FALSE, nullptr))
	    || FAILED(device3->CreateGaussianBlurEffect(tile.blurEffect.GetAddressOf()))
	    || FAILED(tile.blurEffect->SetStandardDeviation(blur::DEVIATION))
	    || FAILED(tile.blurEffect->SetBorderMode(D2D1_BORDER_MODE_HARD))
	    || FAILED(tile.liveBlur->SetEffect(tile.blurEffect.Get()))
	    || FAILED(tile.blurVisual->AddVisual(tile.liveBlur.Get(), FALSE, nullptr)))
		return drop();
	return true;
}

Mirror* Scene::mirrorIn(Tile& owner, HWND window, const Tile& source, bool& created) {
	created = false;
	for (auto it = owner.mirrors.begin(); it != owner.mirrors.end(); ++it) {
		if ((*it)->window != window) continue;
		if ((*it)->clip != nullptr) return it->get();
		owner.liveBlur->RemoveVisual((*it)->container.Get());
		owner.mirrors.erase(it);
		break;
	}
	auto mirror = std::make_unique<Mirror>();
	mirror->window = window;
	const auto radius = source.radius;
	if (!this->addSource(mirror->source, window)
	    || FAILED(this->device->CreateVisual(mirror->container.GetAddressOf()))
	    || FAILED(this->device->CreateRectangleClip(mirror->clip.GetAddressOf()))
	    || FAILED(mirror->clip->SetLeft(0.0f)) || FAILED(mirror->clip->SetTop(0.0f))
	    || FAILED(mirror->clip->SetTopLeftRadiusX(radius))
	    || FAILED(mirror->clip->SetTopLeftRadiusY(radius))
	    || FAILED(mirror->clip->SetTopRightRadiusX(radius))
	    || FAILED(mirror->clip->SetTopRightRadiusY(radius))
	    || FAILED(mirror->clip->SetBottomLeftRadiusX(radius))
	    || FAILED(mirror->clip->SetBottomLeftRadiusY(radius))
	    || FAILED(mirror->clip->SetBottomRightRadiusX(radius))
	    || FAILED(mirror->clip->SetBottomRightRadiusY(radius))
	    || FAILED(mirror->source.visual->SetOffsetX(static_cast<float>(mirror->source.contentOffset.x())))
	    || FAILED(mirror->source.visual->SetOffsetY(static_cast<float>(mirror->source.contentOffset.y())))
	    || FAILED(mirror->container->SetClip(mirror->clip.Get()))
	    || FAILED(mirror->container->AddVisual(mirror->source.visual.Get(), FALSE, nullptr))
	    || FAILED(owner.liveBlur->AddVisual(mirror->container.Get(), FALSE, nullptr)))
	{
		qCDebug(logDwindleScene) << "Blur mirror of" << window << "unavailable";
		return nullptr;
	}
	created = true;
	owner.mirrors.push_back(std::move(mirror));
	return owner.mirrors.back().get();
}

// The same animations the source tile got in update(): same values, start time and curve.
bool Scene::animateMirror(Mirror& mirror, const Tile& source) {
	if (mirror.clip == nullptr) return false;
	const auto to = QRectF(source.target.translated(-this->work.topLeft()));
	const auto from = source.from.isEmpty() ? to : source.from.translated(-this->work.topLeft());
	const auto start = source.start;
	return this->animate(from.x(), to.x(), start, [&mirror](auto value) { return mirror.container->SetOffsetX(value); }, source.motion.seconds, source.motion.curve)
	    && this->animate(from.y(), to.y(), start, [&mirror](auto value) { return mirror.container->SetOffsetY(value); }, source.motion.seconds, source.motion.curve)
	    && this->animate(from.width(), to.width(), start, [&mirror](auto value) { return mirror.clip->SetRight(value); }, source.motion.seconds, source.motion.curve)
	    && this->animate(from.height(), to.height(), start, [&mirror](auto value) { return mirror.clip->SetBottom(value); }, source.motion.seconds, source.motion.curve);
}

// The same opacity animation the source tile's fade got in update(): same values, start time and curve.
bool Scene::fadeMirror(Mirror& mirror, const Tile& source) {
	if (mirror.container == nullptr) return false;
	if (mirror.fade == nullptr
	    && (FAILED(this->device->CreateEffectGroup(mirror.fade.GetAddressOf()))
	        || FAILED(mirror.container->SetEffect(mirror.fade.Get()))))
	{
		mirror.fade.Reset();
		return false;
	}
	qCDebug(logDwindleScene) << "  mirror of" << mirror.window << "fades" << source.opacityFrom << "->"
	                         << source.opacityTarget << "start" << source.opacityStart;
	if (source.opacityStart == 0) return SUCCEEDED(mirror.fade->SetOpacity(source.opacityTarget));
	return this->animate(source.opacityFrom, source.opacityTarget, source.opacityStart, [&mirror](auto value) {
		return mirror.fade->SetOpacity(value);
	});
}

void Scene::fadeMirrors() {
	for (auto& [owner, tile]: this->tiles) {
		for (auto& mirror: tile->mirrors) {
			auto source = this->tiles.find(mirror->window);
			if (source != this->tiles.end()) this->fadeMirror(*mirror, *source->second);
		}
	}
}

// A mirror only belongs in a blur while its window is still below the blurred tile: drop the
// ones of windows raised above it or gone, or they stay behind as frozen copies.
void Scene::pruneMirrors() {
	for (auto& [hwnd, owner]: this->tiles) {
		auto& mirrors = owner->mirrors;
		for (auto it = mirrors.begin(); it != mirrors.end();) {
			const auto source = this->tiles.find((*it)->window);
			const auto below = source != this->tiles.end() ? source->second->order < owner->order
			                                               : this->underlay.contains((*it)->window);
			if (below) {
				++it;
				continue;
			}
			if (owner->liveBlur != nullptr) owner->liveBlur->RemoveVisual((*it)->container.Get());
			it = mirrors.erase(it);
		}
	}
}

bool Scene::syncPicture(Mirror& mirror, const Tile& source) {
	if (mirror.clip == nullptr) return false;
	const auto wanted = source.captured != nullptr && source.visibleContent == source.captured.Get()
	                 && source.capturedSurface != nullptr && source.capturedSize.cx > 0 && source.capturedSize.cy > 0;
	if (!wanted) {
		if (!mirror.picturing) return false;
		mirror.container->RemoveVisual(mirror.picture.Get());
		mirror.container->AddVisual(mirror.source.visual.Get(), FALSE, nullptr);
		mirror.picturing = false;
		return true;
	}
	auto changed = false;
	if (mirror.picture == nullptr) {
		ComPtr<IDCompositionVisual> picture;
		if (FAILED(this->device->CreateVisual(picture.GetAddressOf()))
		    || FAILED(this->device->CreateEffectGroup(mirror.pictureFade.ReleaseAndGetAddressOf()))
		    || FAILED(picture->SetEffect(mirror.pictureFade.Get())))
			return false;
		mirror.picture = std::move(picture);
	}
	if (mirror.pictureSurface != source.capturedSurface) {
		if (FAILED(mirror.picture->SetContent(source.capturedSurface.Get()))) return false;
		mirror.pictureSurface = source.capturedSurface;
		changed = true;
	}
	const auto alpha = source.capturedAlpha < 0.0f ? 1.0f : source.capturedAlpha;
	if (mirror.pictureAlpha != alpha && SUCCEEDED(mirror.pictureFade->SetOpacity(alpha))) {
		mirror.pictureAlpha = alpha;
		changed = true;
	}
	const auto& size = source.capturedSize;
	if (source.start != 0
	    && (mirror.pictureStart != source.start || mirror.pictureSize.cx != size.cx || mirror.pictureSize.cy != size.cy
	        || mirror.pictureFrom != source.from || mirror.pictureTarget != source.target))
	{
		// The same as the tile's own, value by value: stretchCaptured().
		if (!this->scaleContent(mirror.picture.Get(), mirror.pictureScale, source, size.cx, size.cy))
			return changed;
		mirror.pictureStart = source.start;
		mirror.pictureSize = size;
		mirror.pictureFrom = source.from;
		mirror.pictureTarget = source.target;
		changed = true;
	}
	if (!mirror.picturing) {
		if (FAILED(mirror.container->AddVisual(mirror.picture.Get(), FALSE, nullptr))) return changed;
		mirror.container->RemoveVisual(mirror.source.visual.Get());
		mirror.picturing = true;
		changed = true;
		qCDebug(logDwindleScene) << "Blur mirror of" << mirror.window << "shows the picture of its tile" << size.cx << "x" << size.cy;
	}
	return changed;
}

// Every blur, right before a commit: what it shows of a window changes in the same frame as the window's own tile.
bool Scene::syncPictures() {
	auto changed = false;
	const auto sync = [this, &changed](Tile& owner) {
		for (auto& mirror: owner.mirrors) {
			const auto source = this->tiles.find(mirror->window);
			if (source != this->tiles.end()) changed |= this->syncPicture(*mirror, *source->second);
		}
	};
	for (auto& [hwnd, tile]: this->tiles) sync(*tile);
	for (auto& closing: this->closingTiles) sync(*closing.tile);
	return changed;
}

// Blurred tiles above `tile` show a mirror of it moving with it; a blurred `tile` gets mirrors of
// the tiles below it, each following its own tile's current animation.
void Scene::syncMirrors(Tile& tile) {
	HWND window = nullptr;
	for (auto& [hwnd, other]: this->tiles)
		if (other.get() == &tile) window = hwnd;
	if (window == nullptr) return;
	// decoration:blur:xray = true: the blur only sees the wallpaper, never the windows behind.
	if (hypr::optionValue(QStringLiteral("decoration:blur:xray")).toBool()) return;
	if (logDwindleScene().isDebugEnabled()) {
		QStringList tiles;
		for (auto& [hwnd, other]: this->tiles)
			tiles << QStringLiteral("%1:o%2%3").arg(reinterpret_cast<quintptr>(hwnd), 0, 16).arg(other->order).arg(other->liveBlur ? "b" : "");
		QStringList still;
		for (auto& [hwnd, under]: this->underlay) still << QString::number(reinterpret_cast<quintptr>(hwnd), 16);
		qCDebug(logDwindleScene).noquote() << "Mirrors sync for" << QString::number(reinterpret_cast<quintptr>(window), 16)
		                                   << "order" << tile.order << "tiles" << tiles.join(' ') << "still" << still.join(' ');
	}
	this->pruneMirrors();
	bool created = false;
	for (auto& [hwnd, other]: this->tiles) {
		if (other.get() == &tile || other->liveBlur == nullptr || other->order <= tile.order) continue;
		if (auto* mirror = this->mirrorIn(*other, window, tile, created)) {
			this->animateMirror(*mirror, tile);
			if (created) this->fadeMirror(*mirror, tile);
		}
	}
	if (tile.liveBlur == nullptr) return;
	for (auto& [hwnd, other]: this->tiles) {
		if (other.get() == &tile || other->order >= tile.order || other->target.isEmpty()) continue;
		auto* mirror = this->mirrorIn(tile, hwnd, *other, created);
		if (mirror != nullptr && created) {
			this->animateMirror(*mirror, *other);
			this->fadeMirror(*mirror, *other);
		}
		qCDebug(logDwindleScene) << "  mirror of" << hwnd << "in blur of" << window
		                         << (mirror ? (created ? "created" : "kept") : "failed");
	}
	for (auto& [hwnd, under]: this->underlay) this->underlayMirror(tile, hwnd, *under);
}

// The blur behind a window on its way out takes in the tiles that grow under it, wherever they are now.
void Scene::syncLeavingMirrors() {
	if (hypr::optionValue(QStringLiteral("decoration:blur:xray")).toBool()) return;
	for (auto& closing: this->closingTiles) {
		auto& owner = *closing.tile;
		if (!owner.leaving || owner.liveBlur == nullptr) continue;
		std::erase_if(owner.mirrors, [this, &owner](const auto& mirror) {
			if (this->tiles.contains(mirror->window) || this->underlay.contains(mirror->window)) return false;
			owner.liveBlur->RemoveVisual(mirror->container.Get());
			return true;
		});
		std::vector<std::pair<HWND, Tile*>> below;
		for (auto& [hwnd, tile]: this->tiles)
			if (!tile->opening && !tile->target.isEmpty()) below.emplace_back(hwnd, tile.get());
		std::ranges::sort(below, {}, [](const auto& entry) { return entry.second->order; });
		for (auto& [hwnd, tile]: below) {
			bool created = false;
			auto* mirror = this->mirrorIn(owner, hwnd, *tile, created);
			if (mirror == nullptr) continue;
			this->animateMirror(*mirror, *tile);
			if (created) this->fadeMirror(*mirror, *tile);
		}
		for (auto& [hwnd, under]: this->underlay) this->underlayMirror(owner, hwnd, *under);
	}
}

// Like the tile's own source, a mirror's thumbnail follows its window's size while it changes;
// otherwise a growing window's mirror keeps its old size and the space it grows into stays empty.
bool Scene::refreshMirror(Mirror& mirror) {
	if (mirror.clip == nullptr || !IsWindow(mirror.window)) return false;
	const auto rect = mirror.source.sourceRect;
	const auto offset = mirror.source.contentOffset;
	if (!this->setNativeSize(mirror.source, mirror.window)) return false;
	if (rect == mirror.source.sourceRect && offset == mirror.source.contentOffset) return false;
	return SUCCEEDED(mirror.source.visual->SetOffsetX(static_cast<float>(mirror.source.contentOffset.x())))
	    && SUCCEEDED(mirror.source.visual->SetOffsetY(static_cast<float>(mirror.source.contentOffset.y())));
}

// A still window under the whole scene: a still copy, drawn as the underlay draws it, just above
// the wallpaper and under every tile mirror.
void Scene::underlayMirror(Tile& owner, HWND window, const Underlay& under) {
	for (auto& mirror: owner.mirrors)
		if (mirror->window == window) return;
	auto mirror = std::make_unique<Mirror>();
	mirror->window = window;
	if (owner.blurSource.visual == nullptr
	    || !this->addSource(mirror->source, window, under.crop)
	    || FAILED(this->device->CreateVisual(mirror->container.GetAddressOf()))
	    || FAILED(mirror->container->SetOffsetX(static_cast<float>(under.shown.x() - this->work.x())))
	    || FAILED(mirror->container->SetOffsetY(static_cast<float>(under.shown.y() - this->work.y())))
	    || FAILED(mirror->container->AddVisual(mirror->source.visual.Get(), FALSE, nullptr))
	    || FAILED(owner.liveBlur->AddVisual(mirror->container.Get(), TRUE, owner.blurSource.visual.Get())))
	{
		qCDebug(logDwindleScene) << "Blur mirror of still" << window << "unavailable";
		return;
	}
	owner.mirrors.push_back(std::move(mirror));
}

bool Scene::awaitSize(Tile& tile) {
	// A stretching scene fits whatever the window shows to its tile: it never needs a placeholder.
	if (DwindleScene::stretchesContent()) {
		tile.waitingForSize = false;
		return this->setTileContent(tile, tile.liveFrame.Get());
	}
	if (!this->attachPlaceholder(tile)) return false;
	tile.retained.Reset();
	tile.retainedSize = {};
	tile.waitingForSize = true;
	return true;
}

bool Scene::setTileContent(Tile& tile, IDCompositionVisual* content) {
	if (tile.visibleContent == content) return true;
	if (FAILED(tile.body->AddVisual(content, TRUE, nullptr))) return false;
	if (tile.visibleContent != nullptr && FAILED(tile.body->RemoveVisual(tile.visibleContent))) {
		tile.body->RemoveVisual(content);
		return false;
	}
	tile.visibleContent = content;
	if (tile.black != nullptr && SUCCEEDED(tile.body->RemoveVisual(tile.black.Get())))
		tile.body->AddVisual(tile.black.Get(), TRUE, nullptr);
	const auto baked = content != nullptr && content == tile.retained.Get() ? tile.retainedLevel : 0.0f;
	if (baked != tile.shade.baked && tile.shade.effect != nullptr) {
		tile.shade.baked = baked;
		this->paintShade(tile.shade);
	}
	return true;
}

// Bigger than the scene and starting out of it, so that no soft edge of the stretched colour shows.
bool Scene::blackVisual(ComPtr<IDCompositionVisual>& visual) {
	if (this->blackColor == nullptr) {
		auto color = QImage(1, 1, QImage::Format_ARGB32_Premultiplied);
		color.fill(0xff000000);
		this->blackColor = this->upload(color);
	}
	const auto width = static_cast<float>(this->work.width());
	const auto height = static_cast<float>(this->work.height());
	D2D_MATRIX_3X2_F stretch {};
	stretch._11 = 3 * width;
	stretch._22 = 3 * height;
	return this->blackColor != nullptr && SUCCEEDED(this->device->CreateVisual(visual.ReleaseAndGetAddressOf()))
	    && SUCCEEDED(visual->SetContent(this->blackColor.Get())) && SUCCEEDED(visual->SetTransform(stretch))
	    && SUCCEEDED(visual->SetOffsetX(-width)) && SUCCEEDED(visual->SetOffsetY(-height));
}

// The black comes with the window as it fills the screen and goes as it leaves it.
bool Scene::blacken(Tile& tile, qint64 now, bool instant) {
	const auto target = tile.fullscreen == DwindleFullscreen::Active ? 1.0f : 0.0f;
	if (tile.black == nullptr) {
		if (tile.fullscreen == DwindleFullscreen::None) return true;
		// A scene that begins as the window leaves fullscreen begins with its black on.
		tile.blackTarget = 1.0f - target;
		if (!this->blackVisual(tile.black) || FAILED(this->device->CreateEffectGroup(tile.blackFade.ReleaseAndGetAddressOf()))
		    || FAILED(tile.blackFade->SetOpacity(tile.blackTarget)) || FAILED(tile.black->SetEffect(tile.blackFade.Get()))
		    || FAILED(tile.body->AddVisual(tile.black.Get(), TRUE, nullptr)))
		{
			tile.black.Reset();
			return false;
		}
	}
	if (tile.blackTarget == target) return true;
	const auto from = instant ? target : tile.blackTarget;
	tile.blackTarget = target;
	return this->animate(from, target, now, [&tile](auto value) { return tile.blackFade->SetOpacity(value); });
}

bool Scene::attachPlaceholder(Tile& tile) {
	if (tile.placeholder == nullptr) {
		D2D_MATRIX_3X2_F stretch {};
		stretch._11 = this->work.width();
		stretch._22 = this->work.height();
		if (FAILED(this->device->CreateVisual(tile.placeholder.GetAddressOf()))
		    || FAILED(tile.placeholder->SetContent(this->tileColor.Get()))
		    || FAILED(tile.placeholder->SetTransform(stretch)))
			return false;
	}
	return this->setTileContent(tile, tile.placeholder.Get());
}

bool Scene::resizeLiveClip(Tile& tile) {
	const auto size = tile.source.sourceCrop.size();
	if (FAILED(tile.livePixels->SetOffsetX(static_cast<float>(tile.source.contentOffset.x())))
	    || FAILED(tile.livePixels->SetOffsetY(static_cast<float>(tile.source.contentOffset.y())))
	    || FAILED(tile.liveClip->SetRight(static_cast<float>(size.width())))
	    || FAILED(tile.liveClip->SetBottom(static_cast<float>(size.height()))))
		return false;
	tile.liveSize = size;
	tile.liveOffset = tile.source.contentOffset;
	return this->alignLiveReflow(tile) && this->stretchLive(tile);
}

// As Hyprland's calculateUVForSurface(): a window shows its content at its own size from the top left corner, cut
// where its box is smaller and with its last pixels repeated, or stretched, where it is bigger. It is scaled down only
// while the window opens; a closing one is scaled whole, as it was last seen.
Scene::ContentScale Scene::contentScale(const Tile& tile, double width, double height) {
	const auto over = [](double box, double size) { return static_cast<float>(size > 0 ? box / size : 1.0); };
	if (tile.leaving && !tile.leavingSize.isEmpty()) {
		const auto x = static_cast<float>(tile.leavingScale.width());
		const auto y = static_cast<float>(tile.leavingScale.height());
		return {over(tile.from.width(), tile.leavingSize.width()) * x, over(tile.target.width(), tile.leavingSize.width()) * x,
		        over(tile.from.height(), tile.leavingSize.height()) * y, over(tile.target.height(), tile.leavingSize.height()) * y};
	}
	const auto opening = tile.start < tile.opensUntil;
	if (!Scene::expandsEdges())
		return {over(tile.from.width(), width), over(tile.target.width(), width), over(tile.from.height(), height), over(tile.target.height(), height), !opening};
	if (!opening) return {};
	const auto down = [&over](double box, double size) { return std::min(1.0f, over(box, size)); };
	return {down(tile.from.width(), width), down(tile.target.width(), width), down(tile.from.height(), height), down(tile.target.height(), height)};
}

// Stops at 1 where the box comes past the size of the picture.
bool Scene::animateScale(float from, float to, bool neverDown, const Tile& tile, auto setter) {
	const auto seconds = tile.motion.seconds;
	if (!neverDown || (from >= 1.0f && to >= 1.0f)) return this->animate(from, to, tile.start, setter, seconds, tile.motion.curve);
	if ((from <= 1.0f && to <= 1.0f) || seconds <= 0) return SUCCEEDED(setter(std::max(1.0f, to)));
	ComPtr<IDCompositionAnimation> animation;
	LARGE_INTEGER begin {};
	begin.QuadPart = tile.start;
	if (FAILED(this->device->CreateAnimation(animation.GetAddressOf())) || FAILED(animation->SetAbsoluteBeginTime(begin))) return false;
	constexpr auto steps = 96;
	const auto at = [from, to, &tile](int step) {
		return std::max(1.0, from + (to - from) * dwindle::ease(static_cast<double>(step) / steps, tile.motion.curve));
	};
	for (auto step = 0; step < steps; ++step) {
		const auto value = at(step);
		if (FAILED(animation->AddCubic(seconds * step / steps, static_cast<float>(value),
		                               static_cast<float>((at(step + 1) - value) * steps / seconds), 0.0f, 0.0f)))
			return false;
	}
	return SUCCEEDED(animation->End(seconds, std::max(1.0f, to))) && SUCCEEDED(setter(animation.Get()));
}

// Always on a new transform: a plain value given to one that was being animated leaves it where the animation was.
bool Scene::scaleContent(IDCompositionVisual* content, ComPtr<IDCompositionScaleTransform>& kept, const Tile& tile, double width, double height) {
	ComPtr<IDCompositionScaleTransform> scale;
	if (FAILED(this->device->CreateScaleTransform(scale.GetAddressOf()))) return false;
	const auto by = Scene::contentScale(tile, width, height);
	return this->animateScale(by.fromX, by.toX, by.neverDown, tile, [&scale](auto value) { return scale->SetScaleX(value); })
	    && this->animateScale(by.fromY, by.toY, by.neverDown, tile, [&scale](auto value) { return scale->SetScaleY(value); })
	    && SUCCEEDED(content->SetTransform(scale.Get())) && (kept = std::move(scale), true);
}

bool Scene::startGrowths(qint64 now) {
	auto started = false;
	for (auto& [hwnd, tile]: this->tiles) {
		if (!tile->growth.has_value()) continue;
		const auto waited = (now - tile->growth->since) * 1000 / frequency();
		const auto pictured = tile->capturedSize.cx > 0;
		if (!pictured && waited < GrowthWaitMs && tile->capture != nullptr && !tile->capture->failed()) continue;
		const auto growth = *std::exchange(tile->growth, std::nullopt);
		started |= this->update(*tile, tile->at(now), growth.target, now, growth.cornerRadius);
		qCDebug(logDwindleScene) << "Growing" << hwnd << "to" << growth.target << (pictured ? "with its picture" : "without a picture") << "after" << waited << "ms";
	}
	if (started)
		this->idle.start(static_cast<int>(std::max(dwindle::animations().move.seconds, dwindle::animations().popIn.seconds) * 1000) + SettleMs);
	return started;
}

// The biggest the box still has to be, in the size of the picture.
QSizeF Scene::boxOf(const Tile& tile) {
	// A closing window is scaled whole, with what it has past its picture.
	if (tile.leaving) return {tile.leavingSize.width() / tile.leavingScale.width(), tile.leavingSize.height() / tile.leavingScale.height()};
	return tile.at(counter()).size().expandedTo(QSizeF(tile.target.size()));
}

// Fills what the box has past the picture as Hyprland does, with its last pixels repeated: to the right, below, and
// the corner between both. Which ones are the last is told by LiveCapture::Borders. No two pieces overlap: a
// translucent window would show it.
bool Scene::extendEdges(Tile& tile) {
	using Borders = LiveCapture::Borders;
	auto& edges = tile.capturedPast;
	const auto size = tile.capturedSize;
	auto* surface = tile.capturedSurface.Get();
	if (size.cx <= 2 * CornerInset || size.cy <= 2 * CornerInset) return true;
	const auto box = Scene::boxOf(tile);
	const auto expands = Scene::expandsEdges();
	const auto wider = expands && box.width() > size.cx + 0.5;
	const auto taller = expands && box.height() > size.cy + 0.5;
	const auto read = edges.borders.right != nullptr && edges.borders.bottom != nullptr && edges.borders.size.cx == size.cx && edges.borders.size.cy == size.cy;
	auto* from = read ? edges.borders.right.Get() : nullptr;
	if (edges.wider == wider && edges.taller == taller && edges.surface.Get() == surface && edges.size.cx == size.cx
	    && edges.size.cy == size.cy && ((!wider && !taller) || edges.from == from))
		return true;
	const auto width = static_cast<float>(size.cx);
	const auto height = static_cast<float>(size.cy);
	constexpr auto Inner = static_cast<float>(Borders::Inner);
	constexpr auto Outer = static_cast<float>(Borders::Outer);
	constexpr auto Own = Outer - Inner;
	const auto inset = read ? Outer : Inner;
	const auto right = wider ? width - inset : width;
	const auto bottom = taller ? height - inset : height;
	if (FAILED(tile.capturedPixels->SetClip(D2D1::RectF(0.0f, 0.0f, right, bottom)))
	    || FAILED(tile.capturedPixels->SetBorderMode(wider || taller ? DCOMPOSITION_BORDER_MODE_HARD : DCOMPOSITION_BORDER_MODE_INHERIT)))
		return false;
	for (auto& strip: edges.strips) tile.captured->RemoveVisual(strip.Get());
	edges.strips.clear();
	const auto reach = static_cast<float>(std::max(this->work.width(), this->work.height()));
	// Puts a part of a picture at (x, y), stretched without end to the right (across) or down.
	const auto put = [this, &tile, &edges, reach](IDCompositionSurface* picture, const D2D1_RECT_F& part, float x, float y, bool across, bool down) {
		const auto scaleX = across ? reach : 1.0f;
		const auto scaleY = down ? reach : 1.0f;
		const auto matrix = D2D1::Matrix3x2F(scaleX, 0.0f, 0.0f, scaleY, x - part.left * scaleX, y - part.top * scaleY);
		ComPtr<IDCompositionVisual> pixels;
		ComPtr<IDCompositionVisual> strip;
		if (FAILED(this->device->CreateVisual(pixels.GetAddressOf())) || FAILED(this->device->CreateVisual(strip.GetAddressOf()))
		    || FAILED(pixels->SetContent(picture)) || FAILED(pixels->SetClip(part))
		    || FAILED(pixels->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR))
		    || FAILED(pixels->SetBorderMode(DCOMPOSITION_BORDER_MODE_HARD)) || FAILED(strip->SetTransform(matrix))
		    || FAILED(strip->AddVisual(pixels.Get(), FALSE, nullptr)) || FAILED(tile.captured->AddVisual(strip.Get(), FALSE, nullptr)))
			return false;
		edges.strips.push_back(std::move(strip));
		return true;
	};
	auto* rightward = read ? from : surface;
	auto* downward = read ? edges.borders.bottom.Get() : surface;
	// Where the column and the row to repeat are, each in its own picture.
	const auto column = read ? Own : right - 1;
	const auto row = read ? Own : bottom - 1;
	if (wider
	    && ((read && !put(rightward, D2D1::RectF(0.0f, 0.0f, Own, bottom), right, 0.0f, false, false))
	        || !put(rightward, D2D1::RectF(column, 0.0f, column + 1, bottom), width - Inner, 0.0f, true, false)))
		return false;
	if (taller
	    && ((read && !put(downward, D2D1::RectF(0.0f, 0.0f, right, Own), 0.0f, bottom, false, false))
	        || !put(downward, D2D1::RectF(0.0f, row, right, row + 1), 0.0f, height - Inner, false, true)))
		return false;
	if (wider && taller && !put(rightward, D2D1::RectF(column, height - CornerInset - 1, column + 1, height - CornerInset), right, bottom, true, true))
		return false;
	if (wider || taller)
		qCDebug(logDwindleScene) << "Picture" << size.cx << "x" << size.cy << "in a box of" << box << "repeats its last pixels"
		                         << (read ? "row by row" : "as they are");
	edges.surface = surface;
	edges.size = size;
	edges.wider = wider;
	edges.taller = taller;
	edges.from = from;
	++edges.made;
	return true;
}

bool Scene::stretchLive(Tile& tile) {
	if (!DwindleScene::stretchesContent() || tile.liveSize.isEmpty() || tile.start == 0) return true;
	return this->scaleContent(tile.liveFrame.Get(), tile.liveScale, tile, tile.liveSize.width(), tile.liveSize.height());
}

bool Scene::stretchRetained(Tile& tile) {
	if (tile.retained == nullptr || tile.retainedSize.isEmpty() || tile.start == 0) return true;
	return this->scaleContent(tile.retained.Get(), tile.retainedScale, tile, tile.retainedSize.width(), tile.retainedSize.height());
}

void Scene::startCapture(Tile& tile, HWND window) {
	if (!DwindleScene::stretchesContent() || tile.capture != nullptr) return;
	if (auto handed = handedPictures().find(window); handed != handedPictures().end()) {
		tile.capture = std::move(handed->second);
		handedPictures().erase(handed);
		tile.capture->offerAgain();
		adoptCapture(window, *tile.capture);
	}
	if (tile.capture == nullptr) tile.capture = shareCapture(window);
	qCDebug(logDwindleScene) << "Dwindle capture" << window << (tile.capture != nullptr ? "started" : "unavailable");
	if (tile.capture == nullptr) return;
	tile.holdsPlacement = true;
	tile.captureStarted = counter();
}

void Scene::openPlacements(qint64 now, bool all) {
	auto opened = false;
	if (this->awaitingPictures) {
		auto ready = true;
		for (auto& [hwnd, tile]: this->tiles) {
			if (tile->opening) ready &= Scene::openingReady(*tile, hwnd, now);
		}
		if (!ready && !all) return;
		this->awaitingPictures = false;
		opened = true;
		// The tiling manager answers with the plan to animate; should it not, the scene still ends.
		if (!all) this->idle.start(500);
	}
	for (auto& [hwnd, tile]: this->tiles) {
		if (!tile->holdsPlacement) continue;
		const auto pictured = tile->capturedSize.cx > 0;
		const auto waited = (now - tile->captureStarted) * 1000 / frequency();
		if (!all && !pictured && waited < FirstPictureWaitMs && tile->capture != nullptr && !tile->capture->failed()) continue;
		tile->holdsPlacement = false;
		opened = true;
		qCDebug(logDwindleScene) << "Dwindle placement opens" << hwnd
		                         << (pictured ? "after its first picture" : "without a picture") << "at" << waited << "ms";
	}
	if (!opened) return;
	QTimer::singleShot(0, QCoreApplication::instance(), [monitor = this->monitor] {
		if (placementOpener()) placementOpener()(monitor);
	});
}

bool Scene::openingReady(Tile& tile, HWND window, qint64 now) {
	if (!IsWindowVisible(window)) return true;
	const auto waited = (now - tile.captureStarted) * 1000 / frequency();
	if (tile.capture != nullptr && tile.capture->failed()) return true;
	const auto fits = [&tile](const QSize& size) {
		return std::abs(size.width() - tile.capturedSize.cx) <= 4 && std::abs(size.height() - tile.capturedSize.cy) <= 4;
	};
	auto sized = tile.capturedSize.cx > 0 && fits(tile.openingTarget.size());
	// A window that does not take its tile's size opens with the size it keeps.
	if (!sized && tile.capturedSize.cx > 0 && waited >= OpeningSizeWaitMs) {
		const auto actual = frame(window);
		sized = fits(actual.size()) && std::abs(actual.x() - tile.openingTarget.x()) <= 4
		     && std::abs(actual.y() - tile.openingTarget.y()) <= 4;
	}
	if (!sized) tile.openingSizedSince = 0;
	else if (tile.openingSizedSince == 0) tile.openingSizedSince = now;
	const auto shown = sized ? (now - tile.openingSizedSince) * 1000 / frequency() : 0;
	const auto drawn = sized && (tile.capturedLook == LiveCapture::Look::Drawn
	                             || (tile.capturedLook == LiveCapture::Look::Blank && shown >= BlankWaitMs));
	// One known to be half painted is worth a longer wait than one nothing is known of.
	if (!drawn && waited < (tile.capturedRefusedSince != 0 ? HalfPaintedWaitMs : OpeningWaitMs)) return false;
	qCDebug(logDwindleScene) << "Dwindle opening" << window << "has its picture" << drawn << "look"
	                         << static_cast<int>(tile.capturedLook) << "size" << tile.capturedSize.cx << "x"
	                         << tile.capturedSize.cy << "for" << tile.openingTarget << "after" << waited << "ms";
	return true;
}

// Shows the scene as the desktop is now, with the new windows out of sight under it. Nothing moves until
// each of them has drawn itself, as in Hyprland, where a window does not exist before its first picture.
bool Scene::waitForPictures(const QList<DwindleTile>& plan, qint64 now, bool fresh) {
	for (const auto& placement: plan) {
		auto& tile = *this->tiles.at(placement.window);
		tile.floating = placement.floating;
		if (tile.opening) {
			tile.openingTarget = placement.target;
			continue;
		}
		if (!tile.target.isEmpty() || placement.previous.isEmpty()) continue;
		if (!this->update(tile, QRectF(placement.previous), placement.previous, now, std::nullopt)) return false;
	}
	this->copyFloating(now, nullptr, false);
	if (!succeeded(this->device->Commit(), "Commit")) return false;
	if (fresh && !this->raise()) return false;
	if (this->hideFloatsUnderReal(now)) this->device->Commit();
	this->publishDragScene();
	this->awaitingPictures = true;
	this->retries = 0;
	this->released = false;
	this->finishing = false;
	this->hurrying = false;
	this->idle.stop();
	this->sample.start();
	qCDebug(logDwindleScene) << "Waiting for the first picture of new windows in" << this->work;
	// The one it was waited for with may be whole already.
	auto taken = false;
	for (auto& [hwnd, tile]: this->tiles)
		if (tile->opening) taken |= this->takeCapture(*tile, hwnd);
	if (taken) {
		this->device->Commit();
		this->openPlacements(counter(), false);
	}
	return true;
}

bool Scene::stretchCaptured(Tile& tile) {
	if (tile.captured == nullptr || tile.capturedSize.cx <= 0 || tile.capturedSize.cy <= 0 || tile.start == 0) return true;
	return this->scaleContent(tile.captured.Get(), tile.capturedScale, tile, tile.capturedSize.cx, tile.capturedSize.cy)
	    && this->extendEdges(tile);
}

bool Scene::syncCapturedAlpha(Tile& tile, HWND window) {
	if (tile.capturedFade == nullptr || !IsWindowVisible(window)) return false;
	const auto alpha = static_cast<float>(DecorationManager::opacityOf(window).now());
	if (alpha == tile.capturedAlpha) return false;
	if (FAILED(tile.capturedFade->SetOpacity(alpha))) return false;
	qCDebug(logDwindleScene) << "Copy of" << window << "opacity" << tile.capturedAlpha << "->" << alpha;
	tile.capturedAlpha = alpha;
	return true;
}

bool Scene::attachCaptured(Tile& tile) {
	if (tile.captured == nullptr
	    && (FAILED(this->device->CreateVisual(tile.captured.GetAddressOf()))
	        || FAILED(this->device->CreateVisual(tile.capturedPixels.ReleaseAndGetAddressOf()))
	        || FAILED(tile.captured->AddVisual(tile.capturedPixels.Get(), FALSE, nullptr))
	        || FAILED(this->device->CreateEffectGroup(tile.capturedFade.GetAddressOf()))
	        || FAILED(tile.captured->SetEffect(tile.capturedFade.Get()))))
		return false;
	return SUCCEEDED(tile.capturedPixels->SetContent(tile.capturedSurface.Get()));
}

// A window about to close shows its kept picture until its capture has one: its live copy dies with it.
bool Scene::seedCapture(Tile& tile, HWND window) {
	if (tile.captured != nullptr || tile.opening) return false;
	const auto found = keptPictures().find(window);
	if (found == keptPictures().end() || found->second.pid != processOf(window)) return false;
	const auto& kept = found->second;
	const auto box = tile.at(counter());
	if (std::abs(kept.size.cx - box.width()) > 4 || std::abs(kept.size.cy - box.height()) > 4) return false;
	auto surface = LiveCapture::paint(this->device.Get(), graphics().context.Get(), kept.texture.Get(), kept.size);
	if (surface == nullptr) return false;
	tile.capturedSurface = std::move(surface);
	tile.capturedSize = kept.size;
	if (!this->attachCaptured(tile)) return false;
	Scene::syncCapturedAlpha(tile, window);
	return this->stretchCaptured(tile) && this->setTileContent(tile, tile.captured.Get());
}

bool Scene::takeCapture(Tile& tile, HWND window) {
	if (tile.capture == nullptr) return false;
	const auto previous = tile.capturedSize;
	const auto accept = [&tile, window](SIZE size, const int (&edges)[5], bool padded) {
		const auto now = counter();
		if (tile.opening && !padded) {
			// Already of its new size but still painted for the old one, with nothing in what it gained: a busy
			// Windows Terminal leaves such a picture for up to half a second, and it is not yet what it will show.
			const auto noRight = edges[0] == 0 && edges[2] == 0 && edges[3] == 0 && edges[4] > 0;
			const auto noBottom = edges[1] == 0 && edges[2] == 0 && edges[4] == 0 && edges[3] > 0;
			// Grown both ways, all five points are in what it gained.
			const auto bare = std::ranges::all_of(edges, [](int alpha) { return alpha == 0; })
			               && tile.capturedSize.cx > 0 && size.cx > tile.capturedSize.cx + 4 && size.cy > tile.capturedSize.cy + 4;
			if (noRight || noBottom || bare) {
				if (tile.capturedRefusedSince == 0) tile.capturedRefusedSince = now;
				if ((now - tile.capturedRefusedSince) * 1000 / frequency() < HalfPaintedWaitMs) {
					qCDebug(logDwindleScene) << "Opening picture of" << window << "refused, half painted:" << size.cx << "x" << size.cy;
					return false;
				}
			}
			tile.capturedRefusedSince = 0;
			std::copy(std::begin(edges), std::end(edges), std::begin(tile.capturedEdges));
			return true;
		}
		auto hole = padded;
		for (auto i = 0; i < 5; ++i) hole |= tile.capturedEdges[i] > 0 && edges[i] == 0;
		const auto age = (now - tile.start) * 1000 / frequency();
		if (hole) {
			if (tile.capturedRefusedSince == 0) tile.capturedRefusedSince = now;
			const auto waited = (now - tile.capturedRefusedSince) * 1000 / frequency();
			// The picture it has, with its edges repeated, is what the window will look like: no hurry.
			if (waited < HalfPaintedWaitMs) {
				qCDebug(logDwindleScene).nospace() << "Dwindle capture refused " << window << " at " << age << " ms size "
				    << size.cx << "x" << size.cy << " edges " << edges[0] << "," << edges[1] << "," << edges[2] << ","
				    << edges[3] << "," << edges[4] << (padded ? " padded" : "");
				return false;
			}
			qCDebug(logDwindleScene) << "Dwindle capture takes a picture with a hole after waiting" << waited << "ms" << window;
		}
		tile.capturedRefusedSince = 0;
		std::copy(std::begin(edges), std::end(edges), std::begin(tile.capturedEdges));
		if (diagnosticsEnabled())
			qCDebug(logDwindleScene).nospace() << "Dwindle capture frame " << window << " at " << age << " ms size "
			    << size.cx << "x" << size.cy << " window " << frame(window).size().width() << "x"
			    << frame(window).size().height() << " edges " << edges[0] << "," << edges[1] << "," << edges[2] << ","
			    << edges[3] << "," << edges[4];
		return true;
	};
	const auto took = counter();
	const auto box = Scene::expandsEdges() ? Scene::boxOf(tile) : QSizeF();
	tile.capturedPast.borders.box = {std::lround(box.width()), std::lround(box.height())};
	if (!tile.capture->take(this->device.Get(), graphics().context.Get(), tile.capturedSurface, tile.capturedSize, accept,
	                        tile.opening ? &tile.capturedLook : nullptr, &tile.capturedPast.borders))
		return false;
	if (diagnosticsEnabled())
		qCDebug(logDwindleScene) << "Dwindle capture copy took" << (counter() - took) * 1000000 / frequency() << "us";
	if (previous.cx > 0 && (previous.cx != tile.capturedSize.cx || previous.cy != tile.capturedSize.cy)) {
		qCDebug(logDwindleScene) << "Dwindle capture resized" << window << tile.capturedSize.cx << "x"
		                         << tile.capturedSize.cy << "at" << (took - tile.start) * 1000 / frequency() << "ms";
	}
	if (!this->attachCaptured(tile)) return false;
	Scene::syncCapturedAlpha(tile, window);
	if ((previous.cx != tile.capturedSize.cx || previous.cy != tile.capturedSize.cy || tile.capturedScale == nullptr)
	    && !this->stretchCaptured(tile))
		return false;
	if (tile.visibleContent != tile.captured.Get() && !tile.waitingForSize && tile.closeSourceUntil == 0
	    && (tile.visibleContent == tile.liveFrame.Get()
	        || (tile.retained != nullptr && tile.visibleContent == tile.retained.Get()))) {
		if (!this->setTileContent(tile, tile.captured.Get())) return false;
		qCDebug(logDwindleScene) << "Dwindle capture shown" << window << tile.capturedSize.cx << "x"
		                         << tile.capturedSize.cy << "after" << (counter() - tile.start) * 1000 / frequency() << "ms";
	}
	return true;
}

void Scene::retainMoving(Tile& tile, HWND window, const QRect& target, qint64 now, QImage& screen) {
	if (tile.target.isEmpty() || tile.holdsPlacement || tile.retained != nullptr || tile.waitingForSize || tile.closeSourceUntil != 0
	    || tile.visibleContent != tile.liveFrame.Get() || tile.opacityAt(now) < 0.999f
	    || (tile.popStart != 0 && now - tile.popStart < dwindle::animations().popIn.seconds * frequency()))
		return;
	const auto box = tile.at(now).toRect();
	if (box.size() == target.size() || box.isEmpty() || !this->work.contains(box)) return;
	const auto overlapping = std::ranges::any_of(this->tiles, [&tile, &box, now](const auto& other) {
		return other.second.get() != &tile && other.second->at(now).toRect().intersects(box);
	});
	if (overlapping || !isUncovered(this->host, box, nullptr, false)) {
		qCDebug(logDwindleScene) << "Dwindle stretch without moving frame" << window << "overlapping" << overlapping;
		return;
	}
	if (screen.isNull()) screen = captureWorkspace(this->work);
	if (screen.isNull()) return;
	const auto surface = this->upload(screen.copy(box.translated(-this->work.topLeft())));
	ComPtr<IDCompositionVisual> visual;
	if (surface == nullptr || FAILED(this->device->CreateVisual(visual.GetAddressOf()))
	    || FAILED(visual->SetContent(surface.Get())))
		return;
	tile.retained = std::move(visual);
	tile.retainedScale.Reset();
	tile.retainedSize = box.size();
	tile.retainedLevel = tile.shade.muted ? 0.0f : tile.shade.level.now();
	qCDebug(logDwindleScene) << "Dwindle stretch keeps moving frame" << window << box;
}

bool Scene::goLiveWhenRepainted(Tile& tile, HWND window) {
	if (tile.retained == nullptr || tile.visibleContent != tile.retained.Get()) return false;
	const auto actual = frame(window).size();
	if (actual.isEmpty() || tile.source.sourceCrop.size() != actual) return false;
	if (!this->setTileContent(tile, tile.liveFrame.Get())) return false;
	qCDebug(logDwindleScene) << "Dwindle stretch goes live" << window << actual << "after"
	                         << (counter() - tile.start) * 1000 / frequency() << "ms";
	tile.retained.Reset();
	tile.retainedScale.Reset();
	tile.retainedSize = {};
	return true;
}

bool Scene::alignLiveReflow(Tile& tile) {
	if (DwindleScene::stretchesContent() || !tile.closingReflow || tile.liveSize.isEmpty()) return true;
	const auto target = QRectF(tile.target);
	const auto right = std::abs(target.left() - tile.from.left())
	                   > std::abs(target.right() - tile.from.right());
	const auto bottom = std::abs(target.top() - tile.from.top())
	                    > std::abs(target.bottom() - tile.from.bottom());
	const auto offset = [](bool anchored, double extent, int pixels) {
		return anchored ? static_cast<float>(std::max(0.0, extent - pixels)) : 0.0f;
	};
	return this->animate(offset(right, tile.from.width(), tile.liveSize.width()),
	                     offset(right, target.width(), tile.liveSize.width()), tile.start,
	                     [&tile](auto value) { return tile.liveFrame->SetOffsetX(value); })
	    && this->animate(offset(bottom, tile.from.height(), tile.liveSize.height()),
	                     offset(bottom, target.height(), tile.liveSize.height()), tile.start,
	                     [&tile](auto value) { return tile.liveFrame->SetOffsetY(value); });
}

void Scene::retain(Tile& tile, const DwindleTile& placement, const QImage& before, bool dimmed) {
	if (before.isNull()) return;
	if (placement.previous.isEmpty()
	    || placement.previous.size() == placement.target.size()
	    || !this->work.contains(placement.previous) || frame(placement.window) != placement.previous
	    || !isUncovered(placement.window, placement.previous, this->host, !DwindleScene::stretchesContent())) {
		if (DwindleScene::stretchesContent())
			qCDebug(logDwindleScene) << "Dwindle stretch without last frame" << placement.window
			                         << "picture" << !before.isNull() << "previous" << placement.previous
			                         << "frame" << frame(placement.window) << "target" << placement.target;
		return;
	}
	if (DwindleScene::stretchesContent())
		qCDebug(logDwindleScene) << "Dwindle stretch keeps last frame" << placement.window << placement.previous;

	const auto old = placement.previous.translated(-this->work.topLeft());
	const auto surface = this->upload(before.copy(old));
	ComPtr<IDCompositionVisual> visual;
	if (surface != nullptr && SUCCEEDED(this->device->CreateVisual(visual.GetAddressOf()))
	    && SUCCEEDED(visual->SetContent(surface.Get()))) {
		tile.retained = std::move(visual);
		tile.retainedSize = old.size();
		tile.retainedLevel = dimmed ? InactiveDim::levelOf(placement.window).now() : 0.0f;
	}
}

bool Scene::retainedVisible(Tile& tile, bool visible) {
	if (tile.retained == nullptr || tile.waitingForSize || tile.closeSourceUntil != 0) return false;
	auto* content = visible ? tile.retained.Get() : tile.liveFrame.Get();
	return tile.visibleContent != content && this->setTileContent(tile, content);
}

bool Scene::pop(Tile& tile, const QRect& target, qint64 now, bool closing, float initialOpacity) {
	tile.from = target;
	tile.target = target;
	tile.radiusFrom = tile.radius;
	tile.start = now;
	tile.popStart = closing ? 0 : now;
	tile.fadingIn = !closing && initialOpacity < 1.0f;
	tile.fadeStart = now;
	const auto local = target.translated(-this->work.topLeft());
	const auto radius = static_cast<float>(
	    std::min({double(tile.radius), target.width() / 2.0, target.height() / 2.0})
	);
	if (tile.blurVisual != nullptr
	    && (FAILED(tile.blurVisual->SetOffsetX(static_cast<float>(-local.x())))
	        || FAILED(tile.blurVisual->SetOffsetY(static_cast<float>(-local.y())))))
		return false;
	if (FAILED(tile.container->SetOffsetX(static_cast<float>(local.x())))
	    || FAILED(tile.container->SetOffsetY(static_cast<float>(local.y())))
	    || FAILED(tile.clip->SetRight(static_cast<float>(target.width())))
	    || FAILED(tile.clip->SetBottom(static_cast<float>(target.height())))
	    || FAILED(tile.clip->SetTopLeftRadiusX(radius)) || FAILED(tile.clip->SetTopLeftRadiusY(radius))
	    || FAILED(tile.clip->SetTopRightRadiusX(radius)) || FAILED(tile.clip->SetTopRightRadiusY(radius))
	    || FAILED(tile.clip->SetBottomLeftRadiusX(radius)) || FAILED(tile.clip->SetBottomLeftRadiusY(radius))
	    || FAILED(tile.clip->SetBottomRightRadiusX(radius))
	    || FAILED(tile.clip->SetBottomRightRadiusY(radius))
	    || FAILED(this->device->CreateScaleTransform(tile.pop.ReleaseAndGetAddressOf()))
	    || FAILED(tile.pop->SetCenterX(target.width() / 2.0f))
	    || FAILED(tile.pop->SetCenterY(target.height() / 2.0f))
	    || FAILED(this->device->CreateEffectGroup(tile.fade.ReleaseAndGetAddressOf())))
		return false;
	const auto& pop = dwindle::animations();
	const auto& motion = closing ? pop.popOut : pop.popIn;
	const auto& fading = closing ? pop.fadeOut : pop.fadeIn;
	const auto edgeX = target.width() > 0 ? 5.0 / target.width() : 1.0;
	const auto edgeY = target.height() > 0 ? 5.0 / target.height() : 1.0;
	const auto smallX = static_cast<float>(closing ? (pop.popOutByPercent ? std::max(pop.popOutScaleX, edgeX) : pop.popOutScaleX)
	                                               : (pop.popInByPercent ? std::max(pop.popInScaleX, edgeX) : pop.popInScaleX));
	const auto smallY = static_cast<float>(closing ? (pop.popOutByPercent ? std::max(pop.popOutScaleY, edgeY) : pop.popOutScaleY)
	                                               : (pop.popInByPercent ? std::max(pop.popInScaleY, edgeY) : pop.popInScaleY));
	return this->animate(closing ? 1.0f : smallX, closing ? smallX : 1.0f, now,
	                     [&tile](auto value) { return tile.pop->SetScaleX(value); }, motion.seconds, motion.curve)
	    && this->animate(closing ? 1.0f : smallY, closing ? smallY : 1.0f, now,
	                     [&tile](auto value) { return tile.pop->SetScaleY(value); }, motion.seconds, motion.curve)
	    && this->animate(initialOpacity, closing ? 0.0f : 1.0f, now,
	                     [&tile](auto value) { return tile.fade->SetOpacity(value); }, fading.seconds, fading.curve)
	    && SUCCEEDED(tile.container->SetTransform(tile.pop.Get()))
	    && this->shareFade(tile)
	    && this->stretchLive(tile) && this->stretchCaptured(tile);
}

// Opens a window as Hyprland does: its box grows from where the style starts it, with its content stretched to
// it, while the corners keep their radius and the blurred background behind stays where it is.
bool Scene::open(Tile& tile, const QRect& target, qint64 now, float initialOpacity, std::optional<float> cornerRadius) {
	const auto& animations = dwindle::animations();
	const auto start = hyprWindowMotion(animations.popInStyle, {}, QRectF(target), QRectF(this->work), false).from;
	tile.popStart = 0;
	tile.motion = animations.popIn;
	tile.opensUntil = now + static_cast<qint64>(animations.popIn.seconds * frequency());
	tile.start = 0;
	tile.radiusFrom = tile.radius;
	tile.fadingIn = initialOpacity < 1.0f;
	tile.fadeStart = now;
	return this->animate(initialOpacity, 1.0f, now, [&tile](auto value) { return tile.fade->SetOpacity(value); },
	                     animations.fadeIn.seconds, animations.fadeIn.curve)
	    && this->update(tile, start, target, now, cornerRadius);
}

bool Scene::update(Tile& tile, const QRectF& origin, const QRect& target, qint64 now,
                   std::optional<float> cornerRadius) {
	if (tile.pop != nullptr
	    && (!this->animate(origin.width() / 2.0f, target.width() / 2.0f, now,
	                       [&tile](auto value) { return tile.pop->SetCenterX(value); })
	        || !this->animate(origin.height() / 2.0f, target.height() / 2.0f, now,
	                          [&tile](auto value) { return tile.pop->SetCenterY(value); })))
		return false;
	const auto opening = now < tile.opensUntil;
	if (!opening && !tile.leaving) tile.motion = dwindle::animations().move;
	const auto move = [this, &tile, now](double from, double to, auto setter) {
		return this->animate(static_cast<float>(from), static_cast<float>(to), now, setter, tile.motion.seconds, tile.motion.curve);
	};
	tile.radiusFrom = cornerRadius == 0.0f ? 0.0f : tile.radiusAt(now);
	tile.radius = cornerRadius.value_or(tile.radius);
	if (cornerRadius && tile.radiusFrom != tile.radius)
		qCDebug(logDwindleScene) << "Dwindle fullscreen corner radius" << tile.radiusFrom << "to" << tile.radius;
	tile.from = origin;
	tile.target = target;
	tile.start = now;
	if (DwindleScene::stretchesContent()) {
		if (tile.captured != nullptr && tile.visibleContent == tile.captured.Get()) {
			if (!this->stretchCaptured(tile)) return false;
		} else if (tile.retained != nullptr && !tile.waitingForSize && tile.closeSourceUntil == 0
		    && (!this->stretchRetained(tile) || !this->setTileContent(tile, tile.retained.Get())))
			return false;
	} else if (tile.retainedSize.width() >= origin.width() - 1
	    && tile.retainedSize.height() >= origin.height() - 1
	    && (tile.target.width() < origin.width() - 1 || tile.target.height() < origin.height() - 1))
		this->retainedVisible(tile, true);
	const auto from = tile.from.translated(-this->work.topLeft());
	const auto to = tile.target.translated(-this->work.topLeft());
	const auto radius = [](float limit, const QRectF& box) {
		return static_cast<float>(std::min({double(limit), box.width() / 2, box.height() / 2}));
	};
	// A window opens from almost nothing with the corners it will have: they do not grow with it.
	const auto corner = [&move, fromRadius = radius(tile.radiusFrom, opening ? to : from),
	                     toRadius = radius(tile.radius, tile.leaving ? from : to)](auto setter) {
		return move(fromRadius, toRadius, setter);
	};
	const bool animated = this->alignLiveReflow(tile)
	    && corner([&tile](auto value) { return tile.clip->SetTopLeftRadiusX(value); })
	    && corner([&tile](auto value) { return tile.clip->SetTopLeftRadiusY(value); })
	    && corner([&tile](auto value) { return tile.clip->SetTopRightRadiusX(value); })
	    && corner([&tile](auto value) { return tile.clip->SetTopRightRadiusY(value); })
	    && corner([&tile](auto value) { return tile.clip->SetBottomLeftRadiusX(value); })
	    && corner([&tile](auto value) { return tile.clip->SetBottomLeftRadiusY(value); })
	    && corner([&tile](auto value) { return tile.clip->SetBottomRightRadiusX(value); })
	    && corner([&tile](auto value) { return tile.clip->SetBottomRightRadiusY(value); })
	    && (tile.blurVisual == nullptr
	        || (move(-from.x(), -to.x(), [&tile](auto value) { return tile.blurVisual->SetOffsetX(value); })
	            && move(-from.y(), -to.y(), [&tile](auto value) { return tile.blurVisual->SetOffsetY(value); })))
	    && move(from.x(), to.x(), [&tile](auto value) {
		    return tile.container->SetOffsetX(value);
	    })
	    && move(from.y(), to.y(), [&tile](auto value) {
		    return tile.container->SetOffsetY(value);
	    })
	    && move(from.width(), to.width(), [&tile](auto value) {
		    return tile.clip->SetRight(value);
	    })
	    && move(from.height(), to.height(), [&tile](auto value) {
		    return tile.clip->SetBottom(value);
	    });
	if (animated) this->syncMirrors(tile);
	return animated && this->stretchLive(tile);
}

void Scene::snapshotClose(HWND window) {
	if (DwindleScene::stretchesContent()) return;
	if (!IsWindowVisible(window) || IsIconic(window) || cloaked(window)) return;

	auto bounds = frame(window);
	auto radius = windowRadius(window);
	qCDebug(logDwindleScene) << "Dwindle close capture" << window << bounds << this->work;
	const auto now = counter();
	if (this->host != nullptr && IsWindowVisible(this->host)) {
		if (this->coveringHost() != nullptr) return;
		auto found = this->tiles.find(window);
		if (found == this->tiles.end()) return;
		const auto& tile = *found->second;
		const auto box = tile.at(now);
		const auto retained = tile.retained != nullptr && tile.visibleContent == tile.retained.Get();
		const auto size = retained ? tile.retainedSize : tile.liveSize;
		if (tile.waitingForSize || (tile.popStart != 0 && now - tile.popStart < dwindle::animations().popIn.seconds * frequency())
		    || size.width() < box.width() - 1 || size.height() < box.height() - 1
		    || std::ranges::any_of(this->tiles, [window, box, now](const auto& other) {
			    return other.first != window && other.second->at(now).intersects(box);
		    })
		    || std::ranges::any_of(this->closingTiles, [box](const auto& other) {
			    return box.intersects(QRectF(other.bounds));
		    }))
			return;
		bounds = box.toRect();
		radius = tile.radiusAt(now);
	}
	if (bounds.isEmpty() || !this->work.contains(bounds)) return;
	const auto uncovered = isUncovered(window, bounds, this->host);
	auto pixels = uncovered ? captureWorkspace(bounds) : captureWindowForClose(window, bounds.size());
	if (pixels.isNull()) {
		qCDebug(logDwindleScene) << "Dwindle close using silhouette" << window << "uncovered" << uncovered;
	} else {
		qCDebug(logDwindleScene) << "Dwindle close captured" << window << "uncovered" << uncovered;
	}

	rememberHiddenFrame(window, CloseFrame {pixels, bounds, radius, now});
	this->closeFrames.insert_or_assign(window, CloseFrame {std::move(pixels), bounds, radius, now});
	this->closeExpiry.start(static_cast<int>(CloseFrameLifetime * 1000));
}

void Scene::holdCloseSource(HWND window) {
	const auto found = this->tiles.find(window);
	if (found == this->tiles.end() || !this->ownsPlacement()) return;
	auto& tile = *found->second;
	if (DwindleScene::stretchesContent()) {
		if (this->seedCapture(tile, window)) this->device->Commit();
		return;
	}
	if (tile.closeSourceUntil != 0) return;
	const auto now = counter();
	const auto snapshot = this->closeFrames.find(window);
	const auto bounds = tile.at(now);
	auto held = false;
	if (snapshot != this->closeFrames.end()) {
		const auto& pixels = snapshot->second.pixels;
		if (pixels.width() >= bounds.width() - 1 && pixels.height() >= bounds.height() - 1) {
			auto surface = this->upload(pixels);
			held = surface != nullptr
			    && SUCCEEDED(this->device->CreateVisual(tile.closeSource.GetAddressOf()))
			    && SUCCEEDED(tile.closeSource->SetContent(surface.Get()))
			    && this->setTileContent(tile, tile.closeSource.Get());
		}
	}
	if (!held && !this->attachPlaceholder(tile)) return;
	tile.closeSourceUntil = now + static_cast<qint64>(CloseSourceHold * frequency());
	this->device->Commit();
}

void Scene::acceptCachedClose(HWND window, CloseFrame frame) {
	auto existing = this->closeFrames.find(window);
	if (existing != this->closeFrames.end()) {
		if (!existing->second.pixels.isNull()) return;
		existing->second.pixels = std::move(frame.pixels);
	} else {
		this->closeFrames.emplace(window, std::move(frame));
	}
	this->closeExpiry.start(static_cast<int>(CloseFrameLifetime * 1000));
}

bool Scene::hasClosingTile() const {
	const auto now = counter();
	return std::ranges::any_of(this->closeFrames, [now](const auto& entry) {
		return now - entry.second.captured <= CloseFrameLifetime * frequency()
		    && entry.second.ready(entry.first);
	}) || std::ranges::any_of(this->tiles, [](const auto& entry) {
		return !IsWindowVisible(entry.first) && !IsIconic(entry.first);
	});
}

bool Scene::startCloseVisual(HWND window, std::unique_ptr<Tile> tile, const QRect& bounds,
                             qint64 now, float opacity) {
	if (!this->pop(*tile, bounds, now, true, opacity)
	    || FAILED(this->root->AddVisual(tile->container.Get(), FALSE, nullptr)))
		return false;

	const auto end = now + static_cast<qint64>(std::max(dwindle::animations().popOut.seconds, dwindle::animations().fadeOut.seconds) * frequency());
	this->closingTiles.push_back({std::move(tile), bounds, end});
	qCDebug(logDwindleScene) << "Animating Dwindle close" << window << bounds;
	return true;
}

void Scene::closeVisibleTile(HWND window, const Tile& tile) {
	if (IsWindowVisible(window) || IsIconic(window)) return;
	const auto now = counter();
	const auto bounds = tile.shownAt(now).toRect();
	// One that never came to be seen has nothing to leave.
	if (tile.opening) {
		this->closeFrames.erase(window);
		return;
	}
	if (bounds.isEmpty() || !this->work.contains(bounds)) return;

	auto opacity = tile.opacityAt(now);
	if (tile.fadingIn && tile.opacityStart == 0) {
		const auto& fading = dwindle::animations().fadeIn;
		const auto progress = static_cast<double>(now - tile.fadeStart) / (fading.seconds * frequency());
		opacity = static_cast<float>(dwindle::ease(progress, fading.curve));
	}
	if (opacity <= 0.0f) {
		this->closeFrames.erase(window);
		return;
	}
	if (DwindleScene::stretchesContent()) {
		auto& close = this->closeFrames.try_emplace(window, CloseFrame {{}, bounds, tile.radius, now}).first->second;
		close.bounds = bounds;
		close.radius = tile.radiusAt(now);
		close.captured = now;
		close.opacity = opacity;
		close.blurred = tile.blurVisual != nullptr;
		close.floating = tile.floating;
		close.opening = now < tile.opensUntil && tile.start < tile.opensUntil;
		if (tile.captured != nullptr) {
			close.surface = tile.capturedSurface;
			close.size = tile.capturedSize;
			close.borders = tile.capturedPast.borders;
			close.alpha = tile.capturedAlpha >= 0.0f ? tile.capturedAlpha : 1.0f;
		}
		return;
	}
	if (auto close = this->closeFrames.find(window); close != this->closeFrames.end()) {
		close->second.bounds = bounds;
		close->second.opacity = opacity;
		return;
	}
	this->closeFrames.emplace(window, CloseFrame {{}, bounds, tile.radius, now, opacity});
}

bool Scene::attachCloseContent(Tile& tile, const CloseFrame& close) {
	if (close.pixels.width() < close.bounds.width() || close.pixels.height() < close.bounds.height())
		return this->attachPlaceholder(tile);
	auto content = this->upload(close.pixels);
	return content != nullptr ? SUCCEEDED(tile.body->SetContent(content.Get()))
	                          : this->attachPlaceholder(tile);
}

// Hyprland keeps the blur behind a closing window longer than the window itself: with the square root of its opacity.
bool Scene::fadeLeavingBlur(Tile& tile, float from, qint64 now) {
	if (tile.blurVisual == nullptr) return true;
	const auto& motion = dwindle::animations().fadeOut;
	ComPtr<IDCompositionEffectGroup> fade;
	if (FAILED(this->device->CreateEffectGroup(fade.GetAddressOf())) || FAILED(tile.blurVisual->SetEffect(fade.Get()))) return false;
	if (motion.seconds <= 0) return SUCCEEDED(fade->SetOpacity(0.0f));
	ComPtr<IDCompositionAnimation> animation;
	LARGE_INTEGER begin {};
	begin.QuadPart = now;
	if (FAILED(this->device->CreateAnimation(animation.GetAddressOf())) || FAILED(animation->SetAbsoluteBeginTime(begin))) return false;
	constexpr auto steps = 48;
	const auto at = [&motion, from](int step) {
		const auto opacity = from * (1.0 - dwindle::ease(static_cast<double>(step) / steps, motion.curve));
		return std::sqrt(std::clamp(opacity, 0.0, 1.0));
	};
	for (auto step = 0; step < steps; ++step) {
		const auto value = at(step);
		if (FAILED(animation->AddCubic(motion.seconds * step / steps, static_cast<float>(value),
		                               static_cast<float>((at(step + 1) - value) * steps / motion.seconds), 0.0f, 0.0f)))
			return false;
	}
	return SUCCEEDED(animation->End(motion.seconds, 0.0f)) && SUCCEEDED(fade->SetOpacity(animation.Get()));
}

// Closes a window the way it opened: its box shrinks to where the style of windowsOut takes it, with its
// content stretched to it, the corners kept and the blurred background still, while all of it fades.
bool Scene::addLeavingTile(HWND window, const CloseFrame& close, qint64 now) {
	auto leaving = std::make_unique<Tile>();
	auto& tile = *leaving;
	tile.radius = tile.radiusFrom = close.radius;
	tile.floating = close.floating;
	if (FAILED(this->device->CreateVisual(tile.container.GetAddressOf()))
	    || FAILED(this->device->CreateRectangleClip(tile.clip.GetAddressOf()))
	    || FAILED(tile.clip->SetLeft(0.0f)) || FAILED(tile.clip->SetTop(0.0f))
	    || FAILED(tile.container->SetClip(tile.clip.Get()))
	    || FAILED(this->device->CreateEffectGroup(tile.fade.GetAddressOf())) || !this->makeBody(tile))
		return false;
	// The blur it had while open, so it goes on from that same picture: a live one would start out empty for a frame.
	if (close.blurred && this->backdropWindow != nullptr) this->attachBlur(tile, this->blursLive(close.floating));
	tile.capturedSurface = close.surface != nullptr
	                         ? close.surface
	                         : LiveCapture::paint(this->device.Get(), graphics().context.Get(), close.texture.Get(), close.size);
	if (tile.capturedSurface != nullptr) {
		tile.capturedSize = close.size;
		tile.capturedPast.borders = close.borders;
		if (!this->attachCaptured(tile) || FAILED(tile.capturedFade->SetOpacity(close.alpha))
		    || !this->setTileContent(tile, tile.captured.Get()))
			return false;
	}
	const auto& animations = dwindle::animations();
	const auto goal = hyprWindowMotion(animations.popOutStyle, {}, QRectF(close.bounds), QRectF(this->work), true).to;
	tile.leaving = true;
	tile.leavingSize = close.bounds.size();
	if (close.size.cx > 0 && close.size.cy > 0) {
		const auto scale = [stretches = !Scene::expandsEdges(), opening = close.opening](int box, LONG size) {
			const auto by = box / static_cast<double>(size);
			return (by < 1.0 ? opening : stretches) ? by : 1.0;
		};
		tile.leavingScale = {scale(close.bounds.width(), close.size.cx), scale(close.bounds.height(), close.size.cy)};
	}
	tile.motion = animations.popOut;
	if (!this->animate(close.opacity, 0.0f, now, [&tile](auto value) { return tile.fade->SetOpacity(value); },
	                   animations.fadeOut.seconds, animations.fadeOut.curve)
	    || !this->fadeLeavingBlur(tile, close.opacity, now)
	    || !this->update(tile, QRectF(close.bounds), goal.toRect(), now, std::nullopt)
	    || FAILED(this->root->AddVisual(tile.container.Get(), FALSE, nullptr)))
		return false;
	// Once it has faded there is nothing left to see, however long its box still takes.
	const auto end = now + static_cast<qint64>((animations.fadeOut.seconds > 0 ? animations.fadeOut.seconds : 0.0) * frequency());
	qCDebug(logDwindleScene) << "Closing" << window << close.bounds << "to" << goal << "picture"
	                         << (close.surface != nullptr ? "scene" : close.texture != nullptr ? "kept" : "none")
	                         << "blur" << (tile.blurVisual == nullptr ? "none" : tile.liveBlur != nullptr ? "live" : "from the picture")
	                         << "alpha" << close.alpha << "opacity" << close.opacity;
	this->closingTiles.push_back({std::move(leaving), close.bounds, end});
	return true;
}

bool Scene::addClosingTiles(qint64 now) {
	bool added = false;
	for (auto it = this->closeFrames.begin(); it != this->closeFrames.end();) {
		const auto& [hwnd, close] = *it;
		if (now - close.captured > CloseFrameLifetime * frequency()) {
			it = this->closeFrames.erase(it);
			continue;
		}
		if (!close.ready(hwnd)) {
			++it;
			continue;
		}
		if (DwindleScene::stretchesContent()) {
			added |= this->addLeavingTile(hwnd, close, now);
			keptPictures().erase(hwnd);
			it = this->closeFrames.erase(it);
			continue;
		}

		auto tile = std::make_unique<Tile>();
		tile->radius = close.radius;
		if (SUCCEEDED(this->device->CreateVisual(tile->container.GetAddressOf()))
		    && SUCCEEDED(this->device->CreateRectangleClip(tile->clip.GetAddressOf()))
		    && SUCCEEDED(tile->clip->SetLeft(0.0f)) && SUCCEEDED(tile->clip->SetTop(0.0f))
		    && SUCCEEDED(tile->container->SetClip(tile->clip.Get()))
		    && SUCCEEDED(this->device->CreateEffectGroup(tile->fade.GetAddressOf())) && this->makeBody(*tile)
		    && this->attachCloseContent(*tile, close))
			added |= this->startCloseVisual(hwnd, std::move(tile), close.bounds, now, close.opacity);
		it = this->closeFrames.erase(it);
	}
	return added;
}

bool Scene::removeFinishedClosingTiles(qint64 now) {
	return std::erase_if(this->closingTiles, [this, now](const ClosingTile& close) {
		return now >= close.end && SUCCEEDED(this->root->RemoveVisual(close.tile->container.Get()));
	}) != 0;
}

void Scene::publishDragScene() const {
	DragScene scene {this->visibleWork, {}};
	scene.tiles.reserve(static_cast<qsizetype>(this->tiles.size()));
	for (const auto& [hwnd, tile]: this->tiles) {
		scene.tiles.append(DragTile {hwnd, *tile, tile->order});
	}
	std::ranges::sort(scene.tiles, std::greater {}, &DragTile::order);
	auto& registry = dragScenes();
	auto lock = std::lock_guard(registry.mutex);
	registry.byHost.insert_or_assign(this->host, std::move(scene));
}

QRect Scene::frameForDrag(HWND window) const {
	const auto found = this->tiles.find(window);
	if (this->host == nullptr || !IsWindowVisible(this->host) || found == this->tiles.end()) return {};
	return found->second->shownAt(counter()).toRect();
}

// As in Hyprland, the panels stay over the window that goes fullscreen while they fade, and fade back in over it as it
// leaves, with the dot's fadeLayers and whatever animation of their own they have. These are live copies: the real
// ones are behind, and take over where they are as the scene goes.
bool Scene::fadePanels(bool fullscreen, qint64 now, bool instant) {
	if (this->panelGroup != nullptr && FAILED(this->root->RemoveVisual(this->panelGroup.Get()))) return false;
	const auto returning = PanelStack::instance()->returningPanels(this->monitor);
	if (!fullscreen && returning.isEmpty()) {
		this->dropPanels();
		return true;
	}
	const auto& fading = dwindle::animations().fadeLayers;
	const auto target = fullscreen ? 0.0f : 1.0f;
	if (this->panelGroup == nullptr) {
		if (fullscreen && (instant || fading.seconds <= 0)) return true;
		const auto windows = fullscreen ? PanelStack::instance()->panelsOverFullscreen(this->monitor) : returning;
		if (windows.isEmpty()) return true;
		this->panelTarget = 1.0f - target;
		this->panelStart = 0;
		if (FAILED(this->device->CreateVisual(this->panelGroup.GetAddressOf()))
		    || FAILED(this->device->CreateEffectGroup(this->panelFade.ReleaseAndGetAddressOf()))
		    || FAILED(this->panelFade->SetOpacity(this->panelTarget))
		    || FAILED(this->panelGroup->SetEffect(this->panelFade.Get())))
		{
			this->dropPanels();
			return false;
		}
		for (auto* window: windows) {
			const auto bounds = frame(window);
			const auto shown = bounds.intersected(this->work);
			if (shown.isEmpty()) continue;
			auto panel = std::make_unique<Thumbnail>();
			if (!this->addSource(*panel, window, shown.translated(-bounds.topLeft()))
			    || FAILED(panel->visual->SetOffsetX(static_cast<float>(shown.x() - this->work.x())))
			    || FAILED(panel->visual->SetOffsetY(static_cast<float>(shown.y() - this->work.y())))
			    || FAILED(this->panelGroup->AddVisual(panel->visual.Get(), FALSE, nullptr)))
				continue;
			this->panelCopies.push_back(std::move(panel));
		}
	}
	if (this->panelTarget != target) {
		// Cut short, it goes on from where it is.
		auto from = this->panelTarget;
		if (this->panelStart != 0 && fading.seconds > 0) {
			const auto progress = static_cast<double>(now - this->panelStart) / (fading.seconds * frequency());
			from = std::lerp(this->panelFrom, this->panelTarget, static_cast<float>(dwindle::ease(progress, fading.curve)));
		}
		if (!this->animate(from, target, now, [this](auto value) { return this->panelFade->SetOpacity(value); },
		                   fading.seconds, fading.curve))
			return false;
		this->panelFrom = from;
		this->panelTarget = target;
		this->panelStart = now;
		qCDebug(logDwindleScene) << "Fading" << this->panelCopies.size() << "panels over the windows from" << from << "to"
		                         << target << "in" << fading.seconds << "s";
	}
	return SUCCEEDED(this->root->AddVisual(this->panelGroup.Get(), FALSE, nullptr));
}

void Scene::dropPanels() {
	this->panelGroup.Reset();
	this->panelFade.Reset();
	this->panelCopies.clear();
}

bool Scene::matches(const QList<DwindleTile>& plan) const {
	if (plan.size() != static_cast<qsizetype>(this->tiles.size())) return false;
	return std::all_of(plan.begin(), plan.end(), [this](const auto& placement) {
		auto it = this->tiles.find(placement.window);
		return it != this->tiles.end() && it->second->goal() == placement.target
		    && it->second->fullscreen == placement.fullscreen
		    && (!placement.cornerRadius || it->second->radius == *placement.cornerRadius);
	});
}

bool Scene::show(QList<DwindleTile> plan, const QRect& layoutWork, HWND focused, bool instant) {
	if (!this->prepare(plan)) return false;
	if (!this->showFront()) return false;
	this->muteUnderlay(false);
	for (auto& [hwnd, tile]: this->tiles) {
		this->syncShade(tile->shade, hwnd);
		Scene::syncAlpha(tile->source, hwnd);
	}
	for (auto& [hwnd, under]: this->underlay) {
		this->syncShade(under->shade, hwnd);
		Scene::syncAlpha(under->source, hwnd);
	}
	if (this->dim != nullptr) {
		auto* scratchpad = Scratchpad::instance();
		for (auto it = this->underlay.begin(); it != this->underlay.end();) {
			if (IsWindowVisible(it->first) && !scratchpad->containsWindow(it->first)) {
				++it;
				continue;
			}
			if (FAILED(this->root->RemoveVisual(it->second->source.visual.Get()))
			    || FAILED(this->root->RemoveVisual(it->second->frame.Get())))
				return false;
			if (it->second->blurContainer != nullptr) this->root->RemoveVisual(it->second->blurContainer.Get());
			it = this->underlay.erase(it);
		}
	}
	const auto continuing = !this->tiles.empty();
	if (this->focused != focused) {
		if (this->focused != nullptr) {
			if (!this->raise()) return false;
		}
		this->focused = focused;
	}
	if (this->handoffFrame != nullptr) {
		if (FAILED(this->root->RemoveVisual(this->handoffFrame.Get()))) return false;
		this->handoffFrame.Reset();
	}
	plan.removeIf([](const DwindleTile& tile) { return !IsWindowVisible(tile.window); });
	for (auto it = this->tiles.begin(); it != this->tiles.end();) {
		auto present = std::any_of(plan.begin(), plan.end(), [hwnd = it->first](const auto& tile) {
			return tile.window == hwnd;
		});
		if (present) {
			++it;
			continue;
		}
		if (FAILED(this->root->RemoveVisual(it->second->container.Get()))) return false;
		this->closeVisibleTile(it->first, *it->second);
		if (releaser()) releaser()({it->first});
		it = this->tiles.erase(it);
	}
	// Where windows stretch, their live copies do from the start, and hold still until the captures take over.
	const auto needFrame = !DwindleScene::stretchesContent() && this->tiles.empty() && std::ranges::any_of(plan, [](const auto& tile) {
		return !tile.previous.isEmpty() && tile.previous.size() != tile.target.size();
	});
	this->beforeDimmed = InactiveDim::instance()->showing();
	const auto beforeFrame = counter();
	const auto before = needFrame ? captureWorkspace(this->work) : QImage();
	if (needFrame) qCDebug(logDwindleScene) << "Picture of the screen took" << (counter() - beforeFrame) * 1000.0 / frequency() << "ms";
	if (!this->coverFrame.isNull()) {
		for (const auto& placement: plan) {
			auto found = this->tiles.find(placement.window);
			if (found == this->tiles.end()) continue;
			auto& tile = *found->second;
			if (tile.target.isEmpty() || tile.retained != nullptr || tile.from != QRectF(tile.target)) continue;
			this->retain(tile, {placement.window, tile.target, placement.target, true}, this->coverFrame, true);
		}
	}
	if (DwindleScene::stretchesContent() && continuing && !this->awaitingPictures) {
		const auto now = counter();
		QImage screen;
		for (const auto& placement: plan) {
			auto found = this->tiles.find(placement.window);
			if (found == this->tiles.end() || found->second->goal() == placement.target) continue;
			this->retainMoving(*found->second, placement.window, placement.target, now, screen);
		}
	}
	this->picturesOpenings = DwindleScene::stretchesContent() && focused == nullptr
	    && std::ranges::all_of(plan, [](const auto& tile) { return tile.fullscreen == DwindleFullscreen::None; });
	const auto picturing = this->awaitingPictures;
	auto newOpenings = false;
	for (auto placement = plan.begin(); placement != plan.end();) {
		auto [it, added] = this->tiles.try_emplace(placement->window);
		if (added) {
			it->second = std::make_unique<Tile>();
			it->second->order = ++this->lastTileOrder;
			auto& tile = *it->second;
			if (!this->addTile(tile, *placement, before) || !this->addDiagnosticMarker(tile)) {
				if (IsWindowVisible(placement->window)) {
					qCDebug(logDwindleScene) << "Could not attach tile" << placement->window;
					return false;
				}
				if (tile.container != nullptr) this->root->RemoveVisual(tile.container.Get());
				this->tiles.erase(it);
				placement = plan.erase(placement);
				continue;
			}
			newOpenings |= tile.opening;
		}
		++placement;
	}
	const auto fresh = !IsWindowVisible(this->host);
	const auto workBefore = this->visibleWork;
	this->visibleWork = fresh ? layoutWork : this->visibleWork.united(layoutWork);
	for (const auto& placement: plan) {
		this->visibleWork = this->visibleWork.united(placement.previous.intersected(this->work));
		this->visibleWork = this->visibleWork.united(placement.target.intersected(this->work));
	}
	const auto clip = this->visibleWork.translated(-this->work.topLeft());
	const D2D_RECT_F bounds {
	    static_cast<float>(clip.x()), static_cast<float>(clip.y()),
	    static_cast<float>(clip.x() + clip.width()), static_cast<float>(clip.y() + clip.height()),
	};
	if (FAILED(this->root->SetClip(bounds))) return false;
	const auto start = counter();
	const auto closing = this->addClosingTiles(start);
	const auto closingReflow = !this->closingTiles.empty();
	if (this->picturesOpenings && this->hasOpenings() && (newOpenings || picturing))
	{
		if (!this->fadePanels(false, start)) return false;
		return this->waitForPictures(plan, start, fresh);
	}
	this->awaitingPictures = false;
	QList<QRect> targets;
	targets.reserve(plan.size());
	QList<std::optional<QRectF>> origins(plan.size());
	QList<bool> movable(plan.size(), false);
	for (qsizetype i = 0; i < plan.size(); ++i) {
		const auto& placement = plan[i];
		const auto& tile = *this->tiles.at(placement.window);
		targets.append(placement.target);
		if (tile.opening) continue;
		if (!tile.target.isEmpty()) {
			origins[i] = tile.at(start);
		} else if (!placement.previous.isEmpty()) {
			origins[i] = placement.previous;
			movable[i] = !placement.settled;
		}
	}
	dwindle::dropStackedOrigins(origins, movable);
	for (qsizetype i = 0; i < plan.size(); ++i) {
		if (!movable[i] || origins[i].has_value()) continue;
		if (!this->awaitSize(*this->tiles.at(plan[i].window))) return false;
	}
	HWND fullscreen = nullptr;
	HWND leavingFullscreen = nullptr;
	for (qsizetype i = 0; i < plan.size(); ++i) {
		const auto& placement = plan[i];
		auto& tile = *this->tiles.at(placement.window);
		tile.fullscreen = placement.fullscreen;
		tile.floating = placement.floating;
		if (!this->blacken(tile, start, instant && !continuing)) return false;
		if (tile.fullscreen == DwindleFullscreen::Active) fullscreen = placement.window;
		if (tile.fullscreen == DwindleFullscreen::Leaving) leavingFullscreen = placement.window;
		if (!tile.target.isEmpty() && tile.goal() == placement.target
		    && (!placement.cornerRadius || tile.radius == *placement.cornerRadius))
			continue;
		auto scheduled = false;
		if (origins[i].has_value()) {
			tile.closingReflow |= closingReflow;
			tile.growth.reset();
			const auto grows = placement.target.width() > origins[i]->width() + 1 || placement.target.height() > origins[i]->height() + 1;
			if (DwindleScene::stretchesContent() && Scene::expandsEdges() && grows && !instant && placement.fullscreen == DwindleFullscreen::None
			    && tile.capture != nullptr && !tile.capture->failed() && tile.capturedSize.cx <= 0)
			{
				// The first time it has no animation to go on with: it stays where it is.
				if (tile.target.isEmpty() && !this->update(tile, *origins[i], origins[i]->toRect(), start, std::nullopt)) return false;
				tile.growth = {.target = placement.target, .cornerRadius = placement.cornerRadius, .since = start};
				continue;
			}
			scheduled = this->update(tile, *origins[i], placement.target, start, placement.cornerRadius);
		} else {
			const auto pictured = std::exchange(tile.opening, false);
			if (pictured && tile.captured != nullptr && !this->setTileContent(tile, tile.captured.Get())) return false;
			const auto opening = pictured || placement.previous.isEmpty();
			const auto from = opening && !pictured && layoutWork.contains(placement.openingFrame)
			                ? placement.openingFrame : placement.target;
			if (DwindleScene::stretchesContent() && from == placement.target)
				scheduled = this->open(tile, from, start, opening ? 0.0f : 1.0f, placement.cornerRadius);
			else
				scheduled = this->pop(tile, from, start, false, opening ? 0.0f : 1.0f);
			if (scheduled && from != placement.target) {
				scheduled = this->update(tile, QRectF(from), placement.target, start, placement.cornerRadius);
				qCDebug(logDwindleScene) << "Dwindle opening" << placement.window << from
				                         << "to" << placement.target;
			}
		}
		if (!scheduled) {
			qCDebug(logDwindleScene) << "Could not schedule tile" << placement.window;
			return false;
		}
	}
	auto* front = fullscreen != nullptr ? fullscreen
	              : this->focused != nullptr ? this->focused : leavingFullscreen;
	if (front == nullptr) front = this->activeTile();
	if (front != nullptr) {
		auto found = this->tiles.find(front);
		if (found == this->tiles.end()) return false;
		if (!this->raiseTile(*found->second)) return false;
	}
	auto* fadeAround = fullscreen != nullptr ? fullscreen : this->focused;
	for (auto& [hwnd, tile]: this->tiles) {
		const auto target = fadeAround != nullptr && hwnd != fadeAround ? 0.0f : 1.0f;
		if (!continuing && leavingFullscreen != nullptr && hwnd != leavingFullscreen)
			tile->opacityTarget = 0.0f;
		if (!continuing && instant && target == 0.0f) tile->opacityTarget = 0.0f;
		if (!continuing && tile->opacityTarget == 0.0f && target == 0.0f
		    && FAILED(tile->fade->SetOpacity(0.0f))) return false;
		if (tile->opacityTarget == target) continue;
		const auto opacity = tile->opacityAt(start);
		if (!this->animate(opacity, target, start, [&tile](auto value) {
		        return tile->fade->SetOpacity(value);
		    })) return false;
		tile->opacityFrom = opacity;
		tile->opacityTarget = target;
		tile->opacityStart = start;
	}
	this->fadeMirrors();
	this->syncLeavingMirrors();
	if (diagnosticsEnabled()) {
		for (const auto& placement: plan) {
			auto& tile = *this->tiles.at(placement.window);
			tile.diagnosticState = -1;
		}
	}
	if (plan.isEmpty() && !closing && this->closingTiles.empty()) {
		this->hide();
		return false;
	}
	const auto uncovering = !continuing && (leavingFullscreen != nullptr || (instant && fadeAround != nullptr));
	this->copyFloating(start, fadeAround, uncovering);
	if (!this->fadePanels(fullscreen != nullptr, start, instant && !continuing)) return false;
	this->syncPictures();
	if (!succeeded(this->device->Commit(), "Commit")) return false;
	if (fresh && instant && !continuing && this->focused != nullptr && this->focused == fadeAround)
		return this->holdNow();
	if (fresh && !this->raise()) return false;
	if (!fresh && this->visibleWork != workBefore && this->floor != nullptr && IsWindowVisible(this->floor)) this->layFloor();
	if (this->hideFloatsUnderReal(start)) this->device->Commit();
	this->publishDragScene();
	this->retries = 0;
	this->released = false;
	this->finishing = false;
	this->hurrying = false;
	this->idle.start(static_cast<int>((plan.isEmpty() ? std::max(dwindle::animations().popOut.seconds, dwindle::animations().fadeOut.seconds)
	                                                   : std::max({dwindle::animations().move.seconds, dwindle::animations().popIn.seconds, dwindle::animations().fadeIn.seconds,
	                                                               this->closingTiles.empty() ? 0.0 : dwindle::animations().fadeOut.seconds,
	                                                               this->panelGroup == nullptr ? 0.0 : dwindle::animations().fadeLayers.seconds}))
	                                  * 1000)
	                 + SettleMs);
	this->sample.start();
	keys::noteShown("tiles");
	qCDebug(logDwindleScene) << "Animating" << plan.size() << "tiles in" << this->work;
	return true;
}

HWND Scene::activeTile() const {
	auto* foreground = GetForegroundWindow();
	return this->tiles.contains(foreground) ? foreground : nullptr;
}

bool Scene::holdNow() {
	this->keepBarAbove();
	this->dropFloating();
	this->hideFront();
	if (this->hiddenFront != this->focused) return false;
	this->publishDragScene();
	this->retries = 0;
	this->released = true;
	this->finishing = false;
	this->hurrying = false;
	if (elevated::setWindowPos(this->host, this->focused, 0, 0, 0, 0,
	                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW) == FALSE)
		return false;
	this->idle.start(250);
	qCDebug(logDwindleScene) << "Covering the others under" << this->focused;
	return true;
}

void Scene::hideFront() {
	if (this->hiddenFront == this->focused) return;
	auto found = this->tiles.find(this->focused);
	if (found == this->tiles.end() || FAILED(found->second->fade->SetOpacity(0.0f))) return;
	if (found->second->fullscreen == DwindleFullscreen::Active && this->holdBlack == nullptr
	    && (!this->blackVisual(this->holdBlack) || FAILED(this->root->AddVisual(this->holdBlack.Get(), FALSE, nullptr))))
		this->holdBlack.Reset();
	this->muteUnderlay(true);
	if (SUCCEEDED(this->device->Commit())) this->hiddenFront = this->focused;
}

void Scene::syncHoldBlur() {
	auto* window = this->focused;
	const auto wanted = window != nullptr && this->holdBlack == nullptr && this->dim != nullptr && this->backdropWindow != nullptr
	                 && IsWindow(window) && IsWindowVisible(window)
	                 && hypr::optionValue(QStringLiteral("decoration:blur:xray")).toBool()
	                 && (GetPropW(window, L"qs.blur") != nullptr || HyprBlur::instance()->drawnElsewhere(window));
	if (!wanted) {
		this->dropHoldBlur();
		return;
	}
	if (this->holdBlur != nullptr && this->holdBlur->window != window) this->dropHoldBlur();
	if (this->holdBlur == nullptr) {
		auto blur = std::make_unique<HoldBlur>();
		ComPtr<IDCompositionDevice3> device3;
		if (FAILED(this->desktopDevice.As(&device3))
		    || !this->addSource(blur->source, this->backdropWindow, this->backdropCrop)
		    || FAILED(this->device->CreateVisual(blur->container.GetAddressOf()))
		    || FAILED(this->device->CreateRectangleClip(blur->clip.GetAddressOf()))
		    || FAILED(blur->container->SetClip(blur->clip.Get()))
		    || FAILED(this->device->CreateVisual(blur->blur.GetAddressOf()))
		    || FAILED(blur->blur->AddVisual(blur->source.visual.Get(), FALSE, nullptr))
		    || FAILED(device3->CreateGaussianBlurEffect(blur->effect.GetAddressOf()))
		    || FAILED(blur->effect->SetStandardDeviation(12.0f))
		    || FAILED(blur->effect->SetBorderMode(D2D1_BORDER_MODE_HARD))
		    || FAILED(blur->blur->SetEffect(blur->effect.Get()))
		    || FAILED(blur->container->AddVisual(blur->blur.Get(), FALSE, nullptr))
		    || FAILED(this->root->AddVisual(blur->container.Get(), FALSE, nullptr)))
		{
			qCDebug(logDwindleScene) << "Hold blur under" << window << "unavailable";
			return;
		}
		blur->window = window;
		this->holdBlur = std::move(blur);
		qCDebug(logDwindleScene) << "Hold blur under" << window;
	}
	auto& blur = *this->holdBlur;
	const auto rect = frame(window).translated(-this->work.topLeft());
	const auto radius = windowRadius(window);
	if (rect == blur.rect && radius == blur.radius) return;
	blur.rect = rect;
	blur.radius = radius;
	auto& clip = *blur.clip.Get();
	if (FAILED(clip.SetLeft(static_cast<float>(rect.left()))) || FAILED(clip.SetTop(static_cast<float>(rect.top())))
	    || FAILED(clip.SetRight(static_cast<float>(rect.left() + rect.width())))
	    || FAILED(clip.SetBottom(static_cast<float>(rect.top() + rect.height())))
	    || FAILED(clip.SetTopLeftRadiusX(radius)) || FAILED(clip.SetTopLeftRadiusY(radius))
	    || FAILED(clip.SetTopRightRadiusX(radius)) || FAILED(clip.SetTopRightRadiusY(radius))
	    || FAILED(clip.SetBottomLeftRadiusX(radius)) || FAILED(clip.SetBottomLeftRadiusY(radius))
	    || FAILED(clip.SetBottomRightRadiusX(radius)) || FAILED(clip.SetBottomRightRadiusY(radius)))
		return;
	this->device->Commit();
}

void Scene::dropHoldBlur() {
	if (this->holdBlur == nullptr) return;
	if (this->root != nullptr) this->root->RemoveVisual(this->holdBlur->container.Get());
	this->holdBlur.reset();
	if (this->device != nullptr) this->device->Commit();
}

bool Scene::showFront() {
	this->dropHoldBlur();
	if (this->holdBlack != nullptr) {
		this->root->RemoveVisual(this->holdBlack.Get());
		this->holdBlack.Reset();
	}
	auto* window = std::exchange(this->hiddenFront, nullptr);
	auto found = this->tiles.find(window);
	if (window == nullptr || found == this->tiles.end()) return true;
	if (FAILED(found->second->fade->SetOpacity(1.0f)) || FAILED(this->device->Commit())) return false;
	found->second->opacityFrom = 1.0f;
	found->second->opacityTarget = 1.0f;
	found->second->opacityStart = 0;
	DwmFlush();
	return true;
}

QList<HWND> Scene::floatingWindows(HWND cover) const {
	QList<HWND> windows;
	const auto special = this->dim != nullptr;
	auto* tracker = WindowTracker::instance();
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr && hwnd != this->backdropWindow;
	     hwnd = GetWindow(hwnd, GW_HWNDNEXT))
	{
		if (hwnd == this->host || isOwnProcessWindow(hwnd) || peeksEarly(hwnd) || hwnd == drag_stage::stagedWindow()) continue;
		const auto tile = this->tiles.find(hwnd);
		if (tile != this->tiles.end() && !tile->second->floating && hwnd != cover) continue;
		if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || IsZoomed(hwnd) || cloaked(hwnd)) continue;
		if (!special && (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0 && !floatsAboveTiles(hwnd))
			continue;
		auto* window = tracker->windowFor(hwnd);
		if (special != Scratchpad::holds(window)) continue;
		auto* owner = GetWindow(hwnd, GW_OWNER);
		const auto dialog = owner != nullptr && tracker->windowFor(GetAncestor(owner, GA_ROOTOWNER)) != nullptr
		                 && captioned(hwnd);
		if (window == nullptr && !dialog) continue;
		if (frame(hwnd).intersects(this->visibleWork)) windows.prepend(hwnd);
	}
	return windows;
}

void Scene::letGo(HWND window) {
	const auto found = this->tiles.find(window);
	if (found == this->tiles.end()) return;
	if (this->tiles.size() == 1) {
		this->hide();
		return;
	}
	this->root->RemoveVisual(found->second->container.Get());
	this->tiles.erase(found);
	this->pruneMirrors();
	this->device->Commit();
	qCDebug(logDwindleScene) << "Let go of" << window << "with" << this->tiles.size() << "left";
}

bool Scene::followFloating(HWND window, FloatingCopy& copy) {
	const auto bounds = frame(window);
	if (bounds.isEmpty()) return false;
	if (bounds == copy.shown && copy.source.sourceCrop.size() == bounds.size()) return true;
	const auto radius = windowRadius(window);
	if (!this->setNativeSize(copy.source, window)
	    || FAILED(copy.source.visual->SetOffsetX(static_cast<float>(copy.source.contentOffset.x())))
	    || FAILED(copy.source.visual->SetOffsetY(static_cast<float>(copy.source.contentOffset.y())))
	    || FAILED(copy.container->SetOffsetX(static_cast<float>(bounds.x() - this->work.x())))
	    || FAILED(copy.container->SetOffsetY(static_cast<float>(bounds.y() - this->work.y())))
	    || FAILED(copy.clip->SetLeft(0.0f)) || FAILED(copy.clip->SetTop(0.0f))
	    || FAILED(copy.clip->SetRight(static_cast<float>(bounds.width())))
	    || FAILED(copy.clip->SetBottom(static_cast<float>(bounds.height())))
	    || FAILED(copy.clip->SetTopLeftRadiusX(radius)) || FAILED(copy.clip->SetTopLeftRadiusY(radius))
	    || FAILED(copy.clip->SetTopRightRadiusX(radius)) || FAILED(copy.clip->SetTopRightRadiusY(radius))
	    || FAILED(copy.clip->SetBottomLeftRadiusX(radius)) || FAILED(copy.clip->SetBottomLeftRadiusY(radius))
	    || FAILED(copy.clip->SetBottomRightRadiusX(radius))
	    || FAILED(copy.clip->SetBottomRightRadiusY(radius)))
		return false;
	copy.shown = bounds;
	return true;
}

void Scene::copyFloating(qint64 now, HWND cover, bool uncovering) {
	const auto windows = this->floatingWindows(cover);
	for (auto it = this->floats.begin(); it != this->floats.end();) {
		if (windows.contains(it->first) && !this->tiles.contains(it->first)) {
			++it;
			continue;
		}
		this->root->RemoveVisual(it->second->container.Get());
		it = this->floats.erase(it);
	}
	const auto coverAt = windows.indexOf(cover);
	const auto covered = QSet<HWND>(windows.begin(), windows.begin() + qMax(qsizetype(0), coverAt));
	qsizetype topTile = -1;
	for (qsizetype i = 0; i < windows.size(); ++i) {
		if (this->tiles.contains(windows[i])) topTile = i;
	}
	auto* activeWindow = this->focused != nullptr ? this->focused : this->activeTile();
	const auto focusedTile = activeWindow != nullptr ? this->tiles.find(activeWindow) : this->tiles.end();
	for (qsizetype index = 0; index < windows.size(); ++index) {
		auto* hwnd = windows[index];
		if (auto tile = this->tiles.find(hwnd); tile != this->tiles.end()) {
			if (tile == focusedTile && index != topTile) continue;
			this->raiseTile(*tile->second);
			if (index == topTile && focusedTile != this->tiles.end() && tile != focusedTile) this->raiseTile(*focusedTile->second);
			continue;
		}
		auto found = this->floats.find(hwnd);
		if (found == this->floats.end()) {
			auto copy = std::make_unique<FloatingCopy>();
			copy->opacityTarget = uncovering || this->coveredFloats.contains(hwnd) ? 0.0f : 1.0f;
			if (!this->addSource(copy->source, hwnd)
			    || FAILED(this->device->CreateVisual(copy->container.GetAddressOf()))
			    || FAILED(this->device->CreateRectangleClip(copy->clip.GetAddressOf()))
			    || FAILED(this->device->CreateEffectGroup(copy->fade.GetAddressOf()))
			    || FAILED(copy->fade->SetOpacity(copy->opacityTarget))
			    || FAILED(copy->container->SetEffect(copy->fade.Get()))
			    || FAILED(copy->container->SetClip(copy->clip.Get()))
			    || FAILED(copy->container->AddVisual(copy->source.visual.Get(), FALSE, nullptr))
			    || !this->addShade(copy->shade, hwnd, copy->container.Get())
			    || !this->followFloating(hwnd, *copy))
				continue;
			found = this->floats.emplace(hwnd, std::move(copy)).first;
		} else {
			this->followFloating(hwnd, *found->second);
			this->root->RemoveVisual(found->second->container.Get());
		}
		auto& copy = *found->second;
		this->root->AddVisual(copy.container.Get(), FALSE, nullptr);
		const auto target = covered.contains(hwnd) ? 0.0f : 1.0f;
		if (copy.underReal) {
			copy.opacityFrom = copy.opacityTarget = target;
			copy.opacityStart = 0;
			continue;
		}
		if (copy.opacityTarget == target) continue;
		const auto opacity = copy.opacityAt(now);
		if (!this->animate(opacity, target, now, [&copy](auto value) { return copy.fade->SetOpacity(value); }))
			continue;
		copy.opacityFrom = opacity;
		copy.opacityTarget = target;
		copy.opacityStart = now;
	}
	this->coveredFloats = covered;
}

bool Scene::aboveHost(HWND window) const {
	if (this->host == nullptr || !IsWindowVisible(this->host)) return false;
	for (auto* over = GetWindow(this->host, GW_HWNDPREV); over != nullptr; over = GetWindow(over, GW_HWNDPREV))
		if (over == window) return true;
	return false;
}

bool Scene::hideFloatsUnderReal(qint64 now) {
	bool changed = false;
	for (auto& [hwnd, copy]: this->floats) {
		const auto under = this->aboveHost(hwnd);
		if (under == copy->underReal) continue;
		copy->underReal = under;
		if (under) {
			copy->fade->SetOpacity(0.0f);
		} else {
			const auto opacity = copy->opacityAt(now);
			copy->fade->SetOpacity(opacity);
			copy->opacityFrom = opacity;
			copy->opacityStart = 0;
			copy->opacityTarget = opacity;
		}
		qCDebug(logDwindleScene) << "Float copy of" << hwnd << (under ? "hidden under" : "shown again without") << "its real window";
		changed = true;
	}
	return changed;
}

void Scene::dropFloating() {
	if (this->floats.empty()) return;
	for (auto& [hwnd, copy]: this->floats) this->root->RemoveVisual(copy->container.Get());
	this->floats.clear();
	this->device->Commit();
}

bool Scene::staysAbove(HWND hwnd) const {
	if (hwnd == this->host || this->tiles.contains(hwnd)) return false;
	if (!PanelStack::instance()->staysAbove(hwnd) && !floatsAboveTiles(hwnd)) return false;
	if (Scratchpad::holds(WindowTracker::instance()->windowFor(hwnd))) return false;
	return frame(hwnd).intersects(this->visibleWork);
}

void Scene::keepBarAbove() {
	if (this->barMonitor != nullptr) return;
	this->barMonitor = MonitorFromWindow(this->host, MONITOR_DEFAULTTONULL);
	PanelStack::instance()->setDwindleBarAbove(this->barMonitor, true);
}

bool Scene::raise() {
	this->keepBarAbove();
	auto panels = PanelStack::instance()->aboveWindowHandles();
	for (auto* waiting: PanelStack::instance()->returningPanels(this->barMonitor)) panels.removeAll(waiting);
	auto above = HWND_TOPMOST;
	auto underTile = false;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) continue;
		if (this->tiles.contains(hwnd)) underTile = true;
		if (panels.contains(hwnd) || PanelStack::instance()->isCornerWindow(hwnd) || hwnd == drag_stage::host()
		    || (!underTile && this->staysAbove(hwnd)))
			above = hwnd;
	}
	constexpr UINT showFlags = SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW;
	PanelStack::liftIntoBand(this->host, above, showFlags);
	this->raisedUnder = above;
	auto* batch = InactiveDim::instance()->showing() ? BeginDeferWindowPos(2) : nullptr;
	if (batch != nullptr) batch = DeferWindowPos(batch, this->host, above, 0, 0, 0, 0, showFlags);
	if (batch != nullptr) InactiveDim::instance()->stepAside(&batch);
	auto shown = batch != nullptr && EndDeferWindowPos(batch) != FALSE;
	if (!shown) shown = elevated::setWindowPos(this->host, above, 0, 0, 0, 0, showFlags) != FALSE;
	if (shown) {
		QList<HWND> lifted;
		for (auto* over = GetWindow(this->host, GW_HWNDPREV); over != nullptr; over = GetWindow(over, GW_HWNDPREV)) {
			if (this->tiles.contains(over) && floatsAboveTiles(over)) lifted.append(over);
		}
		for (auto* hwnd: std::as_const(lifted)) {
			elevated::setWindowPos(hwnd, this->host, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
		}
	}
	if (shown) InactiveDim::instance()->stepAside();
	if (shown) this->layFloor();
	return shown;
}

void Scene::layFloor() {
	if (this->visibleWork.isEmpty() || (GetWindowLongPtrW(this->host, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) return;
	if (this->floor == nullptr) this->floor = createFloor();
	if (this->floor == nullptr) return;
	const auto& area = this->visibleWork;
	if (SetWindowPos(this->floor, this->host, area.x(), area.y(), area.width(), area.height(),
	                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW) == FALSE)
		qCDebug(logDwindleScene) << "No floor under the scene" << GetLastError();
	else UpdateWindow(this->floor);
}

void Scene::liftFloor() const {
	if (this->floor != nullptr && IsWindowVisible(this->floor)) ShowWindow(this->floor, SW_HIDE);
}

HWND Scene::coveringHost() const {
	if ((GetWindowLongPtrW(this->host, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) return this->host;
	for (auto* above = GetWindow(this->host, GW_HWNDPREV); above != nullptr;
	     above = GetWindow(above, GW_HWNDPREV))
	{
		if (above == this->focused) continue;
		if (IsWindowVisible(above) && !cloaked(above)
		    && (GetWindowLongPtrW(above, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0
		    && frame(above).intersects(this->visibleWork))
			return above;
	}
	return nullptr;
}

QList<HWND> Scene::occludingTiles() const {
	QList<HWND> windows;
	for (auto* above = GetWindow(this->host, GW_HWNDPREV); above != nullptr;
	     above = GetWindow(above, GW_HWNDPREV))
	{
		if (above == this->focused) continue;
		if (this->tiles.contains(above) && IsWindowVisible(above) && !IsIconic(above)
		    && !cloaked(above) && frame(above).intersects(this->visibleWork))
			windows.append(above);
	}
	return windows;
}

bool Scene::parkOccluders(qint64 now) {
	const auto windows = this->occludingTiles();
	if (windows.isEmpty() || !occlusionStager()) return false;
	for (auto* hwnd: windows) {
		auto& tile = *this->tiles.at(hwnd);
		if (tile.occlusionRequested == 0) {
			if (!occlusionStager()(hwnd)) return false;
			tile.occlusionRequested = now;
			if (this->occlusionStarted == 0) this->occlusionStarted = now;
			qCDebug(logDwindleScene) << "Dwindle parked covering tile" << hwnd;
		} else if (static_cast<double>(now - tile.occlusionRequested) / frequency() > OcclusionMoveGrace) {
			qCDebug(logDwindleScene) << "Dwindle covering tile did not park" << hwnd;
			return false;
		}
	}
	return true;
}

void Scene::inspectParticipants(qint64 now) {
	QSet<HWND> inFront;
	for (auto* above = GetWindow(this->host, GW_HWNDPREV); above != nullptr;
	     above = GetWindow(above, GW_HWNDPREV))
	{
		if (this->tiles.contains(above)) inFront.insert(above);
	}
	for (auto& [hwnd, tile]: this->tiles) {
		if (!IsWindow(hwnd)) continue;
		const auto actual = frame(hwnd);
		const auto onScreen = IsWindowVisible(hwnd) && !cloaked(hwnd) && actual.intersects(this->work);
		const auto exposed = onScreen && inFront.contains(hwnd);
		const auto retained = tile->retained != nullptr && tile->visibleContent == tile->retained.Get();
		const auto state = (onScreen ? 1 : 0) | (exposed ? 2 : 0)
		                 | (tile->waitingForSize ? 4 : 0) | (retained ? 8 : 0);
		const auto size = tile->source.sourceCrop.size();
		const auto offset = tile->source.contentOffset;
		if (state == tile->diagnosticState && size == tile->diagnosticSize
		    && offset == tile->diagnosticOffset)
			continue;
		tile->diagnosticState = state;
		tile->diagnosticSize = size;
		tile->diagnosticOffset = offset;
		qCDebug(logDwindleScene) << "Dwindle participant" << hwnd << "visible" << onScreen
		                         << "aboveScene" << exposed << "released" << this->released
		                         << "ageMs" << (now - tile->start) * 1000 / frequency()
		                         << "actual" << actual << "visual" << tile->at(now)
		                         << "target" << tile->target << "source" << size
		                         << "offset" << offset << "waiting" << tile->waitingForSize
		                         << "retained" << retained;
	}
}

void Scene::refresh() {
	if (this->host == nullptr || !IsWindow(this->backdropWindow)
	    || (this->dim != nullptr && !IsWindowVisible(this->dim))) {
		this->hide();
		return;
	}
	const auto now = counter();
	// The main thread feeds the captures and hands windows over: a gap here is a hitch on screen.
	if (this->sceneStarted == 0) this->sceneStarted = now;
	else this->worstTick = std::max(this->worstTick, now - this->lastTick);
	if (this->lastTick != 0 && this->sceneStarted != now && (now - this->lastTick) * 1000 / frequency() >= LateTickMs) ++this->lateTicks;
	this->lastTick = now;
	++this->ticks;
	// Also here, so the wait has its limit even on ticks that end early.
	this->openPlacements(now, false);
	if (diagnosticsEnabled()) this->inspectParticipants(now);
	if (this->released && !this->occludingTiles().isEmpty()) {
		this->hide();
		return;
	}
	if (!this->released && this->occlusionStarted != 0) {
		if (this->occludingTiles().isEmpty()) {
			this->occlusionStarted = 0;
			for (auto& [hwnd, tile]: this->tiles) tile->occlusionRequested = 0;
		} else if (static_cast<double>(now - this->occlusionStarted) / frequency() > OcclusionStageLimit) {
			qCDebug(logDwindleScene) << "Dwindle ending with covering tiles still in front";
			this->finish(true);
			return;
		}
	}
	if (!this->released
	    && (cloaked(this->host) || this->coveringHost() != nullptr || !this->occludingTiles().isEmpty())) {
		auto* over = this->coveringHost();
		const auto wasCloaked = cloaked(this->host);
		for (auto pass = 0; pass < 16; ++pass) {
			auto* stray = this->coveringHost();
			if (stray == nullptr || stray == this->host) break;
			elevated::setWindowPos(stray, HWND_NOTOPMOST, 0, 0, 0, 0,
			             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
		}
		const auto raised = this->raise();
		auto* remaining = this->coveringHost();
		const auto covered = !this->occludingTiles().isEmpty();
		if (raised && !cloaked(this->host) && covered
		    && (remaining == nullptr || this->tiles.contains(remaining)) && this->parkOccluders(now)) {
			return;
		}
		if (!raised || cloaked(this->host) || remaining != nullptr || covered) {
			wchar_t name[128] {};
			if (over != nullptr && over != this->host) GetClassNameW(over, name, 128);
			qCDebug(logDwindleScene) << "Scene host stays hidden: cloaked" << wasCloaked << "topmost"
			                         << ((GetWindowLongPtrW(this->host, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0)
			                         << "under" << over << QString::fromWCharArray(name) << "raised" << raised
			                         << "placed under" << this->raisedUnder
			                         << "foreground" << GetForegroundWindow();
			this->hide();
			return;
		}
		qCDebug(logDwindleScene) << "Scene host raised again; put back in the normal band" << over;
	}
	if (this->focused == nullptr && !sceneDuringDrag() && (GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0
	    || GetAsyncKeyState(VK_MBUTTON) < 0))
	{
		if (!this->finishing) qCDebug(logDwindleScene) << "Ending early: a mouse button is down";
		this->finish();
		return;
	}
	const auto foreground = GetForegroundWindow();
	// Windows Terminal takes the foreground long before it shows its window: one not to be seen is not in the way.
	const auto seen = foreground != nullptr && IsWindowVisible(foreground) != FALSE && !isEarlyParked(foreground);
	const auto intersecting = seen && this->visibleWork.intersects(frame(foreground));
	if (foreground != nullptr && intersecting && !peeksEarly(foreground) && !this->tiles.contains(foreground)
	    && foreground != drag_stage::stagedWindow()
	    // Our own window, unseen, that holds the focus when no other does.
	    && foreground != FocusShadow::instance()->placeholder()
	    && !this->floats.contains(foreground))
	{
		if (foreground != this->stranger) {
			this->stranger = foreground;
			this->strangerSince = now;
		}
		if (static_cast<double>(now - this->strangerSince) / frequency() > JoinGrace) {
			qCDebug(logDwindleScene) << "Ending early:" << foreground << "is in front and not in the scene";
			this->finish();
			return;
		}
	} else {
		this->stranger = nullptr;
	}
	bool changed = this->removeFinishedClosingTiles(now);
	if (this->movingWallpaper != nullptr) changed |= this->movingWallpaper->step();
	for (auto& [hwnd, under]: this->underlay) {
		changed |= this->syncShade(under->shade, hwnd);
		changed |= Scene::syncAlpha(under->source, hwnd);
	}
	for (auto& [hwnd, copy]: this->floats) {
		changed |= this->syncShade(copy->shade, hwnd);
		changed |= Scene::syncAlpha(copy->source, hwnd);
	}
	for (auto& [hwnd, tile]: this->tiles) {
		changed |= this->syncShade(tile->shade, hwnd);
		changed |= Scene::syncAlpha(tile->source, hwnd);
		changed |= Scene::syncCapturedAlpha(*tile, hwnd);
		for (auto& mirror: tile->mirrors) {
			changed |= Scene::syncAlpha(mirror->source, mirror->window);
			changed |= this->refreshMirror(*mirror);
		}
	}
	for (auto& closing: this->closingTiles) {
		for (auto& mirror: closing.tile->mirrors) {
			changed |= Scene::syncAlpha(mirror->source, mirror->window);
			changed |= this->refreshMirror(*mirror);
		}
	}
	for (auto& [hwnd, copy]: this->floats) {
		if (IsWindow(hwnd) && frame(hwnd) != copy->shown) changed |= this->followFloating(hwnd, *copy);
	}
	changed |= this->hideFloatsUnderReal(now);
	for (auto& [hwnd, tile]: this->tiles) {
		if (tile->closeSourceUntil != 0) {
			if (now < tile->closeSourceUntil || !IsWindowVisible(hwnd)) continue;
			auto* content = tile->waitingForSize ? tile->placeholder.Get() : tile->liveFrame.Get();
			if (!this->setTileContent(*tile, content)) continue;
			tile->closeSourceUntil = 0;
			tile->closeSource.Reset();
			changed = true;
		}
		if (!IsWindow(hwnd) || !this->setNativeSize(tile->source, hwnd)) continue;
		if ((tile->liveSize != tile->source.sourceCrop.size()
		     || tile->liveOffset != tile->source.contentOffset)
		    && this->resizeLiveClip(*tile))
			changed = true;
		const auto moving = tile->at(now);
		const auto fills = [&moving](const QSize& size) {
			return size.width() >= moving.width() - 1 && size.height() >= moving.height() - 1;
		};
		if (tile->waitingForSize) {
			if (tile->hiddenSource != nullptr) continue;
			const auto animationStart = std::max(tile->popStart, tile->start);
			if (tile->fadingIn && now - animationStart < std::max(dwindle::animations().popIn.seconds, dwindle::animations().fadeIn.seconds) * frequency()) continue;
			const auto size = tile->liveSize;
			if (!fills(size) || std::abs(size.width() - tile->target.width()) > 4
			    || std::abs(size.height() - tile->target.height()) > 4)
				continue;
			if (this->setTileContent(*tile, tile->liveFrame.Get())) {
				tile->waitingForSize = false;
				changed = true;
			}
		}
		if (DwindleScene::stretchesContent()) {
			changed |= this->takeCapture(*tile, hwnd);
			// The box has come down to its picture: from here on it is seen whole.
			if (const auto& past = tile->capturedPast; past.wider || past.taller) {
				const auto made = past.made;
				changed |= this->extendEdges(*tile) && past.made != made;
			}
			if (tile->captured == nullptr || tile->visibleContent != tile->captured.Get())
				changed |= this->goLiveWhenRepainted(*tile, hwnd);
		}
		else
			changed |= this->retainedVisible(*tile, !fills(tile->source.sourceCrop.size())
			                                     && fills(tile->retainedSize));
	}
	changed |= this->startGrowths(now);
	changed |= this->syncPictures();
	if (changed && FAILED(this->device->Commit())) {
		this->hide();
		return;
	}
	this->openPlacements(now, false);
}

void Scene::release() {
	if (this->released) return;
	this->openPlacements(counter(), true);
	this->released = true;
	for (auto& [hwnd, tile]: this->tiles) tile->hiddenSource.Reset();
	this->occlusionStarted = 0;
	for (auto& [hwnd, tile]: this->tiles) tile->occlusionRequested = 0;
	if (diagnosticsEnabled()) qCDebug(logDwindleScene) << "Dwindle handoff" << this->tiles.size();
	QList<HWND> windows;
	for (const auto& [hwnd, tile]: this->tiles) windows.append(hwnd);
	if (!windows.isEmpty() && releaser()) releaser()(windows);
}

void Scene::hold() {
	this->holdUntil = counter() + static_cast<qint64>(CoverHold * frequency());
	if (!this->coverFrame.isNull()) return;
	QTimer::singleShot(0, &this->sample, [this] {
		if (this->visible() && this->coverFrame.isNull()) this->coverFrame = captureWorkspace(this->work);
	});
}

void Scene::finish(bool hurry) {
	this->hurrying = this->hurrying || hurry;
	if (this->finishing) return;
	this->finishing = true;
	this->holdUntil = 0;
	this->idle.start(0);
}

void Scene::settle() {
	const auto now = counter();
	if (now < this->holdUntil) {
		this->idle.start(static_cast<int>((this->holdUntil - now) * 1000 / frequency()) + 1);
		return;
	}
	if (!this->finishing && !this->hurrying && std::ranges::any_of(this->tiles, [](const auto& pair) { return pair.second->growth.has_value(); })) {
		this->idle.start(16);
		return;
	}
	const auto placed = std::all_of(this->tiles.begin(), this->tiles.end(), [this](const auto& pair) {
		const auto& [hwnd, tile] = pair;
		if (!IsWindow(hwnd) || !IsWindowVisible(hwnd) || !tile->goal().intersects(this->work)) return true;
		const auto actual = frame(hwnd);
		const auto target = tile->goal().adjusted(-2, -2, 2, 2);
		return !actual.isEmpty() && target.contains(actual)
		    && std::abs(actual.width() - tile->goal().width()) <= 4
		    && std::abs(actual.height() - tile->goal().height()) <= 4;
	});
	if (!this->released) {
		const auto resizing = std::ranges::any_of(this->tiles, [](const auto& pair) {
			return pair.second->closingReflow;
		});
		if (resizing && !placed && !this->hurrying && !this->finishing
		    && this->occludingTiles().isEmpty())
		{
			auto surface = this->upload(captureWorkspace(this->work));
			ComPtr<IDCompositionVisual> frame;
			if (surface != nullptr && SUCCEEDED(this->device->CreateVisual(frame.GetAddressOf()))
			    && SUCCEEDED(frame->SetContent(surface.Get()))
			    && SUCCEEDED(this->root->AddVisual(frame.Get(), FALSE, nullptr)))
			{
				this->handoffFrame = std::move(frame);
				this->device->Commit();
			}
		}
		this->release();
		this->retries = 0;
		this->idle.start(this->handoffFrame != nullptr ? 32 : 16);
		return;
	}
	const auto arrived = std::all_of(this->tiles.begin(), this->tiles.end(), [this](const auto& pair) {
		const auto& [hwnd, tile] = pair;
		return !IsWindow(hwnd) || !IsWindowVisible(hwnd) || !tile->target.intersects(this->work)
		    || frame(hwnd).intersects(this->work);
	});
	if (this->retries == 0 || !placed)
		qCDebug(logDwindleScene) << "Settle: placed" << placed << "arrived" << arrived << "retries" << this->retries
		                         << "hurrying" << this->hurrying << "focused" << this->focused << "finishing" << this->finishing;
	if ((!arrived && this->retries < ArrivalRetries)
	    || (!placed && !this->hurrying && this->retries < ReleaseRetries)) {
		++this->retries;
		this->idle.start(16);
		return;
	}
	if (!arrived) qCDebug(logDwindleScene) << "Handing over before every window arrived";
	if (this->focused != nullptr && !this->finishing && IsWindow(this->focused)) {
		qCDebug(logDwindleScene) << "Holding behind focused" << this->focused << "placed" << placed;
		constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
		this->liftFloor();
		if ((GetWindowLongPtrW(this->host, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0)
			elevated::setWindowPos(this->host, HWND_NOTOPMOST, 0, 0, 0, 0, flags);
		if (GetWindow(this->focused, GW_HWNDNEXT) != this->host)
			elevated::setWindowPos(this->host, this->focused, 0, 0, 0, 0, flags);
		this->dropFloating();
		this->hideFront();
		this->syncHoldBlur();
		this->sample.stop();
		this->idle.start(250);
		return;
	}
	this->hide();
}

void Scene::hide() {
	const bool hadHost = this->host != nullptr;
	if (this->sceneStarted != 0) {
		qCInfo(logDwindleScene).nospace() << "Scene over after " << (counter() - this->sceneStarted) * 1000 / frequency() << " ms with "
		                                  << this->tiles.size() << " windows, " << this->ticks << " ticks, " << this->lateTicks
		                                  << " late, worst gap " << this->worstTick * 1000 / frequency() << " ms";
		this->sceneStarted = this->lastTick = this->worstTick = 0;
		this->ticks = this->lateTicks = 0;
	}
	{
		auto& registry = dragScenes();
		auto lock = std::lock_guard(registry.mutex);
		registry.byHost.erase(this->host);
	}
	this->idle.stop();
	this->sample.stop();
	this->dropHoldBlur();
	this->focused = nullptr;
	this->hiddenFront = nullptr;
	this->holdBlack.Reset();
	this->coveredFloats.clear();
	if (this->host != nullptr && IsWindowVisible(this->host)) {
		this->liftFloor();
		constexpr UINT hideFlags = SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
		auto* batch = BeginDeferWindowPos(2);
		InactiveDim::instance()->comeBackNow(&batch);
		BlurLayer::instance()->settleNow();
		if (batch != nullptr) batch = DeferWindowPos(batch, this->host, nullptr, 0, 0, 0, 0, hideFlags);
		if (batch == nullptr || !EndDeferWindowPos(batch)) {
			InactiveDim::instance()->comeBackNow();
			elevated::showWindow(this->host, SW_HIDE);
		}
	}
	if (hadHost) PanelStack::instance()->finishReturn(this->monitor);
	this->release();
	this->finishing = false;
	this->hurrying = false;
	this->stranger = nullptr;
	this->holdUntil = 0;
	this->coverFrame = {};
	if (this->barMonitor != nullptr)
		PanelStack::instance()->setDwindleBarAbove(std::exchange(this->barMonitor, nullptr), false);
	if (this->target != nullptr) this->target->SetRoot(nullptr);
	if (this->device != nullptr) this->device->Commit();
	if (DwindleScene::stretchesContent()) {
		const auto captures = std::ranges::count_if(this->tiles, [](const auto& tile) { return tile.second->capture != nullptr; });
		if (captures > 0) qCDebug(logDwindleScene) << "Dwindle captures closed" << captures;
	}
	this->tiles.clear();
	this->awaitingPictures = false;
	this->lastTileOrder = 0;
	this->closingTiles.clear();
	if (this->backdrop.handle != nullptr) {
		DwmUnregisterThumbnail(this->backdrop.handle);
		this->backdrop.handle = nullptr;
	}
	this->backdrop.visual.Reset();
	this->dropPanels();
	this->underlay.clear();
	this->floats.clear();
	this->dimVisual.Reset();
	this->dimFade.Reset();
	this->dimColor.Reset();
	this->root.Reset();
	this->tileColor.Reset();
	this->diagnosticColor.Reset();
	this->blackColor.Reset();
	if (this->movingWallpaper != nullptr)
		qCDebug(logDwindleScene) << "The moving wallpaper was blurred" << this->movingWallpaper->painted() << "times";
	this->movingWallpaper.reset();
	this->blurredWallpaper.reset();
	this->handoffFrame.Reset();
	this->target.Reset();
	this->device.Reset();
	this->desktopDevice.Reset();
	if (this->floor != nullptr) DestroyWindow(this->floor);
	this->floor = nullptr;
	if (this->host != nullptr) DestroyWindow(this->host);
	this->host = nullptr;
	this->backdropWindow = nullptr;
	if (hadHost && hiddenCallback()) hiddenCallback()(this->monitor);
}

HWND underlayDim(HMONITOR monitor) {
	auto* pad = Scratchpad::instance();
	if (!pad->shown() || pad->monitor() != monitor) return nullptr;
	auto* dim = pad->dimWindow();
	return dim != nullptr && IsWindowVisible(dim) ? dim : nullptr;
}

auto& scenes() {
	static auto* byMonitor = new std::map<HMONITOR, std::unique_ptr<Scene>>();
	return *byMonitor;
}

auto& keptScenes() {
	static auto* byMonitor = new std::map<HMONITOR, std::unique_ptr<Scene>>();
	return *byMonitor;
}

// A scene destroyed while one of its own steps is still running (re-entered through a sent message,
// say a drag starting, while it waits on another window) would lose its lists under that step:
// retire it instead, timers stopped, and destroy it on the next turn of the event loop.
std::vector<std::unique_ptr<Scene>>& graveyard() {
	static auto* dead = new std::vector<std::unique_ptr<Scene>>();
	return *dead;
}

void retire(std::unique_ptr<Scene> scene) {
	if (scene == nullptr) return;
	scene->stopTimers();
	auto& dead = graveyard();
	dead.push_back(std::move(scene));
	if (dead.size() > 1) return;
	QTimer::singleShot(0, QCoreApplication::instance(), [] {
		auto doomed = std::move(graveyard());
		graveyard().clear();
	});
}

void takeBackKept(HMONITOR monitor) {
	auto kept = keptScenes().find(monitor);
	if (kept == keptScenes().end() || underlayDim(monitor) != nullptr) return;
	auto scene = std::move(kept->second);
	keptScenes().erase(kept);
	if (!scene->held()) {
		retire(std::move(scene));
		return;
	}
	auto& slot = scenes()[monitor];
	retire(std::move(slot));
	slot = std::move(scene);
}

}

float DwindleScene::cornerRadius(HWND window) { return windowRadius(window); }

float DwindleScene::cornerRadiusOf(HWND hwnd) { return windowRadius(hwnd); }

bool DwindleScene::enabled() {
	static const auto enabled = !qEnvironmentVariableIsSet("II_DWINDLE_SCENE") || qEnvironmentVariableIntValue("II_DWINDLE_SCENE") != 0;
	return enabled;
}

bool DwindleScene::stretchesContent() {
	static const auto stretches = qEnvironmentVariableIntValue("RICEPORT_STRETCH_MOVES") == 1;
	return stretches;
}

void DwindleScene::warmUp() { (void)graphics(); }

void DwindleScene::followAnimations(const HyprAnimationTree& tree) {
	const auto timing = [&tree](const QString& leaf) {
		const auto animation = tree.animation(leaf);
		const auto& bezier = tree.bezier(animation.curve);
		return dwindle::Timing {
		    .curve = {.x1 = bezier.p1().x(), .y1 = bezier.p1().y(), .x2 = bezier.p2().x(), .y2 = bezier.p2().y()},
		    .seconds = animation.enabled ? animation.durationMs() / 1000.0 : 0.0,
		};
	};
	auto& current = dwindle::animations();
	current.move = timing(QStringLiteral("windowsMove"));
	current.popIn = timing(QStringLiteral("windowsIn"));
	current.popInStyle = tree.animation(QStringLiteral("windowsIn")).style;
	current.popOut = timing(QStringLiteral("windowsOut"));
	current.popOutStyle = tree.animation(QStringLiteral("windowsOut")).style;
	current.fadeIn = timing(QStringLiteral("fadeIn"));
	current.fadeOut = timing(QStringLiteral("fadeOut"));
	current.fadeLayers = timing(QStringLiteral("fadeLayersIn"));
	const QRectF unit(0, 0, 1000, 1000);
	const auto shape = [&tree, &unit](const QString& leaf, bool close, double& x, double& y, bool& byPercent) {
		const auto style = tree.animation(leaf).style;
		const auto motion = hyprWindowMotion(style, {}, unit, unit, close);
		const auto& edge = close ? motion.to : motion.from;
		x = edge.width() / unit.width();
		y = edge.height() / unit.height();
		const auto lower = style.toLower();
		byPercent = !lower.startsWith(QStringLiteral("gnome")) && !lower.startsWith(QStringLiteral("slide"));
		if (byPercent) {
			x = std::max(x, 0.0);
			y = std::max(y, 0.0);
			if (edge.width() <= 5.0) x = 0.0;
			if (edge.height() <= 5.0) y = 0.0;
		}
	};
	shape(QStringLiteral("windowsIn"), false, current.popInScaleX, current.popInScaleY, current.popInByPercent);
	shape(QStringLiteral("windowsOut"), true, current.popOutScaleX, current.popOutScaleY, current.popOutByPercent);
	qCInfo(logDwindleScene) << "Scene follows windowsMove" << current.move.seconds << "s, windowsIn" << current.popIn.seconds
	                        << "s scale" << current.popInScaleX << current.popInScaleY << ", windowsOut" << current.popOut.seconds << "s";
}

void DwindleScene::snapshotClose(HMONITOR monitor, const QRect& work, HWND window) {
	if (work.isEmpty()) return;
	auto& scene = scenes()[monitor];
	const auto viewport = sceneViewport(monitor, work);
	if (scene == nullptr || scene->work != viewport || scene->dim != underlayDim(monitor))
	{
		retire(std::move(scene));
		scene = std::make_unique<Scene>(viewport, underlayDim(monitor), monitor);
	}
	scene->snapshotClose(window);
}

bool DwindleScene::cacheCloseFrame(HWND window, const QRect& bounds) {
	if (!IsWindowVisible(window) || IsIconic(window) || cloaked(window)
	    || IsHungAppWindow(window) || frame(window) != bounds) return false;

	DWORD pid = 0;
	DWORD affinity = 0;
	RECT rect {};
	if (!GetWindowThreadProcessId(window, &pid) || !GetWindowRect(window, &rect)
	    || (GetWindowDisplayAffinity(window, &affinity) && affinity != WDA_NONE)) return false;

	const QRect raw(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top);
	if (!raw.contains(bounds)) return false;
	const auto radius = windowRadius(window);
	const auto captured = counter();
	quint64 generation = 0;
	{
		auto& cache = closeCache();
		auto lock = std::lock_guard(cache.mutex);
		generation = cache.generation;
	}

	const auto allowWindowCapture = !WindowMotion::travelsAsStill(window);
	return startCloseCapture([window, raw, bounds, radius, captured, pid, generation, allowWindowCapture] {
		auto pixels = QImage();
		if (frame(window) == bounds && isUncovered(window, bounds, nullptr)) {
			pixels = captureWorkspace(bounds);
			if (!isUncovered(window, bounds, nullptr)) pixels = {};
		}
		if (pixels.isNull() && allowWindowCapture) pixels = captureWindowPixels(window, raw, bounds);
		DWORD currentPid = 0;
		if (pixels.isNull() || !GetWindowThreadProcessId(window, &currentPid)
		    || pid != currentPid || frame(window) != bounds) return;

		auto& cache = closeCache();
		auto lock = std::lock_guard(cache.mutex);
		if (cache.generation != generation) return;
		if (auto it = cache.frames.find(window); it != cache.frames.end()) forgetCachedFrame(cache, it);
		while (!cache.frames.empty() && cache.bytes + pixels.sizeInBytes() > CloseCacheBudget) {
			auto oldest = std::ranges::min_element(cache.frames, {}, [](const auto& entry) {
				return entry.second.frame.captured;
			});
			forgetCachedFrame(cache, oldest);
		}
		if (pixels.sizeInBytes() > CloseCacheBudget) return;
		cache.bytes += pixels.sizeInBytes();
		cache.frames.emplace(window, CachedCloseFrame {pid, {std::move(pixels), bounds, radius, captured}});
	});
}

void DwindleScene::prepareClose(HMONITOR monitor, const QRect& work, HWND window, quint32 pid,
                                const QRect& bounds, bool removed) {
	const auto now = counter();
	CloseFrame snapshot {{}, bounds, windowRadius(window), now};
	if (DwindleScene::stretchesContent()) {
		if (!removed) return;
		if (auto found = keptPictures().find(window); found != keptPictures().end() && found->second.pid == pid) {
			auto& kept = found->second;
			if (kept.capture != nullptr) kept.capture->keep(graphics().context.Get(), kept.texture, kept.size, true);
			snapshot.texture = kept.texture;
			snapshot.size = kept.size;
			snapshot.radius = kept.radius;
			snapshot.alpha = kept.alpha;
			snapshot.blurred = kept.blurred;
		}
	} else {
		auto& cache = closeCache();
		auto lock = std::lock_guard(cache.mutex);
		if (auto found = cache.frames.find(window); found != cache.frames.end()) {
			const auto& stored = found->second;
			if (stored.pid == pid && now - stored.frame.captured <= CachedCloseLifetime * frequency())
				snapshot = stored.frame;
			if (removed) forgetCachedFrame(cache, found);
		}
	}
	if (snapshot.pixels.isNull() && !removed) return;
	if (removed && IsWindow(window) && !IsWindowVisible(window)) rememberHiddenFrame(window, snapshot);

	const auto viewport = sceneViewport(monitor, work);
	const auto known = scenes().find(monitor);
	if (known != scenes().end() && known->second->work == viewport) {
		const auto shown = known->second->frameForDrag(window);
		if (!shown.isEmpty()) snapshot.bounds = shown;
	}
	if (snapshot.bounds.isEmpty() || !viewport.contains(snapshot.bounds)) return;
	auto& scene = scenes()[monitor];
	if (scene == nullptr || scene->work != viewport || scene->dim != underlayDim(monitor))
	{
		retire(std::move(scene));
		scene = std::make_unique<Scene>(viewport, underlayDim(monitor), monitor);
	}
	snapshot.captured = now;
	scene->acceptCachedClose(window, std::move(snapshot));
}

void DwindleScene::keepPicture(HWND window, const QRect& bounds, bool active, bool resting) {
	const auto now = counter();
	auto& pictures = keptPictures();
	auto found = pictures.find(window);
	const auto pid = processOf(window);
	if (found != pictures.end() && found->second.pid != pid) {
		pictures.erase(found);
		found = pictures.end();
	}
	if (found == pictures.end()) {
		if (!resting || !IsWindowVisible(window) || IsIconic(window) || cloaked(window)) return;
		found = pictures.try_emplace(window).first;
		found->second.pid = pid;
	}
	auto& kept = found->second;
	kept.wanted = now;
	if (!resting) return;
	kept.radius = windowRadius(window);
	kept.alpha = static_cast<float>(DecorationManager::opacityOf(window).now());
	kept.blurred = blursBehind(window);
	if (kept.capture != nullptr && kept.capture->keep(graphics().context.Get(), kept.texture, kept.size, false)) {
		const auto fits = std::abs(kept.size.cx - bounds.width()) <= 4 && std::abs(kept.size.cy - bounds.height()) <= 4;
		// A window that never fills its tile is not waited for longer than this.
		if (fits || (now - kept.captureStarted) >= frequency()) kept.bounds = bounds.size();
	}
	if (kept.texture != nullptr) announcesLeaving(window, true);
	if (active || kept.texture == nullptr || kept.bounds != bounds.size()) {
		if (kept.capture == nullptr) {
			kept.capture = shareCapture(window);
			kept.captureStarted = now;
		}
	} else {
		kept.capture.reset();
	}
}

void DwindleScene::dropOldPictures() {
	const auto now = counter();
	std::erase_if(sharedCaptures(), [now](auto& entry) {
		auto& shared = entry.second;
		if (shared.keeper->shared()) shared.used = now;
		if (now - shared.used <= SharedCaptureMs * frequency() / 1000 && IsWindow(entry.first)) return false;
		qCDebug(logDwindleScene) << "Capture of" << entry.first << "let go";
		return true;
	});
	std::erase_if(keptPictures(), [now](const auto& entry) {
		if (now - entry.second.wanted <= 3 * frequency()) return false;
		announcesLeaving(entry.first, false);
		return true;
	});
}

bool DwindleScene::showsPicture(HWND window) {
	return DwindleScene::stretchesContent() && std::ranges::any_of(scenes(), [window](const auto& entry) {
		return entry.second != nullptr && entry.second->showsPicture(window);
	});
}

bool DwindleScene::lacksPicture(HWND window) {
	return DwindleScene::stretchesContent() && std::ranges::any_of(scenes(), [window](const auto& entry) {
		return entry.second != nullptr && entry.second->lacksPicture(window);
	});
}

bool DwindleScene::hasCloseFrame(HWND window) {
	if (DwindleScene::stretchesContent()) return keptPictures().contains(window);
	auto& cache = closeCache();
	auto lock = std::lock_guard(cache.mutex);
	return cache.frames.contains(window);
}

void DwindleScene::holdCloseSource(HMONITOR monitor, HWND window) {
	const auto found = scenes().find(monitor);
	if (found != scenes().end()) found->second->holdCloseSource(window);
}

void DwindleScene::clearCloseCache() {
	for (const auto& [window, kept]: keptPictures()) announcesLeaving(window, false);
	keptPictures().clear();
	sharedCaptures().clear();
	auto& cache = closeCache();
	auto lock = std::lock_guard(cache.mutex);
	cache.frames.clear();
	cache.bytes = 0;
	++cache.generation;
}

bool DwindleScene::hasClosingTile(HMONITOR monitor, const QRect& work) {
	auto found = scenes().find(monitor);
	return found != scenes().end() && found->second != nullptr && found->second->work == sceneViewport(monitor, work)
	    && found->second->hasClosingTile();
}

void DwindleScene::present(HMONITOR monitor, const QRect& work, const QList<DwindleTile>& tiles, bool changed,
                          HWND focused) {
	takeBackKept(monitor);
	auto found = scenes().find(monitor);
	const auto closing = DwindleScene::hasClosingTile(monitor, work);
	if (work.isEmpty() || (tiles.isEmpty() && !closing)) {
		DwindleScene::dismiss(monitor);
		return;
	}
	if (!changed && !closing && focused == nullptr
	    && (found == scenes().end() || !found->second->visible())) return;
	const auto viewport = sceneViewport(monitor, work);
	if (!closing && found != scenes().end() && found->second->visible()
	    && found->second->work == viewport && found->second->dim == underlayDim(monitor)
	    && found->second->matches(tiles) && found->second->focusedWindow() == focused) return;
	auto& scene = scenes()[monitor];
	if (scene == nullptr || scene->work != viewport || scene->dim != underlayDim(monitor))
	{
		retire(std::move(scene));
		scene = std::make_unique<Scene>(viewport, underlayDim(monitor), monitor);
	}
	if (!scene->show(tiles, work, focused, !changed && !closing && !scene->hasOpenings())) {
		qCDebug(logDwindleScene) << "Using immediate placement";
		DwindleScene::dismiss(monitor);
	}
}

void DwindleScene::cover(HMONITOR monitor, const QRect& work, const QList<DwindleTile>& tiles) {
	if (work.isEmpty()) return;
	takeBackKept(monitor);
	auto& scene = scenes()[monitor];
	const auto viewport = sceneViewport(monitor, work);
	if (scene != nullptr && scene->visible() && scene->work == viewport) {
		scene->hold();
		return;
	}
	if (scene == nullptr || scene->work != viewport || scene->dim != underlayDim(monitor))
	{
		retire(std::move(scene));
		scene = std::make_unique<Scene>(viewport, underlayDim(monitor), monitor);
	}
	if (!scene->show(tiles, work, scene->focusedWindow())) {
		qCDebug(logDwindleScene) << "Could not cover" << tiles.size() << "tiles";
		DwindleScene::dismiss(monitor);
		return;
	}
	scene->hold();
	qCDebug(logDwindleScene) << "Covering" << tiles.size() << "tiles for a new window";
}

void DwindleScene::dismiss(HMONITOR monitor) {
	auto found = scenes().find(monitor);
	if (found == scenes().end()) return;
	if (found->second->visible()) {
		qCDebug(logDwindleScene) << "Dismissing a visible scene; handing windows over first";
		found->second->finish(true);
		return;
	}
	retire(std::move(found->second));
	scenes().erase(found);
}

bool DwindleScene::presenting(HMONITOR monitor) {
	auto found = scenes().find(monitor);
	return found != scenes().end() && found->second->ownsPlacement();
}

bool DwindleScene::active(HMONITOR monitor) {
	auto found = scenes().find(monitor);
	return found != scenes().end() && found->second != nullptr && found->second->visible();
}

std::optional<HWND> DwindleScene::windowAt(POINT point, HWND nativeHit) {
	if (!DwindleScene::enabled()) return std::nullopt;
	const QPoint cursor(point.x, point.y);
	auto& registry = dragScenes();
	auto lock = std::lock_guard(registry.mutex);
	const auto now = counter();
	for (const auto& [host, scene]: registry.byHost) {
		if (!scene.work.contains(cursor)) continue;
		for (auto* hwnd = GetWindow(host, GW_HWNDPREV); nativeHit != nullptr && hwnd != nullptr;
		     hwnd = GetWindow(hwnd, GW_HWNDPREV))
		{
			if (hwnd == nativeHit) return std::nullopt;
		}
		for (const auto& tile: scene.tiles) {
			if (tile.frame.shownAt(now).contains(cursor)) return tile.window;
		}
		return static_cast<HWND>(nullptr);
	}
	return std::nullopt;
}

QRect DwindleScene::frameForDrag(HWND window) {
	for (const auto& [monitor, scene]: scenes()) {
		const auto frame = scene->frameForDrag(window);
		if (!frame.isEmpty()) return frame;
	}
	return {};
}

void DwindleScene::onOcclusion(std::function<bool(HWND)> stage) {
	occlusionStager() = std::move(stage);
}

void DwindleScene::onRelease(std::function<void(const QList<HWND>&)> release) {
	releaser() = std::move(release);
}

void DwindleScene::onHidden(std::function<void(HMONITOR)> hidden) {
	hiddenCallback() = std::move(hidden);
}

bool DwindleScene::waitsForPicture(HMONITOR monitor, HWND window) {
	auto found = scenes().find(monitor);
	return found != scenes().end() && found->second != nullptr && found->second->waitsForPicture(window);
}

void DwindleScene::handPicture(HWND window, std::shared_ptr<LiveCapture> picture) {
	if (picture == nullptr || picture->failed()) return;
	const std::weak_ptr<LiveCapture> weak = picture;
	handedPictures().insert_or_assign(window, std::move(picture));
	QTimer::singleShot(HandedPictureMs, QCoreApplication::instance(), [window, weak] {
		const auto found = handedPictures().find(window);
		if (found != handedPictures().end() && found->second == weak.lock()) handedPictures().erase(found);
	});
}

std::shared_ptr<LiveCapture> DwindleScene::sharedCapture(HWND window) { return shareCapture(window); }

ID3D11DeviceContext* DwindleScene::captureContext() { return graphics().context.Get(); }

std::shared_ptr<LiveCapture> DwindleScene::watchPicture(HWND window, std::function<void()> arrived) {
	DWORD affinity = 0;
	if (!DwindleScene::enabled() || !DwindleScene::stretchesContent()
	    || (GetWindowDisplayAffinity(window, &affinity) && affinity != WDA_NONE)) return nullptr;
	MONITORINFO info {.cbSize = sizeof(MONITORINFO)};
	if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info)) return nullptr;
	const SIZE room {info.rcMonitor.right - info.rcMonitor.left, info.rcMonitor.bottom - info.rcMonitor.top};
	return LiveCapture::startSoon(window, graphics().dxgi.Get(), room, std::move(arrived));
}

bool DwindleScene::hasPicture(LiveCapture& capture, qint64& blankSince) {
	const auto now = counter();
	if (capture.failed()) return true;
	if (const auto look = capture.look(graphics().context.Get())) {
		if (*look == LiveCapture::Look::Drawn) return true;
		if (*look == LiveCapture::Look::Empty) blankSince = 0;
		else if (blankSince == 0) blankSince = now;
	}
	return blankSince != 0 && (now - blankSince) * 1000 / frequency() >= BlankWaitMs;
}

bool DwindleScene::picturesOpening(HMONITOR monitor, HWND window) {
	auto found = scenes().find(monitor);
	return found != scenes().end() && found->second != nullptr && found->second->picturesOpening(window);
}

bool DwindleScene::hasOpenings(HMONITOR monitor) {
	auto found = scenes().find(monitor);
	return found != scenes().end() && found->second != nullptr && found->second->hasOpenings();
}

bool DwindleScene::hasOpenings() {
	return std::ranges::any_of(scenes(), [](const auto& entry) {
		return entry.second != nullptr && entry.second->hasOpenings();
	});
}

HWND DwindleScene::hostOn(HMONITOR monitor) {
	auto found = scenes().find(monitor);
	return found != scenes().end() && found->second != nullptr && found->second->visible() ? found->second->hostWindow() : nullptr;
}

void DwindleScene::letGo(HWND window) {
	for (const auto& [monitor, scene]: scenes())
		if (scene != nullptr && scene->shows(window)) scene->letGo(window);
}

HWND DwindleScene::hostOver(HWND window) {
	for (const auto& [monitor, scene]: scenes()) {
		if (scene != nullptr && scene->shows(window)) return scene->hostWindow();
	}
	return nullptr;
}

void DwindleScene::onPlacementOpen(std::function<void(HMONITOR)> open) {
	placementOpener() = std::move(open);
}

HWND DwindleScene::coverUnder(HWND window) {
	for (const auto& [monitor, scene]: scenes()) {
		if (scene != nullptr && scene->visible() && scene->held() && scene->focusedWindow() == window)
			return scene->hostWindow();
	}
	return nullptr;
}

HWND DwindleScene::specialHost() {
	for (const auto& [monitor, scene]: scenes()) {
		if (scene != nullptr && scene->visible() && scene->dim != nullptr) return scene->hostWindow();
	}
	return nullptr;
}

bool DwindleScene::holdsSpecial() {
	for (const auto& [monitor, scene]: scenes()) {
		if (scene != nullptr && scene->visible() && scene->dim != nullptr) return scene->held();
	}
	return false;
}

bool DwindleScene::animating() {
	return std::ranges::any_of(scenes(), [](const auto& entry) {
		return entry.second != nullptr && entry.second->visible() && !entry.second->held();
	});
}

void DwindleScene::setDuringDrag(bool during) { sceneDuringDrag() = during; }

void DwindleScene::dismissAll() {
	for (auto& [monitor, scene]: scenes()) retire(std::move(scene));
	for (auto& [monitor, scene]: keptScenes()) retire(std::move(scene));
	scenes().clear();
	keptScenes().clear();
}

void DwindleScene::dismissFor(HWND window) {
	std::erase_if(scenes(), [window](auto& entry) {
		const auto gone = entry.second == nullptr || !entry.second->held() || entry.second->focusedWindow() == window;
		if (gone) retire(std::move(entry.second));
		return gone;
	});
}

void DwindleScene::drop(HMONITOR monitor) {
	auto found = scenes().find(monitor);
	if (found == scenes().end()) return;
	auto scene = std::move(found->second);
	scenes().erase(found);
	if (scene != nullptr && scene->held() && scene->dim == nullptr) {
		auto& slot = keptScenes()[monitor];
		retire(std::move(slot));
		slot = std::move(scene);
		return;
	}
	retire(std::move(scene));
}

}
