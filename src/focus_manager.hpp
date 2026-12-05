#pragma once

#include <qhash.h>
#include <qobject.h>
#include <qpointer.h>
#include <qstring.h>
#include <qt_windows.h>
#include <qtimer.h>

#include "focus_model.hpp"

namespace qs::windows {

class TrackedWindow;

class FocusManager
    : public QObject
    , public FocusWorld {
	Q_OBJECT;

public:
	static FocusManager* instance();
	~FocusManager() override;
	Q_DISABLE_COPY_MOVE(FocusManager);

	void start();
	[[nodiscard]] bool running() const { return this->mRunning; }

	[[nodiscard]] FocusOptions options() const { return this->model.options(); }
	void setOptions(const FocusOptions& options) { this->model.setOptions(options); }

	void activationRequested(HWND hwnd);
	void focusCurrentOrLast();
	void focusUrgentOrLast();
	[[nodiscard]] int historyIndex(const TrackedWindow* window) const;
	[[nodiscard]] TrackedWindow* focused() const;
	[[nodiscard]] HWND placeholder() const { return this->mPlaceholder; }

	[[nodiscard]] FocusFacts facts(FocusId id) const override;
	[[nodiscard]] QString activeWorkspace() const override;
	[[nodiscard]] QString activeSpecial() const override;
	[[nodiscard]] FocusId fullscreenOn(const QString& workspace) const override;
	[[nodiscard]] bool exclusiveLayerOpen() const override { return false; }
	[[nodiscard]] bool workspaceEmpty(const QString& workspace) const override;

private:
	FocusManager();

	static void onIntent(HWND hwnd);
	void onAdded(TrackedWindow* window);
	void onRemoved(TrackedWindow* window);
	void onForeground(HWND hwnd);
	void onWorkspaceShown();
	void onSpecialChanged();
	void onSliding(qsizetype to);
	void addNow(TrackedWindow* window);
	void apply(bool toWindows = true);
	void applyFocus(TrackedWindow* window, bool raise);
	void applyClear();
	void reapply();
	void createPlaceholder();

	[[nodiscard]] TrackedWindow* windowOf(FocusId id) const;
	[[nodiscard]] static FocusId idOf(const TrackedWindow* window);
	[[nodiscard]] QString workspaceOf(const TrackedWindow* window) const;
	[[nodiscard]] TrackedWindow* windowUnderCursor() const;
	[[nodiscard]] FocusId historyCandidate(FocusId closing, const QString& workspace) const;
	[[nodiscard]] bool clickedOn(HWND hwnd) const;
	[[nodiscard]] static bool busy(HWND foreground);

	FocusModel model {*this};
	bool mRunning = false;
	TrackedWindow* dying = nullptr;
	HWND mPlaceholder = nullptr;
	HWND intent = nullptr;
	ULONGLONG intentAt = 0;
	HWND applied = nullptr;
	ULONGLONG appliedAt = 0;
	ULONGLONG systemUiAt = 0;
	QHash<HWND, ULONGLONG> mappedAt;
	QHash<HWND, ULONGLONG> urgentAt;
	HWND urgent = nullptr;
	qsizetype showing = -1;
	mutable QHash<HWND, QString> workspaces;
	int corrections = 0;
	ULONGLONG correctionsSince = 0;
	QTimer busyTimer;
};

} // namespace qs::windows
