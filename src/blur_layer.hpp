#pragma once

#include <memory>
#include <vector>

#include <qlist.h>
#include <qobject.h>
#include <qrect.h>
#include <qtimer.h>
#include <qt_windows.h>
#include <qtmetamacros.h>

namespace qs::windows {

class SlideBackdrop;
class TrackedWindow;

// The blur under windows at rest, drawn by us instead of DWM. Tiled windows never overlap, so the
// wallpaper is all there is behind them: one composition window per monitor, right above the
// wallpaper and under every window, holds the blurred wallpaper only where a blurred tiled window
// sits. A floating window gets its own composition window right under it, blurring the wallpaper
// and the windows behind it.
class BlurLayer: public QObject {
	Q_OBJECT;

public:
	static BlurLayer* instance();
	~BlurLayer() override;
	Q_DISABLE_COPY_MOVE(BlurLayer);

	// Whether the per-monitor layer draws the window's blur at rest.
	[[nodiscard]] static bool draws(TrackedWindow* window);
	// Whether a composition window of its own under it draws the window's blur at rest.
	[[nodiscard]] static bool floats(TrackedWindow* window);
	// Either of them: DWM then draws none.
	[[nodiscard]] static bool ours(TrackedWindow* window);
	[[nodiscard]] static bool isLayerWindow(HWND hwnd);
	// The composition window drawing a floating window's blur, if it has one.
	[[nodiscard]] HWND floatBlurWindow(HWND window) const;
	// The window of the layer holding the tiled windows' blur on a monitor, if it has one.
	[[nodiscard]] HWND layerWindow(const QRect& monitor) const;

	// Any thread: the pointer moved.
	static void notePointer();

	// The shell's panels blur the wallpaper: each monitor keeps its picture of it (BlurredWallpaper), even with
	// no blurred window to show.
	void setWallpaperWanted(bool wanted);

	void schedule();
	// Brings every blur up to date now and waits for it to reach the screen: for whoever hands the
	// picture back to the real windows (the scene, before it hides).
	void settleNow();
	// The same without waiting.
	void updateNow();

private:
	BlurLayer();
	void update();
	void onOrder(HWND window, bool lowered);
	void pointerMoved();
	void calm();
	void updateFloats(const QList<HWND>& floating);

	struct Monitor {
		QRect rect;
		QList<HWND> sources;
		std::unique_ptr<SlideBackdrop> layer;
	};
	std::vector<Monitor> monitors;
	struct Floats;
	std::unique_ptr<Floats> floatsImpl;
	bool pending = false;
	QTimer orderTimer;
	QTimer calmTimer;
	bool watchingPointer = false;
	bool wallpaperWanted = false;
};

} // namespace qs::windows
