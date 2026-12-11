#include "window_tracker.hpp"
#include "dwindle_scene.hpp"
#include "elevated_helper/client.hpp"
#include "park_hook/park_rules.hpp"
#include "park_hook_host.hpp"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <qfileinfo.h>
#include <qguiapplication.h>
#include <qhash.h>
#include <qlist.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qobject.h>
#include <qpoint.h>
#include <qproperty.h>
#include <qrect.h>
#include <qscreen.h>
#include <qset.h>
#include <qstring.h>
#include <qtimer.h>
#include <unordered_map>
#include <utility>
#include <qtypes.h>

#include "linux_class.hpp"
#include "shell_bridge.hpp"
#include "startup.hpp"
#include "tiling.hpp"
#include "key_input.hpp"
#include "util.hpp"
#include "virtual_desktops.hpp"

#include <initguid.h>

#include <appmodel.h>
#include <dwmapi.h>
#include <propkey.h>
#include <propsys.h>
#include <shellapi.h>

#ifndef EVENT_OBJECT_CLOAKED
#define EVENT_OBJECT_CLOAKED 0x8017
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif

namespace qs::windows {

namespace {
Q_LOGGING_CATEGORY(logTracker, "quickshell.windows.tracker", QtWarningMsg);

std::wstring ownDirectory() {
	std::wstring path(MAX_PATH, L'\0');
	for (;;) {
		const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
		if (length == 0) return {};
		if (length < path.size()) {
			path.resize(length);
			break;
		}
		path.resize(path.size() * 2);
	}
	return path.substr(0, path.find_last_of(L"\\/") + 1);
}

bool isRiceportToolWindow(HWND hwnd) {
	static const auto directory = ownDirectory();
	static std::unordered_map<DWORD, bool> known;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid == 0 || directory.empty()) return false;
	if (auto found = known.find(pid); found != known.end()) return found->second;
	if (known.size() >= 256) known.clear();
	auto* process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (process == nullptr) return known[pid] = false;
	std::wstring path(MAX_PATH, L'\0');
	auto length = static_cast<DWORD>(path.size());
	const auto ok = QueryFullProcessImageNameW(process, 0, path.data(), &length);
	CloseHandle(process);
	if (!ok) return known[pid] = false;
	path.resize(length);
	return known[pid] = path.size() > directory.size()
	                 && _wcsnicmp(path.c_str(), directory.c_str(), directory.size()) == 0
	                 && path.find_first_of(L"\\/", directory.size()) == std::wstring::npos;
}

constexpr auto EVENT_WINDOW_CLASS = L"QuickshellWindowTrackerEvents";
constexpr UINT WM_QS_WINEVENTS = WM_APP + 1;
constexpr int MOVING_FLUSH_MS = 50;
constexpr int SWEEP_INTERVAL_MS = 10000;
constexpr int CLOAK_SETTLE_MS = 250;
constexpr int FOREGROUND_RETRY_MS = 100;
constexpr int ACTIVATION_LIMIT_MS = 2000;
constexpr ULONGLONG PROMISE_LIMIT_MS = 1500;
constexpr int FOREGROUND_RETRIES = 20;

std::mutex gEventMutex;                       // NOLINT
std::vector<WindowEvent> gEvents;             // NOLINT
std::unordered_set<HWND> gTracked;            // NOLINT
std::atomic<bool> gEventWakePending = false;  // NOLINT

std::atomic<bool> gParkNew = false;                             // NOLINT
std::mutex gParkMutex;                                          // NOLINT
std::unordered_map<HWND, std::pair<RECT, qint64>> gEarlyParked; // NOLINT
std::atomic<int> gEarlyParkCount = 0;                           // NOLINT
std::unordered_set<HWND> gPeeking;                              // NOLINT
std::atomic<int> gPeekCount = 0;                                // NOLINT
std::unordered_map<HWND, RECT> gHiddenParked; // NOLINT
std::unordered_set<HWND> gReshown;              // NOLINT
// Windows that took the foreground before being shown, out of the screen until they are, with the place they asked for.
std::unordered_map<HWND, RECT> gUnbornParked; // NOLINT
std::atomic<int> gUnbornCount = 0;            // NOLINT
std::unordered_set<HWND> gParkedAtOpen;         // NOLINT
constexpr int HIDDEN_PARK_DELAY_MS = 500;
constexpr qint64 EARLY_PARK_MS = 1000;
constexpr qint64 EARLY_PARK_SAFETY_MS = 5000;

bool coversEarly(HWND hwnd) {
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (isRiceportProcess(pid)) return false;
	return parking::parkable(hwnd);
}

bool parksEarly(HWND hwnd) { return gParkNew.load() && coversEarly(hwnd); }

int parkedTop() { return GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN) + 100; }

void parkEarly(HWND hwnd, bool again = false) {
	const auto byHook = parkedByHook(hwnd);
	if (byHook && again) return;
	RECT rect {};
	if (!GetWindowRect(hwnd, &rect)) return;
	if (byHook) rect = hookWanted(hwnd);
	{
		auto lock = std::lock_guard(gParkMutex);
		auto found = gEarlyParked.find(hwnd);
		if (again) {
			if (gPeeking.contains(hwnd)) return;
			if (found == gEarlyParked.end() || rect.top >= parkedTop() - 50) return;
			found->second.first = rect;
		} else {
			if (found != gEarlyParked.end()) return;
			gParkedAtOpen.insert(hwnd);
			gEarlyParked[hwnd] = {rect, static_cast<qint64>(GetTickCount64())};
			gEarlyParkCount.store(static_cast<int>(gEarlyParked.size()));
		}
	}
	if (byHook) return;
	auto y = parkedTop();
	elevated::setWindowPos(
	    hwnd,
	    nullptr,
	    rect.left,
	    y,
	    0,
	    0,
	    SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
	);
}

