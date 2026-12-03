#include "focus_manager.hpp"

#include <qlogging.h>
#include <qloggingcategory.h>
#include <qpoint.h>

#include "scratchpad.hpp"
#include "super_drag.hpp"
#include "tiling.hpp"
#include "util.hpp"
#include "virtual_desktops.hpp"
#include "window_tracker.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logFocus, "riceport.wm.focus", QtInfoMsg);

constexpr int REFOCUS_DELAY_MS = 60;
constexpr int REFOCUS_RETRY_MS = 120;
constexpr int REFOCUS_RETRIES = 12;
constexpr qsizetype HISTORY_LIMIT = 128;

bool busy(HWND foreground) {
	GUITHREADINFO gui {.cbSize = sizeof(GUITHREADINFO)};
	if (!GetGUIThreadInfo(GetWindowThreadProcessId(foreground, nullptr), &gui)) return false;
	constexpr DWORD modes = GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE | GUI_INMOVESIZE;
	return (gui.flags & modes) != 0 || gui.hwndCapture != nullptr;
}

bool shellPanel(HWND hwnd) {
	return hwnd != nullptr && isOwnProcessWindow(hwnd) && WindowTracker::instance()->windowFor(hwnd) == nullptr;
}

} // namespace

FocusManager* FocusManager::instance() {
	static auto* manager = new FocusManager();
	return manager;
}

FocusManager::FocusManager() {
	auto* tracker = WindowTracker::instance();
	auto* desktops = VirtualDesktops::instance();
	QObject::connect(tracker, &WindowTracker::activeWindowChanged, this, &FocusManager::noteActive);
	QObject::connect(tracker, &WindowTracker::windowRemoved, this, &FocusManager::windowRemoved);
	QObject::connect(desktops, &VirtualDesktops::currentChanged, this, &FocusManager::desktopChanged);
	QObject::connect(desktops, &VirtualDesktops::shownChanged, this, &FocusManager::desktopChanged);

	this->desktopTimer.setSingleShot(true);
	QObject::connect(&this->desktopTimer, &QTimer::timeout, this, [this] { this->refocusCurrent(nullptr, false); });
	this->noteActive();
}

void FocusManager::setFollowMouse(int mode) {
	this->mFollowMouse = mode;
	SuperDragManager::instance()->setFocusFollowsMouse(mode == 1);
}

void FocusManager::noteActive() {
	auto* window = WindowTracker::instance()->activeWindow();
	this->history.removeIf([window](const QPointer<TrackedWindow>& entry) { return entry.isNull() || entry == window; });
	if (window == nullptr) return;
	this->active = window;
	this->history.prepend(window);
	if (this->history.size() > HISTORY_LIMIT) this->history.resize(HISTORY_LIMIT);
}

bool FocusManager::focusable(TrackedWindow* window) {
	if (window == nullptr || window->minimized()) return false;
	const auto hwnd = window->hwnd();
	if (!IsWindow(hwnd) || !IsWindowVisible(hwnd) || !IsWindowEnabled(hwnd)) return false;
	return Scratchpad::holds(window) || VirtualDesktops::instance()->isWindowOnCurrent(hwnd);
}

TrackedWindow* FocusManager::lastFocusedOn(qint32 desktop, const TrackedWindow* except) const {
	for (const auto& entry: this->history) {
		auto* window = entry.data();
		if (window == nullptr || window == except || window->desktop() != desktop) continue;
		if (focusable(window)) return window;
	}
	return nullptr;
}

TrackedWindow* FocusManager::windowUnder(POINT point) {
	auto* tracker = WindowTracker::instance();
	auto* hit = WindowFromPoint(point);
	auto* root = hit != nullptr ? GetAncestor(hit, GA_ROOT) : nullptr;
	auto* window = root != nullptr ? tracker->windowFor(root) : nullptr;
	if (window == nullptr && root != nullptr && isOwnProcessWindow(root)) {
		if (auto* tiling = TilingManager::active()) window = tiling->tileAt(QPoint(point.x, point.y));
	}
	return window;
}

void FocusManager::focus(TrackedWindow* window, bool keepStacking) {
	const auto hwnd = window->hwnd();
	auto* anchor = keepStacking ? GetWindow(hwnd, GW_HWNDPREV) : nullptr;
	if (anchor != nullptr && (GetWindowLongPtrW(anchor, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) anchor = nullptr;
	if (auto* tiling = TilingManager::active()) tiling->noteHoverFocus(hwnd);
	auto* target = GetLastActivePopup(hwnd);
	if (target == nullptr || !IsWindowVisible(target)) target = hwnd;
	if (!forceForegroundWindow(target)) return;
	if (anchor != nullptr && IsWindow(anchor)) {
		SetWindowPos(hwnd, anchor, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
	}
}

void FocusManager::hover(POINT point) {
	if (this->mFollowMouse != 1) return;
	auto* desktops = VirtualDesktops::instance();
	if (desktops->shownIndex() != desktops->currentIndex()) return;

	auto* target = windowUnder(point);
	if (!focusable(target)) return;
	auto* foreground = GetForegroundWindow();
	if (target->hwnd() == foreground) return;
	if (foreground != nullptr) {
		if (GetAncestor(foreground, GA_ROOTOWNER) == target->hwnd()) return;
		if (shellPanel(foreground) || busy(foreground)) return;
	}

	auto* scratchpad = Scratchpad::instance();
	if (scratchpad->shown() && !scratchpad->contains(target)) return;
	auto* tiling = TilingManager::active();
	if (tiling != nullptr && !tiling->allowsHoverFocus(target)) return;

	focus(target, true);
}

void FocusManager::desktopChanged() {
	this->desktopRetries = 0;
	this->desktopTimer.start(REFOCUS_DELAY_MS);
}

void FocusManager::windowRemoved(TrackedWindow* window) {
	const auto wasActive = window == this->active.data() || this->active.isNull();
	this->history.removeIf([window](const QPointer<TrackedWindow>& entry) { return entry.isNull() || entry == window; });
	if (!wasActive) return;
	QTimer::singleShot(REFOCUS_DELAY_MS, this, [this] { this->refocusCurrent(nullptr, this->mFocusOnClose == 1); });
}

void FocusManager::refocusCurrent(const TrackedWindow* except, bool underCursor) {
	auto* desktops = VirtualDesktops::instance();
	auto* foreground = GetForegroundWindow();
	if (foreground != nullptr && (shellPanel(foreground) || busy(foreground) || desktops->shownIndex() != desktops->currentIndex())) {
		if (this->desktopRetries++ < REFOCUS_RETRIES) this->desktopTimer.start(REFOCUS_RETRY_MS);
		return;
	}

	TrackedWindow* target = nullptr;
	if (underCursor) {
		POINT cursor {};
		if (GetCursorPos(&cursor)) target = windowUnder(cursor);
		if (!focusable(target)) target = nullptr;
	}
	if (target == nullptr) target = this->lastFocusedOn(static_cast<qint32>(desktops->currentIndex()), except);
	if (target == nullptr && this->mFollowMouse == 1) {
		POINT cursor {};
		if (GetCursorPos(&cursor)) target = windowUnder(cursor);
		if (!focusable(target)) target = nullptr;
	}
	if (target == nullptr || target->hwnd() == foreground) return;

	auto* scratchpad = Scratchpad::instance();
	if (scratchpad->shown() && !scratchpad->contains(target)) return;
	qCDebug(logFocus) << "Refocus" << target->hwnd() << "after" << (underCursor ? "close" : "desktop change");
	focus(target, false);
}

} // namespace qs::windows
