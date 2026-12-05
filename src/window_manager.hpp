#pragma once

#include <qt_windows.h>

#include <qcolor.h>
#include <qelapsedtimer.h>
#include <qobject.h>
#include <qpointer.h>
#include <qstring.h>
#include <qtclasshelpermacros.h>
#include <qtimer.h>
#include <qtmetamacros.h>
#include <qtypes.h>

namespace qs::windows {

class TrackedWindow;
class WindowTracker;
class VirtualDesktops;

class WorkspaceBehavior: public QObject {
	Q_OBJECT;

public:
	static WorkspaceBehavior* instance();
	Q_DISABLE_COPY_MOVE(WorkspaceBehavior);

	[[nodiscard]] bool backAndForth() const { return this->mBackAndForth; }
	void setBackAndForth(bool enabled);
	[[nodiscard]] qint32 warpOnChange() const { return this->mWarpOnChange; }
	void setWarpOnChange(qint32 mode);
	[[nodiscard]] bool hideSwitchPopup() const { return this->mHideSwitchPopup; }
	void setHideSwitchPopup(bool enabled);

	[[nodiscard]] qsizetype previousDesktop() const;
	void prepareWarp(qsizetype desktop, bool fromActive = false);
	void warpToActive();
	void expectFocus(qsizetype desktop);
	void expectSwitchFocus(qsizetype desktop);

signals:
	void backAndForthChanged();
	void warpOnChangeChanged();
	void hideSwitchPopupChanged();

private:
	explicit WorkspaceBehavior(QObject* parent);
	~WorkspaceBehavior() override;

	void onCurrentChanged();
	void onForeground(HWND hwnd);
	void tryWarp();
	void cancelWarp();
	void warpToTopmost();
	void watchTracker();
	void repairFocus();
	void updateSwitchPopup();
	[[nodiscard]] static bool cursorOverShell();
	static void warpCursor(HWND hwnd);

	VirtualDesktops* desktops = nullptr;
	WindowTracker* tracker = nullptr;

	bool mBackAndForth = false;
	qint32 mWarpOnChange = 0;
	bool mHideSwitchPopup = true;
	HWND switchPopup = nullptr;

	GUID currentId {};
	qsizetype currentIndex = -1;
	GUID previousId {};
	qsizetype previousIndex = -1;

	qsizetype warpDesktop = -1;
	qint64 warpDeadline = 0;
	QPointer<TrackedWindow> warpFrom;
	QTimer fallbackTimer;

	qsizetype focusDesktop = -1;
	const void* lastActive = nullptr;
	QTimer focusTimer;
	QElapsedTimer sinceSwitch;
};

} // namespace qs::windows