void moveOut(HWND hwnd, int x) {
	elevated::setWindowPos(hwnd, nullptr, x, parkedTop(), 0, 0,
	                       SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
}

// With a game running the hook is out of every app, and a new window is only taken away once it shows: an app with
// many to open answers some frames later. Windows Terminal takes the foreground well before showing its window, so
// that one can be out of the way by then.
void parkUnborn(HWND hwnd) {
	if (parkHookActive() || !parksEarly(hwnd) || IsWindowVisible(hwnd)) return;
	RECT rect {};
	if (!GetWindowRect(hwnd, &rect) || rect.top >= parkedTop() - 50) return;
	{
		auto lock = std::lock_guard(gParkMutex);
		gUnbornParked[hwnd] = rect;
		gUnbornCount.store(static_cast<int>(gUnbornParked.size()));
	}
	moveOut(hwnd, rect.left);
}

// It shows now: from here on it is parked as any new window, with the place it wanted.
void bearUnborn(HWND hwnd, bool shown) {
	RECT now {};
	const auto placed = GetWindowRect(hwnd, &now) != FALSE;
	{
		auto lock = std::lock_guard(gParkMutex);
		const auto found = gUnbornParked.find(hwnd);
		if (found == gUnbornParked.end()) return;
		auto wanted = found->second;
		gUnbornParked.erase(found);
		gUnbornCount.store(static_cast<int>(gUnbornParked.size()));
		// One that went back by itself goes the usual way.
		if (!shown || !placed || now.top < parkedTop() - 50 || gEarlyParked.contains(hwnd)) return;
		wanted.right = wanted.left + now.right - now.left;
		wanted.bottom = wanted.top + now.bottom - now.top;
		gParkedAtOpen.insert(hwnd);
		gEarlyParked[hwnd] = {wanted, static_cast<qint64>(GetTickCount64())};
		gEarlyParkCount.store(static_cast<int>(gEarlyParked.size()));
	}
}

void putBack(HWND hwnd, const RECT& rect) {
	if (!IsWindow(hwnd)) return;
	unmarkHook(hwnd);
	elevated::setWindowPos(
	    hwnd,
	    nullptr,
	    rect.left,
	    rect.top,
	    0,
	    0,
	    SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
	);
}

void releaseStaleEarlyParks() {
	std::vector<std::pair<HWND, RECT>> stale;
	{
		auto eventLock = std::lock_guard(gEventMutex);
		auto lock = std::lock_guard(gParkMutex);
		auto now = static_cast<qint64>(GetTickCount64());
		for (auto iter = gEarlyParked.begin(); iter != gEarlyParked.end();) {
			if (gPeeking.contains(iter->first) && IsWindow(iter->first)) {
				++iter;
				continue;
			}
			auto limit = gTracked.contains(iter->first) ? EARLY_PARK_SAFETY_MS : EARLY_PARK_MS;
			if (now - iter->second.second >= limit) {
				stale.emplace_back(iter->first, iter->second.first);
				iter = gEarlyParked.erase(iter);
			} else {
				++iter;
			}
		}
		gEarlyParkCount.store(static_cast<int>(gEarlyParked.size()));
	}
	for (const auto& [hwnd, rect]: stale) putBack(hwnd, rect);
}
std::atomic<HWND> gEventTarget = nullptr;     // NOLINT
std::unordered_map<HWND, bool> gOnScreen; // NOLINT

bool onScreen(HWND hwnd) {
	RECT rect {};
	if (GetWindowRect(hwnd, &rect) == FALSE) return false;
	const auto left = GetSystemMetrics(SM_XVIRTUALSCREEN);
	const auto top = GetSystemMetrics(SM_YVIRTUALSCREEN);
	const RECT screen {
	    left,
	    top,
	    left + GetSystemMetrics(SM_CXVIRTUALSCREEN),
	    top + GetSystemMetrics(SM_CYVIRTUALSCREEN)
	};
	RECT overlap {};
	return IntersectRect(&overlap, &rect, &screen) != FALSE;
}

void announceWhenOnScreen(HWND hwnd) {
	const auto now = onScreen(hwnd);
	auto [entry, inserted] = gOnScreen.try_emplace(hwnd, false);
	if (now && !entry->second) NotifyWinEvent(EVENT_OBJECT_STATECHANGE, hwnd, OBJID_WINDOW, CHILDID_SELF);
	entry->second = now;
}

bool onlyForTracked(DWORD event) {
	switch (event) {
	case EVENT_OBJECT_LOCATIONCHANGE:
	case EVENT_OBJECT_DESTROY:
	case EVENT_OBJECT_HIDE:
	case EVENT_SYSTEM_MOVESIZESTART:
	case EVENT_SYSTEM_MOVESIZEEND: return true;
	default: return false;
	}
}

bool mayBecomeTracked(HWND hwnd) {
	if (!IsWindowVisible(hwnd)) return false;
	auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	return (exStyle & WS_EX_TOOLWINDOW) == 0 || (exStyle & WS_EX_APPWINDOW) != 0;
}

void CALLBACK queueEvent(
    HWINEVENTHOOK /*hook*/,
    DWORD event,
    HWND hwnd,
    LONG idObject,
    LONG idChild,
    DWORD /*eventThread*/,
    DWORD eventTime
) {
	if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || hwnd == nullptr) return;

	if (event == EVENT_OBJECT_LOCATIONCHANGE && gEarlyParkCount.load() > 0) parkEarly(hwnd, true);
	if (gUnbornCount.load() > 0) {
		if (event == EVENT_OBJECT_SHOW) bearUnborn(hwnd, gParkNew.load());
		else if (event == EVENT_OBJECT_DESTROY) bearUnborn(hwnd, false);
	}
	if (event == EVENT_SYSTEM_FOREGROUND && IsWindowVisible(hwnd) == FALSE) parkUnborn(hwnd);
	if (event == EVENT_OBJECT_DESTROY || event == EVENT_OBJECT_SHOW) {
		std::optional<RECT> putBackRect;
		auto repark = false;
		{
			auto lock = std::lock_guard(gParkMutex);
			if (event == EVENT_OBJECT_DESTROY) gParkedAtOpen.erase(hwnd);
			auto found = gHiddenParked.find(hwnd);
			if (found != gHiddenParked.end()) {
				if (event == EVENT_OBJECT_SHOW) {
					if (gParkNew.load()) {
						gEarlyParked[hwnd] = {found->second, static_cast<qint64>(GetTickCount64())};
						gEarlyParkCount.store(static_cast<int>(gEarlyParked.size()));
						gReshown.insert(hwnd);
						repark = true;
					} else {
						putBackRect = found->second;
					}
				}
				gHiddenParked.erase(found);
			}
		}
		if (putBackRect) putBack(hwnd, *putBackRect);
		RECT now {};
		if (repark && GetWindowRect(hwnd, &now) && now.top < parkedTop() - 50) {
			elevated::setWindowPos(
			    hwnd,
			    nullptr,
			    now.left,
			    parkedTop(),
			    0,
			    0,
			    SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
			);
		}
	}
	if (event == EVENT_OBJECT_CREATE) {
		if (!parkHookActive() && GetAncestor(hwnd, GA_ROOT) == hwnd && IsWindowVisible(hwnd) && parksEarly(hwnd))
			parkEarly(hwnd);
		if (GetAncestor(hwnd, GA_ROOT) != hwnd || !coversEarly(hwnd)) return;
	}

	if (event == EVENT_OBJECT_SHOW && GetAncestor(hwnd, GA_ROOT) == hwnd
	    && (parkedByHook(hwnd) || (mayBecomeTracked(hwnd) && parksEarly(hwnd))))
	{
		parkEarly(hwnd);
	}

	auto trackedOnly = onlyForTracked(event);
	if (!trackedOnly && event != EVENT_SYSTEM_FOREGROUND && GetAncestor(hwnd, GA_ROOT) != hwnd) {
		return;
	}

	{
		auto lock = std::lock_guard(gEventMutex);

		if (!gTracked.contains(hwnd)) {
			if (trackedOnly) return;

			auto announces = event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_NAMECHANGE;
			if (announces && !mayBecomeTracked(hwnd)) return;
		}

		if (!gEvents.empty() && gEvents.back().event == event && gEvents.back().hwnd == hwnd) return;
		gEvents.push_back({.event = event, .hwnd = hwnd, .time = eventTime});
	}

	if (!gEventWakePending.exchange(true)) {
		auto* target = gEventTarget.load();
		if (target != nullptr) PostMessageW(target, WM_QS_WINEVENTS, 0, 0);
	}
}

