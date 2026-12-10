#pragma once

#include "hypr_animation_styles.hpp"
#include "hypr_animations.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <dwmapi.h>
#include <qlist.h>
#include <qobject.h>
#include <qpointer.h>
#include <qrect.h>
#include <qhash.h>
#include <qset.h>
#include <qstring.h>
#include <qstringlist.h>
#include <qt_windows.h>
#include <qtclasshelpermacros.h>
#include <qtimer.h>
#include <qtmetamacros.h>

#include "inactive_dim.hpp"
#include "scratchpad_phase.hpp"
#include "slide_backdrop.hpp"
#include "slide_stage.hpp"

namespace qs::windows {

class TrackedWindow;

class Scratchpad: public QObject {
	Q_OBJECT;

public:
	static Scratchpad* instance();
	Q_DISABLE_COPY_MOVE(Scratchpad);

	[[nodiscard]] bool shown() const { return this->phase != ScratchpadPhase::Hidden; }
	[[nodiscard]] bool announced() const { return this->shown() && this->phase != ScratchpadPhase::Leaving; }
	[[nodiscard]] bool moving() const {
		return this->shown() && this->phase != ScratchpadPhase::Shown;
	}
	[[nodiscard]] HMONITOR monitor() const { return this->mMonitor; }
	[[nodiscard]] HWND dimWindow() const { return this->dim; }
	[[nodiscard]] int dimLevel() const { return this->dimAlpha; }
	// Whether the blur behind this special window is ours, at rest and sliding: a composition window under
	// it and the stage. Not with xray, where the patch draws it.
	[[nodiscard]] static bool blursItself(const TrackedWindow* window);
	// Whether the special's windows are in their place, not a copy of them on its way.
	[[nodiscard]] bool resting() const { return this->phase == ScratchpadPhase::Shown || this->landing; }
	// The other windows of the special while `window` covers them all; empty otherwise.
	[[nodiscard]] QList<HWND> coveredBy(HWND window) const;
	[[nodiscard]] bool contains(const TrackedWindow* window) const;
	[[nodiscard]] bool containsWindow(HWND hwnd) const;
	[[nodiscard]] static bool holds(const TrackedWindow* window);
	static void raiseWindow(HWND hwnd);

	void toggle();
	void toggle(const QString& name);
	void open(const QString& name);
	void add(TrackedWindow* window, bool follow);
	void add(TrackedWindow* window, bool follow, const QString& name);
	void remove(TrackedWindow* window);

	[[nodiscard]] static QString normalName(const QString& name);
	[[nodiscard]] static bool stashes(const TrackedWindow* window);
	[[nodiscard]] QString activeName() const { return this->mActive; }
	[[nodiscard]] QString nameOf(const TrackedWindow* window) const;
	[[nodiscard]] QStringList names() const;
	[[nodiscard]] qint32 idFor(const QString& name);
	[[nodiscard]] QString nameForId(qint32 id) const;

	static void restoreForCrash();

signals:
	void shownChanged();
	void announcedChanged();
	void membershipChanged();

private:
	explicit Scratchpad(QObject* parent);
	~Scratchpad() override;

	struct Entry {
		QPointer<TrackedWindow> window;
		HWND hwnd = nullptr;
		QRect rect;
		QRect floating;
	};

	void rememberFloating();
	void placeFloating();
	[[nodiscard]] bool floats(const Entry& entry) const;
	// `why` goes to the log when the special closes.
	bool handle(ScratchpadEvent event, const QString& why = {});
	void prepare();
	void enter();
	void leave();
	void hideNow(const QString& why);
	void slide(bool in);
	void closeCover();
	void placeCover();
	void layoutCover(QPointF offset, float alpha);
	[[nodiscard]] HyprWorkspaceMotion specialMotion(bool in, double& ms, HyprBezier& curve) const;
	void startOutgoing();
	void runOutgoing();
	void finishOutgoing();
	void runSlide();
	void onSlideDone();
	void waitForTakeoff(int generation, int tries);
	void moveReal(int offset);
	void jumpReal(int offset);
	void openCover(bool show);
	// The composition window the special workspaces slide in, kept from one opening to the next.
	bool prepareStage();
	bool openStage(bool show);
	// Brings the stage to what is entering, leaving and on its way out.
	bool syncCover();
	void placeXrayBlurs();
	void finishHide();
	[[nodiscard]] int slideDistance() const;
	void park(Entry& entry);
	void releaseAll();
	void prune();
	void showDim();
	void placeDim();
	void order();
	[[nodiscard]] QList<HWND> layerChain() const;
	void focusBelow();
	void onForeground(HWND hwnd);
	void dropLifted();
	void hideDim();
	void stepDim();
	void relayout();
	[[nodiscard]] HWND focusCandidate() const;
	void onWindowAdded(TrackedWindow* window);
	void onWindowRemoved(TrackedWindow* window);
	void onActiveWindowChanged();
	static LRESULT CALLBACK dimProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

