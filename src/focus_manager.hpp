#pragma once

#include <qlist.h>
#include <qobject.h>
#include <qpointer.h>
#include <qt_windows.h>
#include <qtimer.h>

namespace qs::windows {

class TrackedWindow;

class FocusManager: public QObject {
	Q_OBJECT;

public:
	static FocusManager* instance();

	[[nodiscard]] int followMouse() const { return this->mFollowMouse; }
	void setFollowMouse(int mode);
	[[nodiscard]] int focusOnClose() const { return this->mFocusOnClose; }
	void setFocusOnClose(int mode) { this->mFocusOnClose = mode; }

	void hover(POINT point);
	[[nodiscard]] TrackedWindow* lastFocusedOn(qint32 desktop, const TrackedWindow* except = nullptr) const;

private:
	FocusManager();
	~FocusManager() override = default;
	Q_DISABLE_COPY_MOVE(FocusManager);

	void noteActive();
	void desktopChanged();
	void windowRemoved(TrackedWindow* window);
	void refocusCurrent(const TrackedWindow* except, bool underCursor);
	[[nodiscard]] static bool focusable(TrackedWindow* window);
	[[nodiscard]] static TrackedWindow* windowUnder(POINT point);
	static void focus(TrackedWindow* window, bool keepStacking);

	QList<QPointer<TrackedWindow>> history;
	QPointer<TrackedWindow> active;
	QTimer desktopTimer;
	int desktopRetries = 0;
	int mFollowMouse = 1;
	int mFocusOnClose = 0;
};

} // namespace qs::windows
