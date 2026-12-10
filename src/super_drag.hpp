#pragma once

#include <functional>
#include <thread>

#include <qt_windows.h>

#include <qobject.h>
#include <qtclasshelpermacros.h>
#include <qtimer.h>
#include <qtmetamacros.h>

namespace qs::windows {

class SuperDragManager: public QObject {
	Q_OBJECT;

public:
	~SuperDragManager() override;
	Q_DISABLE_COPY_MOVE(SuperDragManager);

	static SuperDragManager* instance();

	[[nodiscard]] bool enabled() const { return this->mEnabled; }
	void setEnabled(bool enabled);
	void setWheelColumns(bool enabled);
	static void setSuspended(bool suspended);
	[[nodiscard]] bool focusFollowsMouse() const { return this->mFocusFollowsMouse; }
	void setFocusFollowsMouse(bool enabled);
	enum class WheelBind { Workspace, OccupiedWorkspace, MoveWindow };
	void setWorkspaceWheel(std::function<void(int steps, WheelBind bind)> handler);

	static bool onMouseHook(WPARAM message, const MSLLHOOKSTRUCT* info);
	static void onHookStopped();
	// A Super drag is holding a window.
	[[nodiscard]] bool dragging() const { return this->guiDrag.hwnd != nullptr; }

signals:
	void enabledChanged();
	void focusFollowsMouseChanged();

private:
	explicit SuperDragManager(QObject* parent);
	void onHover(POINT point, bool byLayout = false);

	struct GuiDrag {
		HWND hwnd = nullptr;
		bool tiledResize = false;
		bool notified = false;
	};

	bool startWorker();
	void stopWorker();

	LRESULT onStarted(HWND hwnd, LPARAM flags);
	void onTiledResize();
	void onEnded(HWND hwnd, LPARAM delta);
	void unstage();
	static bool onWheel(WPARAM message, const MSLLHOOKSTRUCT* info);
	void finishGuiDrag(const POINT* delta);

	static LRESULT CALLBACK messageWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
	static void workerMain();

	HWND messageWindow = nullptr;
	std::thread worker;
	bool workerRunning = false;
	bool mEnabled = false;
	bool wheelColumns = false;
	bool mFocusFollowsMouse = false;
	std::function<void(int, WheelBind)> workspaceWheel;
	GuiDrag guiDrag;
	QTimer unstageTimer;
	HWND unstaging = nullptr;
	ULONGLONG unstageUntil = 0;

	void onNativeDragStarted(HWND hwnd);
	void onNativeDragEnded(HWND hwnd);
	HWND nativeDrag = nullptr;
	RECT nativeDragOrigin {};
};

} // namespace qs::windows