	void activate(const QString& name);
	void stash(TrackedWindow* window, const QString& name);
	bool removeStashed(TrackedWindow* window, bool restore);

	QList<Entry> entries;
	QString mActive = QStringLiteral("special");
	QHash<QString, QList<Entry>> stashed;
	QHash<QString, qint32> ids;
	ScratchpadPhase phase = ScratchpadPhase::Hidden;
	qsizetype openedDesktop = -1;
	HMONITOR mMonitor = nullptr;
	ULONGLONG shownAt = 0;
	HWND dim = nullptr;
	int dimAlpha = 0;
	int dimTarget = 0;
	QTimer dimTimer;
	QTimer orderTimer;
	// decoration:blur:xray: the blurred wallpaper right under the special windows, so the blur DWM
	// draws behind them takes in the wallpaper, not the windows of the workspace below.
	SlideBackdrop xrayPatch;
	QTimer xrayTimer;
	// The special windows given a patch (their blur is drawn by it, not by DWM). Read by the slide
	// thread, so under slideMutex.
	QSet<HWND> xrayBlurred;
	void showXrayPatch();
	void hideXrayPatch();
	void followXrayPatch();
	void markXrayBlurred();
	QSet<HWND> lifted;
	int orderRetries = 0;
	struct CoverThumb {
		HWND hwnd = nullptr;
		HTHUMBNAIL thumbnail = nullptr;
		QRect frame;
		HTHUMBNAIL shade = nullptr;
		DimLevel level;
	};
	static void layoutThumbs(const QList<CoverThumb>& thumbs, QPoint origin, QPointF offset, float alpha);
	// What slides, bottom first, without any thumbnail yet.
	[[nodiscard]] QList<CoverThumb> coverWindows(bool show) const;
	SlideBackdrop stageHost;
	// After its host, to go first.
	SlideStage stage;
	QRect stageMonitor;
	QList<HWND> stageSources;
	bool stageStill = false;
	// Whether `cover` is the stage's window instead of one with thumbnails.
	std::atomic<bool> coverStaged = false;
	// Each opening slides in a container of its own, so the one leaving keeps its place when another enters.
	qsizetype stageSerial = 0;
	std::vector<SlideStage::Window> stageWindows;
	SlideStage::Motion stageMotion;
	std::vector<SlideStage::Window> outWindows;
	SlideStage::Motion outStageMotion;
	HWND cover = nullptr;
	QPoint coverOrigin;
	QList<CoverThumb> coverThumbs;
	std::mutex slideMutex;
	std::thread slideWorker;
	std::atomic<bool> slideStop = false;
	HWND outCover = nullptr;
	QPoint outOrigin;
	QList<CoverThumb> outThumbs;
	std::thread outWorker;
	std::atomic<bool> outStop = false;
	bool slideDoneSent = false;
	int slideGeneration = 0;
	int realOffset = 0;
	// The real windows are back in their place, still under the stage.
	bool landing = false;
	std::chrono::steady_clock::time_point slideStart;
	QPointF slideFrom;
	QPointF slideTo;
	float slideAlphaFrom = 0.F;
	float slideAlphaTo = 1.F;
	float slideAlpha = 0.F;
	double slideMs = 0;
	HyprBezier slideCurve;
	bool slideIn = true;
	int slideOffset = 0;
	int slideOffsetX = 0;
	int slideSpan = 0;
	HyprWorkspaceMotion outMotion;
	double outMs = 0;
	HyprBezier outCurve;
	[[nodiscard]] bool slideDrivesDim() const;
};

}