void eventThreadMain() {
	MSG msg {};
	PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

	std::vector<HWINEVENTHOOK> hooks;
	auto hook = [&hooks](DWORD min, DWORD max, bool ownProcess) {
		auto* handle = SetWinEventHook(
		    min,
		    max,
		    nullptr,
		    &queueEvent,
		    0,
		    0,
		    WINEVENT_OUTOFCONTEXT | (ownProcess ? 0 : WINEVENT_SKIPOWNPROCESS)
		);

		if (handle != nullptr) hooks.push_back(handle);
	};

	hook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, true);
	hook(EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND, true);
	hook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, true);
	hook(EVENT_OBJECT_CREATE, EVENT_OBJECT_HIDE, true);
	hook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_NAMECHANGE, false);
	hook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, true);

	if (hooks.size() < 6) {
		qCWarning(logTracker) << "Only" << hooks.size() << "of 6 window event hooks installed.";
	}

	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}

	for (auto* handle: hooks) UnhookWinEvent(handle);
}

LRESULT CALLBACK eventWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	if (msg == WM_QS_WINEVENTS) {
		WindowTracker::instance()->drainEvents();
		return 0;
	}

	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

constexpr const wchar_t* UWP_FRAME_CLASS = L"ApplicationFrameWindow";
constexpr const wchar_t* UWP_CORE_CLASS = L"Windows.UI.Core.CoreWindow";

QString windowClass(HWND hwnd) {
	wchar_t buffer[128] {};
	auto length = GetClassNameW(hwnd, buffer, 128);
	return QString::fromWCharArray(buffer, length);
}

bool isShellClass(const QString& cls) {
	static const auto classes = QSet<QString> {
	    QStringLiteral("Windows.UI.Core.CoreWindow"),
	    QStringLiteral("Progman"),
	    QStringLiteral("WorkerW"),
	    QStringLiteral("Shell_TrayWnd"),
	    QStringLiteral("Shell_SecondaryTrayWnd"),
	    QStringLiteral("Windows.Internal.Shell.TabProxyWindow"),
	    QStringLiteral("XamlExplorerHostIslandWindow"),
	    QStringLiteral("TopLevelWindowForOverflowXamlIsland"),
	};

	return classes.contains(cls);
}

QString appUserModelIdOf(HWND hwnd) {
	IPropertyStore* store = nullptr;
	if (FAILED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&store))) || store == nullptr) {
		return {};
	}

	QString id;
	PROPVARIANT value;
	PropVariantInit(&value);

	if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &value)) && value.vt == VT_LPWSTR) {
		id = QString::fromWCharArray(value.pwszVal);
	}

	PropVariantClear(&value);
	store->Release();
	return id;
}

QString appUserModelIdOf(HANDLE process) {
	UINT32 length = 0;
	if (GetApplicationUserModelId(process, &length, nullptr) != ERROR_INSUFFICIENT_BUFFER) return {};
	if (length == 0) return {};

	auto buffer = std::wstring(length, L'\0');
	if (GetApplicationUserModelId(process, &length, buffer.data()) != ERROR_SUCCESS) return {};
	return QString::fromWCharArray(buffer.data());
}

QString processImagePath(HANDLE process) {
	wchar_t buffer[1024] {};
	DWORD length = 1024;
	if (!QueryFullProcessImageNameW(process, 0, buffer, &length)) return {};
	return QString::fromWCharArray(buffer, length);
}

bool covers(const RECT& rect, const QRect& area) {
	return rect.left <= area.left() && rect.top <= area.top()
	    && rect.right >= area.left() + area.width() && rect.bottom >= area.top() + area.height();
}

bool isShown(HWND hwnd) {
	DWORD cloaked = 0;
	return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))
	    && cloaked == 0;
}

} // namespace

TrackedWindow::TrackedWindow(WindowTracker* tracker, HWND hwnd)
    : QObject(tracker)
    , tracker(tracker)
    , mHwnd(hwnd) {}

quint64 TrackedWindow::address() const {
	return static_cast<quint64>(reinterpret_cast<quintptr>(this->mHwnd));
}

QString TrackedWindow::addressHex() const { return QString::number(this->address(), 16); }

TrackedWindow* TrackedWindow::owner() const {
	auto* owner = GetWindow(this->mHwnd, GW_OWNER);
	return owner == nullptr ? nullptr : this->tracker->windowFor(owner);
}

void TrackedWindow::refreshIdentity() {
	DWORD pid = 0;
	GetWindowThreadProcessId(this->mHwnd, &pid);

	this->uwpFrame = windowClass(this->mHwnd) == QString::fromWCharArray(UWP_FRAME_CLASS);

	if (this->uwpFrame) {
		auto* core = FindWindowExW(this->mHwnd, nullptr, UWP_CORE_CLASS, nullptr);
		if (core != nullptr) GetWindowThreadProcessId(core, &pid);
	}

	auto* process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);

	QString exe;
	auto appId = appUserModelIdOf(this->mHwnd);

	if (process != nullptr) {
		exe = processImagePath(process);
		if (appId.isEmpty()) appId = appUserModelIdOf(process);
		CloseHandle(process);
	}

	if (appId.isEmpty() && !exe.isEmpty()) {
		appId = QFileInfo(exe).fileName().toLower();
		if (appId.endsWith(".exe")) appId.chop(4);
	}

	ShellBridge::instance()->noteWindowExe(appId, exe);
	this->mLinuxClass = linuxClassFor(exe, appId);
	if (this->mInitialClass.isEmpty()) this->mInitialClass = this->mLinuxClass;
	if (this->mLinuxClass != appId) ShellBridge::instance()->noteWindowClass(this->mLinuxClass, appId, exe);

	Qt::beginPropertyUpdateGroup();
	this->bPid = pid;
	this->bExePath = exe;
	this->bAppId = appId;
	Qt::endPropertyUpdateGroup();
}

void TrackedWindow::refreshTitle() {
	auto length = GetWindowTextLengthW(this->mHwnd);
	QString title;

	if (length > 0) {
		auto buffer = std::wstring(static_cast<size_t>(length) + 1, L'\0');
		auto copied = GetWindowTextW(this->mHwnd, buffer.data(), length + 1);
		title = QString::fromWCharArray(buffer.data(), copied);
	}

	if (this->mInitialTitle.isEmpty()) this->mInitialTitle = title;
	this->bTitle = title;
}

