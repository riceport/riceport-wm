#pragma once

#include <functional>
#include <memory>
#include <vector>

#include <qlist.h>
#include <qobject.h>
#include <qrect.h>
#include <qt_windows.h>
#include <qtimer.h>
#include <qtmetamacros.h>

namespace qs::windows {

// What lies behind the shell's blurred panels, as Hyprland's layers blur it (xray off): the wallpaper and the
// windows under each panel, with their own blur and opacity, put together from their captures and blurred. A video
// wallpaper is followed picture by picture. One picture per monitor, shared with the shell, which draws it under its
// panels (src/windows/panel_backdrop.cpp there). Only the parts the panels cover (their input masks) are made
// again, and only when something under them drew or moved. Main thread only.
class PanelBehind: public QObject {
	Q_OBJECT;

public:
	static PanelBehind* instance();
	~PanelBehind() override;
	Q_DISABLE_COPY_MOVE(PanelBehind);

	// The parts of the screen a panel that blurs covers, in screen pixels. Empty when it no longer blurs.
	void setZones(qint64 panel, HWND hwnd, const QList<QRect>& zones);

	struct Shared {
		QRect monitor;
		quintptr handle = 0;
		quint64 painted = 0;
	};
	[[nodiscard]] std::vector<Shared> shared() const;
	// Runs on the main thread whenever shared() may have changed.
	void setPublished(std::function<void()> published) { this->published = std::move(published); }

	struct Impl;

private:
	PanelBehind();
	void tick();

	std::unique_ptr<Impl> impl;
	std::function<void()> published;
	QTimer timer;
};

} // namespace qs::windows
