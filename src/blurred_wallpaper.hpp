#pragma once

#include <functional>
#include <memory>
#include <vector>

#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <wrl/client.h>

#include <qelapsedtimer.h>
#include <qrect.h>
#include <qt_windows.h>
#include <qtimer.h>

#include "live_capture.hpp"

namespace qs::windows {

// The wallpaper already blurred. A live blur costs the GPU for each window and frame, and DWM now and
// then leaves it out of a frame; a picture has neither problem. Main thread only.
class BlurredWallpaper {
public:
	// `changed` runs whenever picture() starts or stops being there.
	explicit BlurredWallpaper(std::function<void()> changed = {});
	BlurredWallpaper(const BlurredWallpaper&) = delete;
	BlurredWallpaper& operator=(const BlurredWallpaper&) = delete;
	BlurredWallpaper(BlurredWallpaper&&) = delete;
	BlurredWallpaper& operator=(BlurredWallpaper&&) = delete;
	~BlurredWallpaper();

	void start(IDCompositionDesktopDevice* composition, ID3D11Device* d3d, HWND window, const QRect& monitor);
	// Null while the wallpaper is changing.
	[[nodiscard]] IDCompositionSurface* picture() const { return this->fresh ? this->surface.Get() : nullptr; }
	// The wallpaper never rests (a video): a MovingWallpaper can follow it. `changed` also runs when this changes.
	[[nodiscard]] bool movingOn() const { return this->moving && !this->fresh; }
	// The picture that any of them has of this wallpaper, copied for another composition device. Null when none has it.
	static Microsoft::WRL::ComPtr<IDCompositionSurface> copyFor(IDCompositionDevice* composition, ID3D11DeviceContext* context,
	                                                            HWND window, const QRect& monitor);
	// The last picture blurred of a wallpaper that never rests, for a MovingWallpaper to go on from.
	static Microsoft::WRL::ComPtr<IDCompositionSurface> lastOfMoving(IDCompositionDevice* composition, ID3D11DeviceContext* context,
	                                                                 HWND window, const QRect& monitor);
	// A slide may be showing the picture: it is not repainted under it.
	void setBusy(bool busy) { this->busy = busy; }

	// A picture other processes can open (a legacy shared handle), of the monitor's whole area.
	struct Shared {
		QRect monitor;
		quintptr handle = 0;
		// Grows every time a picture is painted into it.
		quint64 painted = 0;
		bool operator==(const Shared&) const = default;
	};
	// The newest shared picture of each monitor's wallpaper.
	[[nodiscard]] static std::vector<Shared> shared();
	// `published` runs on the main thread whenever shared() may have changed.
	static void setPublished(std::function<void()> published);

private:
	void capturePicture();
	void arrived();
	void render();
	void setFresh(bool fresh);
	void setMoving(bool moving);
	// A grid of the picture's pixels, read back. Empty if it could not be.
	[[nodiscard]] std::vector<quint32> sample() const;
	bool paint();
	[[nodiscard]] static bool opaque(const std::vector<quint32>& pixels);
	void paintShared(ID2D1Effect* blurred);
	void shareNewest();

	template <typename T>
	using ComPtr = Microsoft::WRL::ComPtr<T>;

	std::function<void()> changed;
	ComPtr<IDCompositionDesktopDevice> composition;
	ComPtr<ID3D11Device> d3d;
	ComPtr<ID2D1DeviceContext> draw;
	ComPtr<ID3D11Texture2D> kept;
	SIZE keptSize {};
	std::vector<quint32> painted;
	ComPtr<IDCompositionSurface> surface;
	// The same picture where other Direct3D devices can open it.
	ComPtr<ID3D11Texture2D> sharedPicture;
	HANDLE sharedHandle = nullptr;
	quint64 sharedPainted = 0;
	QRect monitor;
	HWND window = nullptr;
	QRect area;
	bool fresh = false;
	bool busy = false;
	// What is shared is a picture of the wallpaper that does not rest.
	bool moving = false;
	// Since it last changed, for the log.
	QElapsedTimer changing;
	// Its change is being followed: told to whoever shows its blur, until it rests again.
	bool followed = false;
	QElapsedTimer looked;
	int handed = 0;
	// Before the timers go, so that nothing is queued on them any more.
	QTimer calm;
	std::unique_ptr<LiveCapture> capture;
};

// The blur of a wallpaper that never rests (a video), for as long as an animation lasts: blurred once for each picture
// of it, like Hyprland's new_optimizations, and shared by every window that shows it. Main thread only.
class MovingWallpaper {
public:
	// Null unless the wallpaper is known to be moving and there is a picture to start from.
	// `arrived` runs on a capture thread whenever the wallpaper has a new picture, for whoever steps it without a clock.
	static std::unique_ptr<MovingWallpaper> follow(IDCompositionDevice* composition, ID3D11DeviceContext* context, HWND window,
	                                               const QRect& monitor, std::function<void()> arrived = {});
	[[nodiscard]] IDCompositionSurface* picture() const { return this->surface.Get(); }
	// Repaints the picture if the wallpaper has moved on. True when there is something to commit.
	bool step();
	[[nodiscard]] int painted() const { return this->pictures; }

private:
	MovingWallpaper() = default;
	template <typename T>
	using ComPtr = Microsoft::WRL::ComPtr<T>;
	ComPtr<ID3D11DeviceContext> context;
	ComPtr<ID2D1DeviceContext> draw;
	ComPtr<ID2D1Effect> blur;
	ComPtr<IDCompositionSurface> surface;
	QRect area;
	int pictures = 0;
	std::unique_ptr<LiveCapture> capture;
};

} // namespace qs::windows