void TrackedWindow::refreshState() {
	auto minimized = IsIconic(this->mHwnd) != FALSE;
	auto maximized = IsZoomed(this->mHwnd) != FALSE;

	auto* monitor = MonitorFromWindow(this->mHwnd, MONITOR_DEFAULTTONEAREST);
	auto* screen = this->tracker->screenFor(monitor);
	auto rects = monitorRects(monitor);

	RECT raw {};
	GetWindowRect(this->mHwnd, &raw);

	RECT frame {};
	if (FAILED(DwmGetWindowAttribute(this->mHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)))) {
		frame = raw;
	}

	auto fullscreen = !minimized && !maximized && rects.valid && covers(raw, rects.monitor);

	Qt::beginPropertyUpdateGroup();
	this->bMinimized = minimized;
	this->bMaximized = maximized;
	this->bFullscreen = fullscreen;
	this->bScreen = screen;

	if (screen != nullptr && rects.valid) {
		auto mapper = ScreenMapper(screen->geometry(), rects.monitor, screen->devicePixelRatio());

		if (!minimized) {
			this->bRect = mapper.toLogical(toQRect(frame));
		} else if (this->bRect.value().isNull()) {
			WINDOWPLACEMENT placement {};
			placement.length = sizeof(placement);
			if (GetWindowPlacement(this->mHwnd, &placement)) {
				this->bRect = mapper.toLogical(toQRect(placement.rcNormalPosition));
			}
		}
	}

	Qt::endPropertyUpdateGroup();
}

void TrackedWindow::refreshDesktop(bool askShell) {
	auto* desktops = this->tracker->desktops();
	auto shown = isShown(this->mHwnd);

	if (shown && !askShell && desktops->currentIndex() >= 0) {
		this->bDesktop = static_cast<qint32>(desktops->currentIndex());
		return;
	}

	auto index = desktops->windowDesktopIndex(this->mHwnd);
	if (index == -1 && GetWindow(this->mHwnd, GW_OWNER) != nullptr)
		index = desktops->windowDesktopIndex(GetAncestor(this->mHwnd, GA_ROOTOWNER));
	this->bDesktop = static_cast<qint32>(index);
}

void TrackedWindow::activate(bool followDesktop) {
	auto* desktops = this->tracker->desktops();
	if (!followDesktop) {
		if (desktops->isWindowOnCurrent(this->mHwnd)) this->raise();
		return;
	}

	auto desktop = desktops->windowDesktopIndex(this->mHwnd);
	if (desktop == -1 || desktop == desktops->currentIndex()) {
		this->raise();
	} else if (desktops->accessorLoaded()) {
		this->tracker->activateAfterSwitch(this, desktop);
	} else if (desktops->switchTo(desktop)) {
		QTimer::singleShot(400, this, &TrackedWindow::raise);
	} else {
		this->raise();
	}
}

void TrackedWindow::raise() {
	if (IsIconic(this->mHwnd) && !elevated::showWindowAsync(this->mHwnd, SW_RESTORE)) {
		SwitchToThisWindow(this->mHwnd, TRUE);
		return;
	}
	auto* target = GetLastActivePopup(this->mHwnd);
	if (target == nullptr || !IsWindowVisible(target)) target = this->mHwnd;
	forceForegroundWindow(target);
}

TrackedWindow* WindowTracker::workspaceMoveTarget() {
	if (this->activationDesktop >= 0 && this->activation != nullptr) return this->activation.data();
	this->syncActive();
	return this->activeWindow();
}

void WindowTracker::activateAfterSwitch(TrackedWindow* window, qsizetype desktop, bool commitImmediately) {
	this->activation = window;
	this->activationDesktop = desktop;
	this->activationTimer.start();
	this->mDesktops->switchToAsync(desktop, commitImmediately);
}

void WindowTracker::finishActivation() {
	this->activationTimer.stop();
	auto desktop = std::exchange(this->activationDesktop, -1);
	auto* window = this->activation.data();
	this->activation = nullptr;
	if (window != nullptr && desktop == this->mDesktops->currentIndex()) window->raise();
}

namespace {

constexpr int CLOSE_PICTURE_STEP_MS = 8;
constexpr int CLOSE_PICTURE_WAIT_MS = 80;

// Once the window is told to close it may be gone before the scene has the picture it closes with.
void closeWhenPictured(HWND hwnd, int waited) {
	if (waited < CLOSE_PICTURE_WAIT_MS && DwindleScene::lacksPicture(hwnd)) {
		QTimer::singleShot(CLOSE_PICTURE_STEP_MS, Qt::PreciseTimer, QCoreApplication::instance(), [hwnd, waited] {
			closeWhenPictured(hwnd, waited + CLOSE_PICTURE_STEP_MS);
		});
		return;
	}
	if (!IsWindow(hwnd) || PostMessageW(hwnd, WM_CLOSE, 0, 0)) return;
	if (GetLastError() != ERROR_ACCESS_DENIED) return;
	PostMessageW(hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
}

} // namespace

void TrackedWindow::close() {
	if (auto* tiling = TilingManager::active()) tiling->prepareClose(this);
	closeWhenPictured(this->mHwnd, 0);
}

void TrackedWindow::setMinimized(bool minimized) {
	PostMessageW(this->mHwnd, WM_SYSCOMMAND, minimized ? SC_MINIMIZE : SC_RESTORE, 0);
}

void TrackedWindow::setMaximized(bool maximized) {
	PostMessageW(this->mHwnd, WM_SYSCOMMAND, maximized ? SC_MAXIMIZE : SC_RESTORE, 0);
}

bool TrackedWindow::borderlessFullscreen() const {
	return this->fullscreen() && !captioned(this->mHwnd);
}

void TrackedWindow::setFullscreen(bool fullscreen) {
	this->fullscreenOn(fullscreen ? this->bScreen.value() : nullptr);
}

void TrackedWindow::fullscreenOn(QScreen* screen) {
	auto& backup = this->fullscreenBackup;
	if (IsHungAppWindow(this->mHwnd)) return;

	if (screen == nullptr) {
		if (!backup.active) {
			if (this->bFullscreen.value()) {
				qCInfo(logTracker) << "Window" << this->addressHex()
				                   << "made itself fullscreen; cannot undo that for it.";
			}
			return;
		}

		SetWindowLongPtrW(this->mHwnd, GWL_STYLE, backup.style);
		elevated::setWindowPos(
		    this->mHwnd,
		    nullptr,
		    backup.rect.left,
		    backup.rect.top,
		    backup.rect.right - backup.rect.left,
		    backup.rect.bottom - backup.rect.top,
		    SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS
		);

		backup.active = false;
		return;
	}

	auto rects = monitorRects(monitorForScreen(screen));
	if (!rects.valid) return;

	if (!backup.active) {
		backup.style = GetWindowLongPtrW(this->mHwnd, GWL_STYLE);
		GetWindowRect(this->mHwnd, &backup.rect);
		backup.active = true;
	}

	if (IsZoomed(this->mHwnd)) elevated::showWindowAsync(this->mHwnd, SW_RESTORE);

	SetWindowLongPtrW(this->mHwnd, GWL_STYLE, backup.style & ~(WS_CAPTION | WS_THICKFRAME));
	elevated::setWindowPos(
	    this->mHwnd,
	    HWND_TOP,
	    rects.monitor.left(),
	    rects.monitor.top(),
	    rects.monitor.width(),
	    rects.monitor.height(),
	    SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
	);
}

bool TrackedWindow::moveToDesktop(qsizetype index) {
	if (!this->tracker->desktops()->moveWindow(this->mHwnd, index)) return false;
	this->refreshDesktop(true);
	return true;
}

void TrackedWindow::moveTo(const QPoint& logical) {
	auto* screen = QGuiApplication::screenAt(logical);
	if (screen == nullptr) screen = this->bScreen.value();
	if (screen == nullptr) return;

	auto rects = monitorRects(monitorForScreen(screen));
	if (!rects.valid) return;

	auto mapper = ScreenMapper(screen->geometry(), rects.monitor, screen->devicePixelRatio());
	auto physical = mapper.toPhysical(logical);

	RECT raw {};
	RECT frame {};
	GetWindowRect(this->mHwnd, &raw);
	if (FAILED(DwmGetWindowAttribute(this->mHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)))) {
		frame = raw;
	}

