#pragma once

#include <map>
#include <memory>
#include <vector>

#include <qrect.h>
#include <qregion.h>
#include <qt_windows.h>

namespace qs::windows {

// The dim of the windows without focus while the desktops slide: one window right over the cover, with the shades
// of each desktop in a block that moves whole. As thumbnails over the windows' own, they made DWM copy and blend
// every window again in each frame, three times the cost of the slide without them.
class SlideShades {
public:
	struct Shade {
		HWND window = nullptr;
		qsizetype desktop = -1;
		// Monitor coordinates with the desktop in place. The region is the part of the window that shows.
		QRect rect;
		QRegion region;
		float radius = 0;
		// Of 255.
		int level = 0;
	};

	SlideShades();
	~SlideShades();
	SlideShades(const SlideShades&) = delete;
	SlideShades& operator=(const SlideShades&) = delete;
	SlideShades(SlideShades&&) = delete;
	SlideShades& operator=(SlideShades&&) = delete;

	// Hidden and empty. Keeps the one there is when the monitor is the same.
	bool create(const QRect& monitor);
	[[nodiscard]] bool ready() const { return this->impl != nullptr; }
	[[nodiscard]] HWND window() const;
	void placeOver(HWND cover) const;
	// Where each desktop is now, and how dark its windows are. Desktops without an offset are not drawn.
	void sync(const std::vector<Shade>& shades, const std::map<qsizetype, int>& offsets);
	// Until DWM has what sync() gave it.
	void settle() const;
	void clear();

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
};

} // namespace qs::windows
