#pragma once

#include <vector>

#include <d3d11.h>
#include <dcomp.h>

#include <qlist.h>
#include <qrect.h>
#include <qt_windows.h>

namespace qs::windows {

// The wallpaper under the desktop slide, in its own composition window right below the slide's
// cover: the cover then only holds the sliding windows, so something can be drawn between the two.
class SlideBackdrop {
public:
	SlideBackdrop() = default;
	~SlideBackdrop();
	SlideBackdrop(const SlideBackdrop&) = delete;
	SlideBackdrop& operator=(const SlideBackdrop&) = delete;

	// Live copies of `sources` (the wallpaper windows) over `monitor`. False: nothing was made.
	// Without `sharp`, only the blurred copies under windows are drawn and the rest stays clear.
	// Without `topmost`, the window sits in the normal band (the blur layer, right above the wallpaper).
	bool create(const QRect& monitor, const QList<HWND>& sources, bool sharp = true, bool topmost = true);
	// From now on the blurs come from a picture of the wallpaper blurred ahead of time, live only while it
	// changes: at rest nothing is blurred again in each frame. Then setBlurs goes on the main thread.
	void useStill();
	// The windows that draw the wallpaper over `monitor`, bottom first.
	[[nodiscard]] static QList<HWND> wallpaperSources(const QRect& monitor);
	[[nodiscard]] HWND window() const { return this->host; }
	void destroy();
	[[nodiscard]] bool ready() const { return this->host != nullptr; }
	void placeUnder(HWND cover) const;
	void placeOver(HWND cover) const;
	// Until DWM has the last commit.
	void settle() const;
	void show(HWND cover) const;
	void hide() const;

	// A blurred copy of the wallpaper under each of these windows, clipped to its shape at `rect`
	// (in the cover's coordinates); windows left out lose theirs. Callable from the slide's thread.
	struct Blur {
		HWND window = nullptr;
		QRect rect;
		float opacity = 1.0f;
	};
	void setBlurs(const std::vector<Blur>& blurs);

	// For whoever draws in the same window, over the wallpaper. Null until `create` worked.
	[[nodiscard]] IDCompositionDesktopDevice* device() const;
	[[nodiscard]] IDCompositionVisual2* root() const;
	[[nodiscard]] ID3D11Device* d3d() const;

private:
	struct Impl;
	Impl* impl = nullptr;
	HWND host = nullptr;
};

} // namespace qs::windows