	elevated::setWindowPos(
	    this->mHwnd,
	    nullptr,
	    physical.x() - (frame.left - raw.left),
	    physical.y() - (frame.top - raw.top),
	    0,
	    0,
	    SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS
	);
}

WindowTracker* WindowTracker::instance() {
	static auto* instance = new WindowTracker(); // NOLINT
	return instance;
}

WindowTracker::WindowTracker() {
	this->mDesktops = VirtualDesktops::instance();

	this->flushTimer.setSingleShot(true);
	QObject::connect(&this->flushTimer, &QTimer::timeout, this, &WindowTracker::flush);

	this->cloakSettleTimer.setSingleShot(true);
	this->cloakSettleTimer.setInterval(CLOAK_SETTLE_MS);
	QObject::connect(
	    &this->cloakSettleTimer,
	    &QTimer::timeout,
	    this,
	    &WindowTracker::settleCloakChanges
	);

	this->foregroundRetryTimer.setSingleShot(true);
	this->foregroundRetryTimer.setInterval(FOREGROUND_RETRY_MS);
	QObject::connect(&this->foregroundRetryTimer, &QTimer::timeout, this, &WindowTracker::updateActive);

	this->sweepTimer.setInterval(SWEEP_INTERVAL_MS);
	QObject::connect(&this->sweepTimer, &QTimer::timeout, this, [this]() {
		if (this->sweepDestroyed()) {
			this->updateActive();
			emit this->flushed();
		}
	});
	this->sweepTimer.start();

	this->updateScreens();

	if (auto* app = qobject_cast<QGuiApplication*>(QGuiApplication::instance())) {
		QObject::connect(app, &QGuiApplication::screenAdded, this, &WindowTracker::onScreensChanged);
		QObject::connect(app, &QGuiApplication::screenRemoved, this, [this](QScreen* screen) {
			for (auto* window: this->mWindows) window->forgetScreen(screen);
			this->onScreensChanged();
		});
	}

	QObject::connect(
	    this->mDesktops,
	    &VirtualDesktops::desktopsChanged,
	    this,
	    &WindowTracker::onDesktopsChanged
	);

	this->promiseTimer.setSingleShot(true);
	this->promiseTimer.setInterval(static_cast<int>(PROMISE_LIMIT_MS));
	QObject::connect(&this->promiseTimer, &QTimer::timeout, this, [this]() {
		if (!this->mPromising) return;
		this->mPromising = false;
		qCDebug(logTracker) << "Promised focus" << this->mPromised << "not reached in time; following Windows again";
		this->updateActive();
	});

	this->activationTimer.setSingleShot(true);
	this->activationTimer.setInterval(ACTIVATION_LIMIT_MS);
	QObject::connect(&this->activationTimer, &QTimer::timeout, this, &WindowTracker::finishActivation);
	QObject::connect(this->mDesktops, &VirtualDesktops::currentChanged, this, [this]() {
		if (this->activationDesktop == this->mDesktops->currentIndex()) this->finishActivation();
	});
	QObject::connect(this->mDesktops, &VirtualDesktops::currentChanged, this, [this]() {
		for (auto* window: this->mWindows) {
			auto* hwnd = window->hwnd();
			if (isShown(hwnd) && !this->cloakSettling.contains(hwnd)) this->cloakSettling.insert(hwnd, false);
		}
		this->cloakSettleTimer.start();

		this->foregroundDirty = true;
		this->schedule();
	});

	this->startEventThread();

	startup::afterFirstFrame(this, [this]() { this->rescan(); });
}

WindowTracker::~WindowTracker() = default;

static void recoverParkedWindows() {
	EnumWindows(
	    [](HWND hwnd, LPARAM) -> BOOL {
		    RECT rect {};
		    if (IsWindowVisible(hwnd) || !coversEarly(hwnd) || !GetWindowRect(hwnd, &rect)
		        || rect.top != parkedTop())
			    return TRUE;
		    MONITORINFO info {.cbSize = sizeof(MONITORINFO)};
		    if (!GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &info)) return TRUE;
		    const auto& work = info.rcWork;
		    const auto width = std::min(rect.right - rect.left, work.right - work.left);
		    const auto height = std::min(rect.bottom - rect.top, work.bottom - work.top);
		    qCDebug(logTracker) << "Bringing back hidden window" << hwnd << "left parked by a previous run";
		    elevated::setWindowPos(
		        hwnd,
		        nullptr,
		        work.left + (work.right - work.left - width) / 2,
		        work.top + (work.bottom - work.top - height) / 2,
		        0,
		        0,
		        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
		    );
		    return TRUE;
	    },
	    0
	);
}

void WindowTracker::startEventThread() {
	recoverParkedWindows();
	WNDCLASSW wndClass {};
	wndClass.lpfnWndProc = &eventWindowProc;
	wndClass.hInstance = GetModuleHandleW(nullptr);
	wndClass.lpszClassName = EVENT_WINDOW_CLASS;
	RegisterClassW(&wndClass);

	auto* window = CreateWindowExW(
	    0,
	    EVENT_WINDOW_CLASS,
	    L"",
	    0,
	    0,
	    0,
	    0,
	    0,
	    HWND_MESSAGE,
	    nullptr,
	    wndClass.hInstance,
	    nullptr
	);

	if (window == nullptr) {
		qCWarning(logTracker) << "Failed to create the event window, windows won't be tracked live.";
		return;
	}

	gEventTarget.store(window);
	std::thread(&eventThreadMain).detach();
}

void setParkNewWindows(bool park) {
	gParkNew.store(park);
	ParkHook::instance()->setParking(park);
}

void claimEarlyPark(HWND hwnd) {
	if (parkedByHook(hwnd)) unmarkHook(hwnd);
	if (gEarlyParkCount.load() == 0) return;
	auto lock = std::lock_guard(gParkMutex);
	gEarlyParked.erase(hwnd);
	gReshown.erase(hwnd);
	gEarlyParkCount.store(static_cast<int>(gEarlyParked.size()));
}

