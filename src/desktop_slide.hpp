#pragma once

#include <optional>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

#include <dwmapi.h>
#include <qhash.h>
#include <qlist.h>
#include <qobject.h>
#include <qrect.h>
#include <qset.h>
#include <qt_windows.h>
#include <qtclasshelpermacros.h>
#include <qtimer.h>
#include <qtypes.h>

#include "hypr_animations.hpp"
#include "inactive_dim.hpp"
#include "slide_backdrop.hpp"
#include "slide_shades.hpp"
#include "slide_stage.hpp"

namespace qs::windows {

void waitForCompositorFrame();
double compositorRefreshMs();

enum class SwipeRelease : quint8 {
	Settle,
	Force,
	Cancel,
};

class DesktopSlide: public QObject {
	Q_OBJECT;

public:
	static DesktopSlide* instance();
	Q_DISABLE_COPY_MOVE(DesktopSlide);

	bool begin(qsizetype from, qsizetype to);
	bool beginOverJump(qsizetype from, qsizetype to);
	void goBack(qsizetype to, qsizetype from);

	void swipeUpdate(double offset);
	void swipeEnd(SwipeRelease release);
	[[nodiscard]] bool swipeCanGo(int way) const;
	[[nodiscard]] bool busy() const { return this->swiping || this->overlay != nullptr; }
	[[nodiscard]] qsizetype destination() const { return this->swiping ? -1 : this->target; }
	void refreshFocusPreview() {
		if (this->overlay != nullptr && !this->swiping) this->previewFocus(this->target);
	}

private:
	explicit DesktopSlide(QObject* parent);
	~DesktopSlide() override;

	struct Thumb {
		HTHUMBNAIL thumbnail = nullptr;
		QRect rect;
		qsizetype desktop = -1;
		HWND window = nullptr;
		// The still picture drawn instead of a dialog.
		HWND still = nullptr;
		QRect visible;
		QRect source;
		bool fullscreen = false;
		int offset = 0;
		HWND shaded = nullptr;
		// Of a shade without a thumbnail, drawn in `shades`.
		QRegion region;
		float radius = 0;
		DimLevel dim;
		DimLevel alpha;
		bool fadesAlpha = false;
		int opacity = -1;
		// Asked once, when the copy is made: answering goes through every window rule of the dot.
		bool blurred = false;
	};

	struct Still {
		HWND host = nullptr;
		QRect source;
		QRect frame;
	};

	void captureDialogs(qsizetype desktop);
	void addDialogs(qsizetype desktop, QList<Thumb>& added);
	[[nodiscard]] qsizetype swipeTarget(int way) const;
	void goTo(qsizetype to);
	bool start(qsizetype from, qsizetype to);
	void retarget(qsizetype to);
	bool addLiveDesktop(qsizetype desktop, bool destination = false);
	void refreshDestination();
	void addSpecial();
	void layoutSpecial();
	void releaseSpecial();
	void warmLiveThumbs();
	bool prepareLiveOverlay(const QRect& monitor, const QList<HWND>& windows);
	HTHUMBNAIL liveThumbnail(HWND window);
	void clearLiveOverlay();
	void releaseThumb(const Thumb& thumb);
	bool carryPanels();
	void liftFullscreen(qsizetype desktop = -1);
	void prepareBackdrop();
	// The wallpaper Windows draws, under everything in the cover. Taking it costs two frames: it is kept until it changes.
	void takeWallPicture();
	// Lets the window under the cover through, for the slides the thumbnails draw with blurred windows.
	void clearCover();
	// The stage goes under a clear cover when a special workspace leaves over it.
	[[nodiscard]] bool stageUnderCover() const { return this->specialLeaves && this->slideBackdrop.ready(); }
	void releaseBackdrop();
	struct Motion {
		double from = 0;
		double to = 0;
		std::chrono::steady_clock::time_point start;
		double ms = 0;
		HyprBezier curve;
	};

	void run();
	void loadAnimation();
	[[nodiscard]] Motion motionFor(const QString& leaf, double from, double to, std::chrono::steady_clock::time_point now) const;
	[[nodiscard]] static double motionAt(const Motion& motion, std::chrono::steady_clock::time_point now);
	[[nodiscard]] std::optional<double> leftOf(qsizetype desktop, double camera) const;
	[[nodiscard]] bool motionsDone(std::chrono::steady_clock::time_point now) const;
	[[nodiscard]] double slideSpent(double elapsed) const;
	void layoutThumbs(double camera);
	// Hands the slide to the stage, or brings it up to date there. False: the thumbnails draw it.
	bool syncStage(bool beginNow = false);
	// Back to the thumbnails in the middle of a slide.
	void leaveStage();
	// With the mutex held, as layoutThumbs.
	void layoutShades(double camera);
	void previewFocus(qsizetype to);
	void onSettled();
	void onCommit();
	void setClickThrough(bool through);
	void finish();
	void placeUnderPanels();
	void findPinned();

	HWND overlay = nullptr;
	HWND liveOverlay = nullptr;
	// The wallpaper and the blurs, under the cover. Only there when some window is blurred, and only seen while the
	// cover is clear.
	SlideBackdrop slideBackdrop;
	// Whether some window was blurred when the cover was made.
	bool liveBlurred = false;
	// Whether the cover lets what is under it through. Opaque otherwise: DWM then skips everything behind it, the
	// live blurs of the desktop at rest included.
	bool coverClear = false;
	QList<HTHUMBNAIL> coverWallpaper;
	// The dim of the windows, right over the cover. A special workspace on its way out is drawn in the cover, over the
	// windows: then the dim goes as thumbnails there, under it.
	SlideShades shades;
	// The stage's window: right over the cover, which stays opaque.
	SlideBackdrop stageHost;
	// Shown when the slide began, and drawn leaving in the cover.
	bool specialLeaves = false;
	bool ownShades = false;
	// Draws the windows in the backdrop instead of the cover when it can; after the backdrop, to go first.
	SlideStage stage;
	std::atomic<bool> staged = false;
	QRect liveMonitor;
	QList<HWND> liveBackdropSources;
	QHash<HWND, HTHUMBNAIL> liveThumbnails;
	QList<HWND> liveThumbnailOrder;
	QTimer liveWarmTimer;
	bool liveWarmPending = false;
	bool destinationRefreshPending = false;
	QRect monitor;
	bool panelsCarried = false;
	int travel = 0;

	std::mutex mutex;
	QList<Thumb> thumbs;
	QList<Thumb> specialThumbs;
	std::chrono::steady_clock::time_point specialStart;
	QHash<qsizetype, int> bases;
	qsizetype target = -1;
	double cameraFrom = 0;
	double cameraTo = 0;
	std::chrono::steady_clock::time_point startedAt;
	double slideMs = 700;
	QHash<qsizetype, Motion> motions;
	bool perDesktop = false;
	HyprBezier slideCurve {{0.1, 1.0}, {0.0, 1.0}};
	bool settledSent = false;
	bool commitSent = false;
	bool manual = false;
	double manualCamera = 0;
	bool swiping = false;
	qsizetype swipeFrom = -1;
	double swipeOffset = 0;

	std::thread worker;
	std::atomic<bool> stop = false;
	int settleRetries = 0;
	QList<HWND> raised;
	QSet<HWND> pinned;
	QHash<HWND, Still> stills;
	bool hurried = false;
	HDC wallDc = nullptr;
	HBITMAP wallBitmap = nullptr;
	QRect wallMonitor;
	QString wallKey;
	HWND wallCover = nullptr;
};

}
