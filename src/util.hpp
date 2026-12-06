#pragma once

#include <qt_windows.h>
#include <functional>

#include <qpoint.h>
#include <qrect.h>
#include <qscreen.h>
#include <qtypes.h>
#include <qwindow.h>

namespace qs::windows {

struct MonitorRects {
	QRect monitor;
	QRect work;
	bool valid = false;
};

[[nodiscard]] HMONITOR monitorForScreen(QScreen* screen);
[[nodiscard]] QScreen* screenForMonitor(HMONITOR monitor);
[[nodiscard]] QScreen* focusedScreen();
void setFocusedScreen(QScreen* screen);
void prioritizeInputThread(int priority);
void optOutOfProcessPowerThrottling();
[[nodiscard]] MonitorRects monitorRects(HMONITOR monitor);
void setRiceportWorkArea(bool enabled);
void invalidateExpectedWorkAreas();
bool riceportWorkArea();
QRect panelReservation(HWND hwnd, const QRect& monitor, UINT edge, const QRect& native);
bool setOwnReservation(HWND hwnd, const QRect& monitor, UINT edge, const QRect& reserved);
bool ownReservationMatches(HWND hwnd, UINT edge, const QRect& reserved);
void clearOwnReservation(HWND hwnd);
void expectWorkArea(HMONITOR monitor, const QRect& work, int ms);

class ScreenMapper {
public:
	ScreenMapper(const QRect& logicalScreen, const QRect& physicalMonitor, qreal dpr)
	    : logicalOrigin(logicalScreen.topLeft())
	    , physicalOrigin(physicalMonitor.topLeft())
	    , dpr(dpr) {}

	[[nodiscard]] QPoint toLogical(const QPoint& physical) const;
	[[nodiscard]] QRect toLogical(const QRect& physical) const;
	[[nodiscard]] QPoint toPhysical(const QPoint& logical) const;
	[[nodiscard]] QRect toPhysical(const QRect& logical) const;
	[[nodiscard]] qint32 toPhysical(qint32 logicalLength) const;

private:
	QPoint logicalOrigin;
	QPoint physicalOrigin;
	qreal dpr;
};

[[nodiscard]] HWND hwndOf(const QWindow* window);
[[nodiscard]] QRect toQRect(const RECT& rect);
[[nodiscard]] RECT toRECT(const QRect& rect);

struct ForegroundRequest {
	HWND hwnd = nullptr;
	ULONGLONG at = 0;
};
[[nodiscard]] ForegroundRequest lastForegroundRequest();
bool forceForegroundWindow(HWND hwnd);
void runLauncher(std::function<void()> task);

DWORD windowsBuild();

void addCrashRestorer(void (*restore)());
void runCrashRestorers();
void setShellProcess(DWORD pid);
[[nodiscard]] bool isRiceportProcess(DWORD pid);
[[nodiscard]] bool isOwnProcessWindow(HWND hwnd);
inline constexpr auto NO_TITLE_PROP = L"qs.notitle";
[[nodiscard]] LONG_PTR appStyle(HWND hwnd);
[[nodiscard]] bool captioned(HWND hwnd);
[[nodiscard]] bool isShellAppWindow(HWND hwnd);
[[nodiscard]] bool isMoreElevated(HWND hwnd);
[[nodiscard]] bool isProcessElevated(DWORD pid);

inline constexpr const wchar_t* TRAY_HOOK_PROP = L"QuickshellTrayHook";
[[nodiscard]] bool isTrayHookWindow(HWND hwnd);

[[nodiscard]] HWND explorerTaskbarWindow();

class TrayHookYield {
public:
	TrayHookYield();
	~TrayHookYield();
	TrayHookYield(const TrayHookYield&) = delete;
	TrayHookYield& operator=(const TrayHookYield&) = delete;
	TrayHookYield(TrayHookYield&&) = delete;
	TrayHookYield& operator=(TrayHookYield&&) = delete;
};

[[nodiscard]] bool trayHookYielding();

void markNonRude(HWND hwnd);

void applyPanelDwmAttributes(HWND hwnd);

void setExStyleBits(HWND hwnd, LONG_PTR bits, bool enabled);

} // namespace qs::windows