QRect takeEarlyPark(HWND hwnd) {
	if (parkedByHook(hwnd)) unmarkHook(hwnd);
	if (gEarlyParkCount.load() == 0) return {};
	auto lock = std::lock_guard(gParkMutex);
	auto found = gEarlyParked.find(hwnd);
	if (found == gEarlyParked.end()) return {};
	const auto rect = found->second.first;
	gEarlyParked.erase(found);
	gEarlyParkCount.store(static_cast<int>(gEarlyParked.size()));
	return {rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top};
}

bool parkedAtOpen(HWND hwnd) {
	auto lock = std::lock_guard(gParkMutex);
	return gParkedAtOpen.contains(hwnd);
}

bool takeReshown(HWND hwnd) {
	auto lock = std::lock_guard(gParkMutex);
	return gReshown.erase(hwnd) != 0;
}

bool isEarlyParked(HWND hwnd) {
	if (parkedByHook(hwnd)) return true;
	if (gEarlyParkCount.load() == 0) return false;
	auto lock = std::lock_guard(gParkMutex);
	return gEarlyParked.contains(hwnd);
}

void releaseEarlyPark(HWND hwnd) {
	if (gEarlyParkCount.load() == 0) return;
	RECT rect {};
	{
		auto lock = std::lock_guard(gParkMutex);
		auto found = gEarlyParked.find(hwnd);
		if (found == gEarlyParked.end()) return;
		rect = found->second.first;
		gEarlyParked.erase(found);
		gEarlyParkCount.store(static_cast<int>(gEarlyParked.size()));
	}
	putBack(hwnd, rect);
}

QRect peekEarlyPark(HWND hwnd, bool peek) {
	if (!peek) {
		if (gPeekCount.load() == 0) return {};
		auto lock = std::lock_guard(gParkMutex);
		if (gPeeking.erase(hwnd) == 0) return {};
		gPeekCount.store(static_cast<int>(gPeeking.size()));
		if (auto found = gEarlyParked.find(hwnd); found != gEarlyParked.end())
			found->second.second = static_cast<qint64>(GetTickCount64());
		return {};
	}
	const auto byHook = parkedByHook(hwnd);
	RECT wanted {};
	if (byHook) wanted = hookWanted(hwnd);
	else GetWindowRect(hwnd, &wanted);
	{
		auto lock = std::lock_guard(gParkMutex);
		gPeeking.insert(hwnd);
		gPeekCount.store(static_cast<int>(gPeeking.size()));
		wanted = gEarlyParked.try_emplace(hwnd, wanted, static_cast<qint64>(GetTickCount64())).first->second.first;
		gEarlyParkCount.store(static_cast<int>(gEarlyParked.size()));
	}
	if (byHook) unmarkHook(hwnd);
	return {wanted.left, wanted.top, wanted.right - wanted.left, wanted.bottom - wanted.top};
}

bool peeksEarly(HWND hwnd) {
	if (gPeekCount.load() == 0) return false;
	auto lock = std::lock_guard(gParkMutex);
	return gPeeking.contains(hwnd);
}

void releaseEarlyParks() {
	std::vector<std::pair<HWND, RECT>> parked;
	{
		auto lock = std::lock_guard(gParkMutex);
		for (const auto& [hwnd, entry]: gEarlyParked) parked.emplace_back(hwnd, entry.first);
		for (const auto& [hwnd, rect]: gHiddenParked) parked.emplace_back(hwnd, rect);
		for (const auto& [hwnd, rect]: gUnbornParked) parked.emplace_back(hwnd, rect);
		gUnbornParked.clear();
		gUnbornCount.store(0);
		gEarlyParked.clear();
		gHiddenParked.clear();
		gPeeking.clear();
		gPeekCount.store(0);
		gReshown.clear();
		gEarlyParkCount.store(0);
	}
	for (const auto& [hwnd, rect]: parked) putBack(hwnd, rect);
}

void WindowTracker::drainEvents() {
	gEventWakePending.store(false);
	if (gEarlyParkCount.load() > 0) {
		QTimer::singleShot(EARLY_PARK_MS + 50, this, []() { releaseStaleEarlyParks(); });
		QTimer::singleShot(EARLY_PARK_SAFETY_MS + 50, this, []() { releaseStaleEarlyParks(); });
	}

	auto events = std::move(this->spareEvents);
	events.clear();

	{
		auto lock = std::lock_guard(gEventMutex);
		events.swap(gEvents);
	}

	for (const auto& e: events) this->onEvent(e.event, e.hwnd, e.time);

	events.clear();
	this->spareEvents = std::move(events);
}

bool WindowTracker::refuseStolenForeground(HWND hwnd) {
	constexpr ULONGLONG REQUEST_MS = 1000;
	constexpr DWORD CLICK_MS = 500;
	auto* top = hwnd == nullptr ? nullptr : GetAncestor(hwnd, GA_ROOT);
	if (top == nullptr) return false;
	auto* layer = this->mLastForeground;
	DWORD layerPid = 0;
	if (layer != nullptr) GetWindowThreadProcessId(layer, &layerPid);
	// As in Hyprland, while a shell layer holds the keyboard no app takes it on its own: only the user
	// (a click, Alt+Tab) or the manager moves it. Windows Terminal, for one, activates its windows while closing one.
	const auto layerHoldsKeyboard = layer != nullptr && layer != top && layerPid != GetCurrentProcessId()
	                             && isOwnProcessWindow(layer) && !this->byHwnd.contains(layer) && IsWindowVisible(layer) != FALSE
	                             && (GetWindowLongPtrW(layer, GWL_EXSTYLE) & WS_EX_NOACTIVATE) == 0;
	const auto request = lastForegroundRequest();
	const auto requested = request.hwnd == top && GetTickCount64() - request.at < REQUEST_MS;
	const auto click = keys::lastClickTime();
	// A click gives the keyboard only to the window it landed on.
	const auto clicked = click != 0 && GetTickCount() - click < CLICK_MS
	                  && GetAncestor(WindowFromPoint(keys::lastClickPoint()), GA_ROOT) == top;
	const auto altTab = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
	if (!layerHoldsKeyboard || isOwnProcessWindow(top) || requested || clicked || altTab) {
		this->mLastForeground = top;
		return false;
	}
	const auto restored = forceForegroundWindow(layer);
	qCInfo(logTracker) << "Refused the foreground to" << top << "while" << layer << "holds the keyboard; gave it back:" << restored;
	if (!restored) {
		// Windows can refuse the handback right as an app shows itself; retry while the refused window stays in front.
		for (const auto delay: {30, 80, 150, 300, 500}) {
			QTimer::singleShot(delay, this, [layer, top]() {
				if (GetAncestor(GetForegroundWindow(), GA_ROOT) == top && IsWindow(layer) != FALSE && IsWindowVisible(layer) != FALSE) {
					forceForegroundWindow(layer);
				}
			});
		}
	}
	return true;
}

