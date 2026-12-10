#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <vector>

#include <d3d11.h>
#include <dcomp.h>

#include <qlist.h>
#include <qrect.h>
#include <qt_windows.h>
#include <qtypes.h>

#include "blur_sources.hpp"
#include "dwindle_scene_geometry.hpp"
#include "inactive_dim.hpp"

namespace qs::windows {

// The sliding desktops, or special workspaces, inside a composition window: one container for each, moved by DWM
// itself with an animation, instead of one thumbnail placed by us per window and frame. Each window's
// blur lies inside its desktop and moves the opposite way, so the wallpaper in it stays put.
// Main thread only. Switched on with RICEPORT_SLIDE_STAGE=1.
class SlideStage {
public:
	struct Window {
		// The window copied, or the still picture standing in for it.
		HWND source = nullptr;
		qsizetype desktop = -1;
		// Where it shows on its desktop, in the monitor's coordinates.
		QRect rect;
		// The part of the source shown; empty: its visible frame.
		QRect region;
		float radius = 0;
		bool blurred = false;
		// Blurs the windows under it as well as the wallpaper.
		bool seesWindows = false;
		DimLevel alpha {.from = 1, .to = 1};
		std::optional<DimLevel> dim;
		// How dark a sheet over what its blur sees is when the motion's alpha is whole: the special's dim.
		double veil = 0;
	};
	struct Motion {
		qsizetype desktop = -1;
		double from = 0;
		double to = 0;
		double fromY = 0;
		double toY = 0;
		double alphaFrom = 1;
		double alphaTo = 1;
		// QueryPerformanceCounter.
		qint64 start = 0;
		double seconds = 0;
		dwindle::Curve curve;
		bool operator==(const Motion&) const = default;
	};

	SlideStage();
	~SlideStage();
	SlideStage(const SlideStage&) = delete;
	SlideStage& operator=(const SlideStage&) = delete;

	[[nodiscard]] static bool wanted();
	// The time as QueryPerformanceCounter counts it.
	[[nodiscard]] static qint64 ticks(std::chrono::steady_clock::time_point time);

	// Draws inside `host`, over what `root` already holds. `sources` are the wallpaper windows, bottom first;
	// with `still` their blur comes from a picture made ahead of time.
	bool attach(HWND host, IDCompositionDesktopDevice* device, IDCompositionVisual2* root, ID3D11Device* d3d,
	            const QRect& monitor, const QList<HWND>& sources, bool still = true);
	void detach();
	[[nodiscard]] bool attached() const;
	[[nodiscard]] bool showing() const;

	// What stays still behind everything that moves, for the live blurs made from now on: these windows, bottom
	// first, down to the wallpaper. Empty: the wallpaper alone.
	void setBackdrop(const QList<blur::Behind>& windows);
	// `windows` go bottom first. Everything reaches the screen in one commit. False: nothing changed on screen.
	bool show(const std::vector<Window>& windows, const std::vector<Motion>& motions);
	void clear();

private:
	struct Impl;
	std::unique_ptr<Impl> impl;
};

} // namespace qs::windows
