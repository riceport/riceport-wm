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
	// The picture that any of them has of this wallpaper, copied for another composition device. Null when none has it.
	static Microsoft::WRL::ComPtr<IDCompositionSurface> copyFor(IDCompositionDevice* composition, ID3D11DeviceContext* context,
	                                                            HWND window, const QRect& monitor);
	// A slide may be showing the picture: it is not repainted under it.
	void setBusy(bool busy) { this->busy = busy; }

private:
	void capturePicture();
	void arrived();
	void render();
	void setFresh(bool fresh);
	// A grid of the picture's pixels, read back. Empty if it could not be.
	[[nodiscard]] std::vector<quint32> sample() const;
	bool paint();
	bool drawInto(IDXGISurface* into, POINT offset, ID2D1Effect* blurred);
	void paintShared(ID2D1Effect* blurred);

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
	ComPtr<ID3D11Texture2D> shared;
	HANDLE sharedHandle = nullptr;
	QRect monitor;
	HWND window = nullptr;
	QRect area;
	bool fresh = false;
	bool busy = false;
	// Given up once already: the next try is short.
	bool restless = false;
	QElapsedTimer changing;
	QElapsedTimer looked;
	int handed = 0;
	// Before the timers go, so that nothing is queued on them any more.
	QTimer calm;
	QTimer again;
	std::unique_ptr<LiveCapture> capture;
};

} // namespace qs::windows