void WindowTracker::onEvent(DWORD event, HWND hwnd, DWORD time) {
	auto tracked = this->byHwnd.contains(hwnd);

	switch (event) {
	case EVENT_OBJECT_CREATE:
		if (!tracked) emit this->windowCreated(hwnd);
		return;
	case EVENT_SYSTEM_FOREGROUND:
		if (this->refuseStolenForeground(hwnd)) return;
		this->foregroundDirty = true;
		if (!tracked) this->candidates.insert(hwnd);
		emit this->foregroundChanged(hwnd, time);
		break;
	case EVENT_OBJECT_LOCATIONCHANGE:
		if (!tracked) return;
		announceWhenOnScreen(hwnd);
		this->dirty[hwnd].state = true;

		if (this->moving.contains(hwnd)) {
			if (!this->flushTimer.isActive()) this->flushTimer.start(MOVING_FLUSH_MS);
			return;
		}
		break;
	case EVENT_OBJECT_DESTROY:
	case EVENT_OBJECT_HIDE:
		if (event == EVENT_OBJECT_DESTROY) gOnScreen.erase(hwnd);
		if (!tracked) return;
		this->dirty[hwnd].eligibility = true;
		break;
	case EVENT_OBJECT_SHOW:
		if (tracked) this->dirty[hwnd].eligibility = true;
		else this->candidates.insert(hwnd);
		break;
	case EVENT_OBJECT_NAMECHANGE:
		if (tracked) this->dirty[hwnd].title = true;
		else this->candidates.insert(hwnd);
		break;
	case EVENT_OBJECT_CLOAKED:
	case EVENT_OBJECT_UNCLOAKED:
		this->mDesktops->noteCloakChange();
		this->foregroundDirty = true;
		if (tracked) {
			this->dirty[hwnd].state = true;
			auto& askShell = this->cloakSettling[hwnd];
			askShell = askShell || event == EVENT_OBJECT_CLOAKED;
			this->cloakSettleTimer.start();
		} else {
			this->candidates.insert(hwnd);
		}
		break;
	case EVENT_SYSTEM_MINIMIZESTART:
	case EVENT_SYSTEM_MINIMIZEEND:
		if (tracked) this->dirty[hwnd].state = true;
		else this->candidates.insert(hwnd);
		break;
	case EVENT_SYSTEM_MOVESIZESTART:
	case EVENT_SYSTEM_MOVESIZEEND:
		if (!tracked) return;
		this->dirty[hwnd].state = true;

		if (event == EVENT_SYSTEM_MOVESIZESTART) {
			this->moving.insert(hwnd);
			emit this->moveSizeStarted(this->byHwnd.value(hwnd));
		} else {
			this->moving.remove(hwnd);
			emit this->moveSizeEnded(this->byHwnd.value(hwnd));
		}
		break;
	default: return;
	}

	this->schedule();
}

void WindowTracker::noteMoveSize(HWND hwnd, bool started) {
	auto event = started ? EVENT_SYSTEM_MOVESIZESTART : EVENT_SYSTEM_MOVESIZEEND;
	this->onEvent(event, hwnd, GetTickCount());
}

void WindowTracker::schedule() {
	if (!this->flushTimer.isActive() || this->flushTimer.interval() != 0) this->flushTimer.start(0);
}

void WindowTracker::flush() {
	auto candidates = this->candidates.takeAll();

	for (auto* hwnd: candidates) {
		if (!this->byHwnd.contains(hwnd) && this->isEligible(hwnd)) {
			this->addWindow(hwnd);
			if (hwnd == GetForegroundWindow()) this->foregroundDirty = true;
		}
	}

	auto dirty = std::move(this->dirty);
	this->dirty.clear();

	for (auto iter = dirty.constBegin(); iter != dirty.constEnd(); ++iter) {
		auto* window = this->byHwnd.value(iter.key());
		if (window == nullptr) continue;

		const auto& d = iter.value();

		if (d.eligibility && !this->isEligible(iter.key())) {
			this->removeWindow(window);
			continue;
		}

		Qt::beginPropertyUpdateGroup();
		if (d.title) window->refreshTitle();
		if (d.state) window->refreshState();
		if (d.desktop) window->refreshDesktop(d.askShell);
		if (d.desktop && window->uwpFrame) window->refreshIdentity();
		Qt::endPropertyUpdateGroup();
	}

	if (this->foregroundDirty) {
		this->foregroundDirty = false;
		this->sweepDestroyed();
		this->updateActive();
	}

	emit this->flushed();
}

bool WindowTracker::sweepDestroyed() {
	auto removed = false;

	for (auto* window: QList(this->mWindows)) {
		if (!IsWindow(window->hwnd())) {
			this->removeWindow(window);
			removed = true;
		}
	}

	return removed;
}

namespace {

bool isDialog(HWND hwnd) {
	auto* owner = GetWindow(hwnd, GW_OWNER);
	if (owner == nullptr || !IsWindowVisible(owner) || isOwnProcessWindow(owner)) return false;
	if (!captioned(hwnd)) return false;
	constexpr auto passive = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
	return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & passive) == 0;
}

}

bool WindowTracker::isEligible(HWND hwnd) const {
	if (hwnd == nullptr || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) return false;
	if (GetAncestor(hwnd, GA_ROOT) != hwnd) return false;

	auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
	if ((style & WS_CHILD) != 0) return false;

	auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	auto appWindow = (exStyle & WS_EX_APPWINDOW) != 0;
	if ((exStyle & WS_EX_TOOLWINDOW) != 0 && !appWindow) return false;

	if (!appWindow) {
		HWND walk = nullptr;
		auto* next = GetAncestor(hwnd, GA_ROOTOWNER);

		while (next != walk) {
			walk = next;
			next = GetLastActivePopup(walk);
			if (IsWindowVisible(next)) break;
		}

		if (walk != hwnd && !isDialog(hwnd)) return false;
	}

	if (isShellClass(windowClass(hwnd))) return false;
	if (GetWindowTextLengthW(hwnd) == 0) return false;

	DWORD cloaked = 0;
	DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));

	if (cloaked != 0 && this->mDesktops->isWindowOnCurrent(hwnd)) return false;

	return true;
}

void WindowTracker::addWindow(HWND hwnd) {
	auto* window = new TrackedWindow(this, hwnd);
	window->mPreexisting = !this->mScanned;

	Qt::beginPropertyUpdateGroup();
	window->refreshIdentity();
	window->refreshTitle();
	window->refreshState();
	window->refreshDesktop(false);
	Qt::endPropertyUpdateGroup();

	this->mWindows.append(window);
	this->byHwnd.insert(hwnd, window);

	{
		auto lock = std::lock_guard(gEventMutex);
		gTracked.insert(hwnd);
	}

	qCDebug(logTracker) << "Tracking" << window->addressHex() << window->appId() << window->title();
	emit this->windowAdded(window);
}

