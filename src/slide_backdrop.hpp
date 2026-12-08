#pragma once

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
	bool create(const QRect& monitor, const QList<HWND>& sources);
	void destroy();
	[[nodiscard]] bool ready() const { return this->host != nullptr; }
	void placeUnder(HWND cover) const;
	void show(HWND cover) const;
	void hide() const;

private:
	struct Impl;
	Impl* impl = nullptr;
	HWND host = nullptr;
};

} // namespace qs::windows
