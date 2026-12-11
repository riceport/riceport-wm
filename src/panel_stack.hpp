#pragma once

#include <functional>

#include <qhash.h>
#include <qlist.h>
#include <qset.h>
#include <qt_windows.h>
#include <qtclasshelpermacros.h>
#include <qtypes.h>

namespace qs::windows {

class PanelStack {
public:
	enum class Layer : quint8 {
		Background = 0,
		Bottom = 1,
		Top = 2,
		Overlay = 3,
	};

	struct Panel {
		qint64 id = 0;
		HWND hwnd = nullptr;
		Layer layer = Layer::Top;
		bool embedded = false;
	};

	using LayerRequest = std::function<void(qint64 id)>;

	static PanelStack* instance();

	void setLayerRequest(LayerRequest request);

	void updatePanel(const Panel& panel);
	void forgetPanel(qint64 id);
	void addPanel(qint64 id);
	void removePanel(qint64 id);
	void stack(qint64 id);
	void setFullscreenAppActive(bool active);
	void setTrackedFullscreen(bool active);

	[[nodiscard]] QList<HWND> aboveWindowHandles() const;
	// A panel of a layer above the windows, wherever it is stacked now: a fullscreen window sends a bar below
	// itself, out of the topmost band, where one as big as the screen passes for the wallpaper.
	[[nodiscard]] bool isAbovePanel(HWND hwnd) const;
	// What lies behind every window: the desktop itself or a panel of a layer below the windows. Being ours and as
	// big as the screen is not enough: so are the bar, the scene and the window that draws a drag.
	[[nodiscard]] bool isWallpaper(HWND hwnd) const;
	// The top layer's panels still over a managed window that goes fullscreen, from the lowest to the highest:
	// as in Hyprland they fade out over it, whatever each dot calls them.
	[[nodiscard]] QList<HWND> panelsOverFullscreen(HMONITOR monitor) const;
	// The way back: the same panels stay under the scene, which fades their copies in, until it is over.
	void prepareReturn(HMONITOR monitor);
	void placeReturning(HMONITOR monitor);
	void finishReturn(HMONITOR monitor);
	[[nodiscard]] QList<HWND> returningPanels(HMONITOR monitor) const;
	void prepareFullscreenBarHandoff(HMONITOR monitor);
	void finishFullscreenBarHandoff(HMONITOR monitor, bool presenting);
	void setDwindleBarAbove(HMONITOR monitor, bool above);
	QList<HWND> raiseDemoted();
	void restack(const QList<HWND>& hwnds);
	void setCoverActive(bool active);
	void setCoverOverPanels(bool active);
	void recheckFullscreenApp();
	void setShellFullscreen(const QSet<HMONITOR>& monitors, const QHash<HMONITOR, HWND>& managed);

	[[nodiscard]] static bool isCornerWindow(HWND hwnd);
	[[nodiscard]] static HWND cornerStackingAnchor();
	// Windows leaves a plain window placed under the last topmost one out of the band, and still reports success.
	// Called before placing it there, it goes over everything first and comes down from within.
	static void liftIntoBand(HWND hwnd, HWND after, UINT flags);
	[[nodiscard]] static bool staysAbove(HWND hwnd);
	[[nodiscard]] HWND layerAnchor(const std::function<bool(HWND)>& skip = {}) const;
	bool applyLayers(const QList<HWND>& chain);
	void lowerBackgrounds();

private:
	PanelStack() = default;
	Q_DISABLE_COPY_MOVE(PanelStack);

	[[nodiscard]] QList<Panel> members() const;
	void requestLayer(qint64 id) const;
	void restackHwnd(HWND hwnd, HWND insertAfter, bool raiseOverlays);
	[[nodiscard]] bool fullscreenAppActive() const;
	[[nodiscard]] bool shellFullscreen(HWND hwnd) const;
	[[nodiscard]] bool barLeavingScreen(const Panel& panel) const;
	[[nodiscard]] HWND managedFullscreenForBar(const Panel& panel) const;
	[[nodiscard]] bool holdingFullscreenBar(HWND hwnd) const;
	[[nodiscard]] bool dwindleBarAbove(const Panel& panel) const;
	void restackTop();

	LayerRequest layerRequest;
	QHash<qint64, Panel> info;
	QList<qint64> order;
	bool mCoverActive = false;
	bool mCoverOverPanels = false;
	bool mFullscreenApp = false;
	bool mTrackedFullscreen = false;
	bool mFullscreenBehind = false;
	QSet<HMONITOR> mShellFullscreen;
	QHash<HMONITOR, HWND> mManagedFullscreen;
	QSet<HMONITOR> mFullscreenBarHandoffs;
	QHash<HMONITOR, QSet<HWND>> mReturning;
	QSet<HMONITOR> mFullscreenBarTransition;
	QHash<HMONITOR, quint64> mBarTransitionGeneration;
	QSet<HMONITOR> dwindleBarMonitors;
};

} // namespace qs::windows