void WindowTracker::removeWindow(TrackedWindow* window) {
	qCDebug(logTracker) << "Dropping" << window->addressHex() << window->title();

	auto* hidden = window->hwnd();
	if (gParkNew.load() && IsWindow(hidden) && !IsWindowVisible(hidden)) {
		QTimer::singleShot(HIDDEN_PARK_DELAY_MS, this, [this, hidden]() {
			if (!gParkNew.load() || this->byHwnd.contains(hidden) || !IsWindow(hidden) || IsWindowVisible(hidden)
			    || !coversEarly(hidden))
				return;
			RECT rect {};
			if (!GetWindowRect(hidden, &rect) || rect.top >= parkedTop() - 50) return;
			{
				auto lock = std::lock_guard(gParkMutex);
				if (gHiddenParked.contains(hidden) || gEarlyParked.contains(hidden)) return;
				gHiddenParked[hidden] = rect;
			}
			qCDebug(logTracker) << "Parking hidden window" << hidden << "until it shows again";
			elevated::setWindowPos(
			    hidden,
			    nullptr,
			    rect.left,
			    parkedTop(),
			    0,
			    0,
			    SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
			);
		});
	}

	this->mWindows.removeOne(window);
	this->byHwnd.remove(window->hwnd());
	this->moving.remove(window->hwnd());

	{
		auto lock = std::lock_guard(gEventMutex);
		gTracked.erase(window->hwnd());
	}

	if (this->mActive == window) this->setActive(nullptr);

	emit this->windowRemoved(window);
	emit window->closed();
	window->deleteLater();
}

void WindowTracker::updateActive() {
	auto* foreground = GetForegroundWindow();
	if (this->holdPromise(foreground)) return;

	if (foreground == nullptr) {
		this->setActive(nullptr);
		return;
	}

	auto* window = this->byHwnd.value(foreground);
	if (window == nullptr && (isOwnProcessWindow(foreground) || isRiceportToolWindow(foreground))
	    && !this->isEligible(foreground)) {
		if (this->mActive != nullptr && !isShown(this->mActive->hwnd())) this->setActive(nullptr);
		return;
	}

	if (window == nullptr && this->isEligible(foreground)) {
		this->addWindow(foreground);
		window = this->byHwnd.value(foreground);
	}

	if (window != nullptr && !isShown(foreground)) {
		qCDebug(logTracker) << "Foreground" << window->addressHex() << "is on another desktop";
		window = nullptr;
		if (this->foregroundRetries++ < FOREGROUND_RETRIES) this->foregroundRetryTimer.start();
	} else {
		this->foregroundRetries = 0;
	}

	this->setActive(window);
}

void WindowTracker::refreshForeground() {
	this->foregroundDirty = true;
	this->schedule();
}

void WindowTracker::promiseActive(TrackedWindow* window) {
	this->mPromising = true;
	this->mPromised = window == nullptr ? nullptr : window->hwnd();
	this->mPromisedAt = GetTickCount64();
	this->mPromiseClick = keys::lastClickTime();
	this->promiseTimer.start();
	this->setActive(window);
}

// True while the promise holds: the foreground Windows reports is skipped.
bool WindowTracker::holdPromise(HWND foreground) {
	if (!this->mPromising) return false;
	auto reached = false;
	if (this->mPromised != nullptr) {
		reached = foreground != nullptr
		       && (foreground == this->mPromised || GetAncestor(foreground, GA_ROOTOWNER) == this->mPromised
		           || GetAncestor(foreground, GA_ROOT) == this->mPromised);
		if (this->byHwnd.value(this->mPromised) == nullptr) reached = true;
	} else {
		reached = foreground == nullptr || this->byHwnd.value(foreground) == nullptr;
	}
	const auto clicked = keys::lastClickTime() != this->mPromiseClick;
	if (reached || clicked || GetTickCount64() - this->mPromisedAt > PROMISE_LIMIT_MS) {
		this->mPromising = false;
		this->promiseTimer.stop();
		return false;
	}
	return true;
}

void WindowTracker::setActiveBehindLayer(TrackedWindow* window) {
	auto* foreground = GetForegroundWindow();
	if (foreground == nullptr || this->byHwnd.contains(foreground) || !isOwnProcessWindow(foreground)) return;
	this->setActive(window);
}

void WindowTracker::setActive(TrackedWindow* window) {
	if (window == this->mActive) return;

	Qt::beginPropertyUpdateGroup();
	if (this->mActive != nullptr) this->mActive->bActivated = false;
	this->mActive = window;
	if (window != nullptr) window->bActivated = true;
	Qt::endPropertyUpdateGroup();

	emit this->activeWindowChanged();
}

void WindowTracker::rescan() {
	QSet<HWND> seen;

	EnumWindows(
	    [](HWND hwnd, LPARAM param) -> BOOL {
		    auto* seen = reinterpret_cast<QSet<HWND>*>(param); // NOLINT(performance-no-int-to-ptr)
		    seen->insert(hwnd);
		    return TRUE;
	    },
	    reinterpret_cast<LPARAM>(&seen)
	);

	for (auto* window: QList(this->mWindows)) {
		if (!seen.contains(window->hwnd()) || !this->isEligible(window->hwnd())) {
			this->removeWindow(window);
		}
	}

	for (auto* hwnd: seen) {
		if (!this->byHwnd.contains(hwnd) && this->isEligible(hwnd)) this->addWindow(hwnd);
	}

	this->mScanned = true;
	this->updateActive();
	emit this->flushed();
}

QScreen* WindowTracker::screenFor(HMONITOR monitor) const {
	return this->screensByMonitor.value(monitor);
}

qsizetype WindowTracker::screenIndex(QScreen* screen) {
	return QGuiApplication::screens().indexOf(screen);
}

void WindowTracker::updateScreens() {
	this->screensByMonitor.clear();

	for (auto* screen: QGuiApplication::screens()) {
		auto* monitor = monitorForScreen(screen);
		if (monitor != nullptr) this->screensByMonitor.insert(monitor, screen);
	}
}

void TrackedWindow::forgetScreen(QScreen* screen) {
	if (this->bScreen.value() == screen) this->bScreen = nullptr;
}

void WindowTracker::onScreensChanged() {
	this->updateScreens();
	for (auto* window: this->mWindows) this->dirty[window->hwnd()].state = true;
	this->schedule();
}

void WindowTracker::settleCloakChanges() {
	auto settling = std::exchange(this->cloakSettling, {});
	for (auto iter = settling.constBegin(); iter != settling.constEnd(); ++iter) {
		if (!this->byHwnd.contains(iter.key())) continue;
		auto& d = this->dirty[iter.key()];
		d.eligibility = true;
		d.desktop = true;
		d.askShell = d.askShell || iter.value();
	}
	this->schedule();
}

void WindowTracker::onDesktopsChanged() {
	for (auto* window: this->mWindows) this->dirty[window->hwnd()].desktop = true;
	this->schedule();
}

} // namespace qs::windows
