#pragma once

#include <qfile.h>
#include <qhash.h>
#include <qset.h>
#include <qobject.h>
#include <qstring.h>
#include <qt_windows.h>
#include <qtimer.h>

#include "focus_model.hpp"

namespace qs::windows {

class TrackedWindow;

class FocusShadow
    : public QObject
    , public FocusWorld {
	Q_OBJECT;

public:
	static FocusShadow* instance();
	~FocusShadow() override = default;
	Q_DISABLE_COPY_MOVE(FocusShadow);

	void start();
	void setOptions(const FocusOptions& options);
	[[nodiscard]] FocusOptions options() const { return this->model.options(); }
	void activationRequested(HWND hwnd);
	static void notePointer(POINT point);
	void focusCurrentOrLast();
	void focusUrgentOrLast();
	[[nodiscard]] bool ownsWorkspaceFocus() const { return this->mRunning && this->mDriveWorkspace; }
	[[nodiscard]] HWND placeholder() const { return this->mPlaceholder; }
	[[nodiscard]] HWND focusAfterSwitch(qsizetype desktop) const;

	[[nodiscard]] FocusFacts facts(FocusId id) const override;
	[[nodiscard]] QString activeWorkspace() const override;
	[[nodiscard]] QString activeSpecial() const override;
	[[nodiscard]] FocusId fullscreenOn(const QString& workspace) const override;
	[[nodiscard]] bool exclusiveLayerOpen() const override { return false; }
	[[nodiscard]] bool workspaceEmpty(const QString& workspace) const override;

private:
	FocusShadow();

	void onAdded(TrackedWindow* window);
	void onRemoved(TrackedWindow* window);
	[[nodiscard]] bool switchUnderway() const;
	[[nodiscard]] bool switchingTo(const TrackedWindow* window) const;
	void onForeground(HWND hwnd);
	void onWorkspaceShown();
	void onSpecialChanged();
	void settle();
	QList<FocusEffect> report(const QString& cause);
	void applyDispatch(const QList<FocusEffect>& effects, const QString& tag);
	void write(const QString& line);
	void waitForWorkspace();
	void applyWorkspaceFocus(bool retry);
	void applyFocus(const QString& tag, bool retry);
	bool keyboardHeldByLayer(const QString& tag, HWND foreground, HWND target, bool quiet);
	void onPointer();
	void focusWithoutRaise(HWND target);
	[[nodiscard]] FocusId hovered(POINT point) const;
	// Whether the window's box holds the point. A tile's box is its place in the layout, as in Hyprland:
	// while the tiles animate the real window may be parked off screen.
	[[nodiscard]] static bool boxHolds(const TrackedWindow* window, QPoint point);
	[[nodiscard]] HWND hoveredOn(POINT point, qsizetype desktop) const;
	[[nodiscard]] static bool foreignForeground();
	void rememberTiling();
	[[nodiscard]] FocusId closeCandidate(HWND closing, const QRect& rect) const;
	void createPlaceholder();

	[[nodiscard]] FocusFacts liveFacts(const TrackedWindow* window) const;
	[[nodiscard]] QString workspaceOf(const TrackedWindow* window) const;
	[[nodiscard]] QString label(HWND hwnd) const;
	[[nodiscard]] FocusId underCursor() const;
	[[nodiscard]] FocusId historyCandidate(FocusId closing, const QString& workspace) const;
	[[nodiscard]] bool clickedOn(HWND hwnd) const;

	FocusModel model {*this};
	bool mRunning = false;
	HWND dying = nullptr;
	// Fullscreen windows that minimized themselves right after losing the keyboard (games do), restored
	// when their desktop is shown again, as Hyprland has no minimizing and the game would look gone.
	void watchMinimize(TrackedWindow* window);
	[[nodiscard]] HWND selfMinimizedOn(qsizetype desktop) const;
	QHash<HWND, ULONGLONG> lostWhileFullscreen;
	QSet<HWND> selfMinimized;
	HWND lastForegroundTop = nullptr;
	FocusFacts dyingFacts;
	mutable QHash<HWND, QString> labels;
	QHash<HWND, ULONGLONG> activatedAt;
	QFile file;
	QTimer settleTimer;
	bool mDriveWorkspace = true;
	HWND mPlaceholder = nullptr;
	QTimer workspaceTimer;
	// Windows hides pointer input from our mouse hook while a more elevated window is in front, so poll it then.
	QTimer elevatedPointerTimer;
	POINT elevatedPointer {};
	HWND elevatedForeground = nullptr;
	int elevatedMisses = 0;
	void watchElevatedPointer(HWND foreground);
	int workspaceWaits = 0;
	ULONGLONG workspaceAppliedAt = 0;
	ULONGLONG closedAt = 0;
	POINT lastPointer {};
	HWND slideHover = nullptr;
	HWND urgent = nullptr;
	bool movedDuringSlide = false;
	bool pointerKnown = false;
	QHash<HWND, bool> tiled;
	int matches = 0;
	int differences = 0;
};

} // namespace qs::windows
