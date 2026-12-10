#pragma once

#include <memory>
#include <vector>

#include <qlist.h>
#include <qobject.h>
#include <qrect.h>
#include <qt_windows.h>
#include <qtmetamacros.h>

namespace qs::windows {

class SlideBackdrop;
class TrackedWindow;

// The blur under windows at rest, drawn by us instead of DWM: one composition window per monitor,
// right above the wallpaper and under every window, holding the blurred wallpaper only where a
// blurred window sits. Tiled windows never overlap, so the wallpaper is all there is behind them.
class BlurLayer: public QObject {
	Q_OBJECT;

public:
	static BlurLayer* instance();
	~BlurLayer() override;
	Q_DISABLE_COPY_MOVE(BlurLayer);

	// Whether this layer draws the window's blur at rest (DWM then draws none).
	[[nodiscard]] static bool draws(TrackedWindow* window);
	[[nodiscard]] static bool isLayerWindow(HWND hwnd);

	void schedule();

private:
	BlurLayer();
	void update();

	struct Monitor {
		QRect rect;
		QList<HWND> sources;
		std::unique_ptr<SlideBackdrop> layer;
	};
	std::vector<Monitor> monitors;
	bool pending = false;
};

} // namespace qs::windows
