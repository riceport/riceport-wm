#pragma once

#include <functional>
#include <memory>
#include <optional>

#include <qt_windows.h>

#include <qlist.h>
#include <qrect.h>

class LiveCapture;
struct ID3D11DeviceContext;

namespace qs::windows {

enum class DwindleFullscreen : quint8 { None, Active, Leaving };

struct DwindleTile {
	HWND window;
	QRect previous;
	QRect target;
	bool settled = false;
	QRect openingFrame;
	DwindleFullscreen fullscreen = DwindleFullscreen::None;
	std::optional<float> cornerRadius;
	bool floating = false;
};

class HyprAnimationTree;

class DwindleScene {
public:
	static bool enabled();
	static bool stretchesContent();
	// The corner radius a window is drawn with, as the scene clips its copies.
	static float cornerRadiusOf(HWND hwnd);
	static float cornerRadius(HWND window);
	static void warmUp();
	static void followAnimations(const HyprAnimationTree& tree);
	static void snapshotClose(HMONITOR monitor, const QRect& work, HWND window);
	static bool cacheCloseFrame(HWND window, const QRect& bounds);
	static void prepareClose(HMONITOR monitor, const QRect& work, HWND window, quint32 pid,
	                         const QRect& bounds, bool removed);
	// Keeps the last picture of a window, with its transparency, for when it closes without notice.
	// The active window is followed all the time; the others are only read again when their size changes.
	// While the scene moves them (`resting` false) their picture is only held.
	static void keepPicture(HWND window, const QRect& bounds, bool active, bool resting);
	static void dropOldPictures();
	// The window is about to close and the scene still has no picture of it.
	static bool lacksPicture(HWND window);
	// The scene is up and draws the window from a picture: the real one can go.
	static bool showsPicture(HWND window);
	static bool hasCloseFrame(HWND window);
	static void holdCloseSource(HMONITOR monitor, HWND window);
	static void clearCloseCache();
	static bool hasClosingTile(HMONITOR monitor, const QRect& work);
	static void present(HMONITOR monitor, const QRect& work, const QList<DwindleTile>& tiles, bool changed,
	                    HWND focused = nullptr);
	static void cover(HMONITOR monitor, const QRect& work, const QList<DwindleTile>& tiles);
	static void dismiss(HMONITOR monitor);
	static bool presenting(HMONITOR monitor);
	static bool active(HMONITOR monitor);
	static std::optional<HWND> windowAt(POINT point, HWND nativeHit);
	static QRect frameForDrag(HWND window);
	static void onOcclusion(std::function<bool(HWND)> stage);
	static void onRelease(std::function<void(const QList<HWND>&)> release);
	static void onHidden(std::function<void(HMONITOR)> hidden);
	// A window that joins a stretching scene keeps its old frame until its capture has a first picture.
	static bool waitsForPicture(HMONITOR monitor, HWND window);
	// Watches what a window draws before it joins the desktop. Null when its picture cannot be read.
	// `arrived` runs on a capture thread with each picture.
	static std::shared_ptr<LiveCapture> watchPicture(HWND window, std::function<void()> arrived = {});
	// A reader of the window's capture shared by everyone who draws it, set up now unless there is one already.
	// Null when it cannot be read. Its pictures live on the device of captureContext().
	static std::shared_ptr<LiveCapture> sharedCapture(HWND window);
	static ID3D11DeviceContext* captureContext();
	// The window joins now: the scene goes on with this capture and the picture it already has.
	static void handPicture(HWND window, std::shared_ptr<LiveCapture> picture);
	// True once the watched window has drawn something; `blankSince` keeps when it painted one flat colour.
	static bool hasPicture(LiveCapture& capture, qint64& blankSince);
	static void onPlacementOpen(std::function<void(HMONITOR)> open);
	// A new window the scene keeps out of sight until it has a picture of it: it goes to its place under the scene.
	static bool picturesOpening(HMONITOR monitor, HWND window);
	// New windows of this scene that have not started their opening animation yet.
	static bool hasOpenings(HMONITOR monitor);
	static bool hasOpenings();
	// The host of the visible scene that draws this window, which must stay above it.
	static HWND hostOver(HWND window);
	// The scene's own window on a monitor while it shows.
	static HWND hostOn(HMONITOR monitor);
	// Stops drawing a window, taken by a drag, and goes on with the others.
	static void letGo(HWND window);
	static void setDuringDrag(bool during);
	static void dismissAll();
	static void dismissFor(HWND window);
	static void drop(HMONITOR monitor);
	static HWND coverUnder(HWND window);
	static HWND specialHost();
	static bool holdsSpecial();
	static bool animating();
};

}
