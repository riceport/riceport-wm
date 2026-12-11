#include "panel_stack.hpp"
#include "blur_sources.hpp"

#include <algorithm>
#include <cwchar>
#include <ranges>
#include <utility>

#include <qhash.h>
#include <qlist.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qset.h>
#include <qt_windows.h>
#include <qtimer.h>

#include "dwindle_scene.hpp"
#include "elevated_helper/client.hpp"
#include "layer_plan.hpp"
#include "tiling.hpp"
#include "util.hpp"
#include "virtual_desktops.hpp"

#include <dwmapi.h>

namespace qs::windows {

namespace {
Q_LOGGING_CATEGORY(logLayers, "quickshell.windows.layers", QtWarningMsg);

constexpr int MINIMUM_SIZE = 40;
constexpr int BAR_TRANSITION_MS = 190;
constexpr auto* CORNER_PROP = L"QuickshellScreenCornerIndex";

bool topmost(HWND hwnd) { return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0; }

quintptr idOf(HWND hwnd) { return reinterpret_cast<quintptr>(hwnd); }

HWND windowOf(quintptr id) {
	return reinterpret_cast<HWND>(id); // NOLINT(performance-no-int-to-ptr)
}

bool plainlySeen(HWND hwnd) {
	if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
	RECT rect {};
	if (!GetWindowRect(hwnd, &rect) || rect.right - rect.left < MINIMUM_SIZE || rect.bottom - rect.top < MINIMUM_SIZE)
		return false;
	DWORD cloaked = 0;
	DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
	return cloaked == 0;
}

QList<LayerWindow> currentOrder() {
	QList<LayerWindow> order;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		order.append({.id = idOf(hwnd), .topmost = topmost(hwnd), .covers = !topmost(hwnd) && plainlySeen(hwnd)});
	}
	return order;
}

bool overlaps(HWND a, HWND b) {
	RECT ra {};
	RECT rb {};
	RECT shared {};
	if (!GetWindowRect(a, &ra) || !GetWindowRect(b, &rb)) return true;
	return IntersectRect(&shared, &ra, &rb) != FALSE;
}

bool onTopOfOthers(HWND hwnd, QList<HWND>& ownAbove) {
	if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) return false;

	for (auto* above = GetWindow(hwnd, GW_HWNDPREV); above != nullptr;
	     above = GetWindow(above, GW_HWNDPREV))
	{
		if (isOwnProcessWindow(above)) ownAbove.append(above);
		else if (IsWindowVisible(above)) return false;
	}

	return true;
}

template <typename Pred>
bool onlyBelow(HWND hwnd, Pred allowed) {
	for (auto* below = GetWindow(hwnd, GW_HWNDNEXT); below != nullptr;
	     below = GetWindow(below, GW_HWNDNEXT))
	{
		if (!allowed(below)) return false;
	}

	return true;
}

bool aboveWindows(const PanelStack::Panel& panel) { return panel.layer > PanelStack::Layer::Bottom; }

// The layer a fullscreen window hides, as in Hyprland.
bool hiddenByFullscreen(const PanelStack::Panel& panel) {
	return panel.layer == PanelStack::Layer::Top && !panel.embedded;
}

QList<HWND> fromLowest(const QSet<HWND>& windows) {
	QList<HWND> list;
	if (windows.isEmpty()) return list;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (windows.contains(hwnd)) list.prepend(hwnd);
	}
	return list;
}

} // namespace

PanelStack* PanelStack::instance() {
	static auto* stack = new PanelStack(); // NOLINT
	return stack;
}

void PanelStack::setLayerRequest(LayerRequest request) { this->layerRequest = std::move(request); }

void PanelStack::requestLayer(qint64 id) const {
	if (this->layerRequest) this->layerRequest(id);
}

void PanelStack::updatePanel(const Panel& panel) { this->info.insert(panel.id, panel); }

void PanelStack::forgetPanel(qint64 id) {
	this->order.removeOne(id);
	this->info.remove(id);
}

void PanelStack::addPanel(qint64 id) {
	if (!this->order.contains(id)) this->order.push_back(id);
}

void PanelStack::removePanel(qint64 id) { this->order.removeOne(id); }

QList<PanelStack::Panel> PanelStack::members() const {
	QList<Panel> list;
	for (auto id: this->order) {
		auto found = this->info.find(id);
		if (found != this->info.end()) list.append(*found);
	}
	return list;
}

void PanelStack::stack(qint64 id) {
	auto found = this->info.find(id);
	if (found == this->info.end()) return;
	const auto panel = *found;
	auto* hwnd = panel.hwnd;
	if (hwnd == nullptr || panel.embedded) return;

	HWND insertAfter = nullptr;
	switch (panel.layer) {
	case Layer::Background:
	case Layer::Bottom: insertAfter = HWND_BOTTOM; break;
	case Layer::Top:
	{
		auto* monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
		if (!this->mCoverOverPanels && this->mReturning.value(monitor).contains(hwnd)) {
			// Right under the scene, so that the panel is there the moment the scene goes.
			auto* scene = DwindleScene::hostOn(monitor);
			if (scene == nullptr || !topmost(scene)) return;
			auto* below = GetWindow(scene, GW_HWNDNEXT);
			while (below != nullptr && below != hwnd && this->isAbovePanel(below)) below = GetWindow(below, GW_HWNDNEXT);
			if (below == hwnd) return;
			SetWindowPos(hwnd, scene, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
			qCDebug(logLayers) << "Panel" << hwnd << "waits under the scene" << scene;
			return;
		}
		auto* fullscreen = this->managedFullscreenForBar(panel);
		const auto holdingBar = fullscreen != nullptr && this->holdingFullscreenBar(hwnd);
		if (!this->mCoverOverPanels && !holdingBar && IsWindow(fullscreen)) {
			constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS;
			if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0)
				SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, flags);
			auto* cover = DwindleScene::coverUnder(fullscreen);
			auto* under = cover != nullptr && GetWindow(fullscreen, GW_HWNDNEXT) == cover ? cover : fullscreen;
			// The other panels may already be between the two: that is in place too, or they would take turns.
			auto* below = GetWindow(under, GW_HWNDNEXT);
			while (below != nullptr && below != hwnd && this->isAbovePanel(below)) below = GetWindow(below, GW_HWNDNEXT);
			if ((GetWindowLongPtrW(fullscreen, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0 && below != hwnd) {
				SetWindowPos(hwnd, under, 0, 0, 0, 0, flags);
				qCDebug(logLayers) << "Panel" << hwnd << "goes under the fullscreen window" << fullscreen;
			}
			return;
		}
		auto delayingBar = this->barLeavingScreen(panel);
		const auto underApp = this->fullscreenAppActive() && !this->mCoverActive && !this->dwindleBarAbove(panel);
		// What was decided here is what the next recheck has to compare with: it runs later than whoever asked
		// for it, and a panel sent down by a passing foreground stayed there, with the windows over the shell.
		this->mFullscreenBehind = underApp;
		auto behind = (underApp || this->shellFullscreen(hwnd)) && !delayingBar && !holdingBar;
		behind = behind || this->mCoverOverPanels;
		insertAfter = behind ? HWND_BOTTOM : HWND_TOPMOST;
		if (behind == topmost(hwnd)) {
			wchar_t foreground[64] {};
			GetClassNameW(GetForegroundWindow(), foreground, 64);
			qCDebug(logLayers) << "Panel" << hwnd << (behind ? "goes under the windows" : "goes over the windows") << "app"
			                       << underApp << "shell" << this->shellFullscreen(hwnd) << "cover" << this->mCoverActive
			                       << this->mCoverOverPanels << "foreground" << QString::fromWCharArray(foreground);
		}
	}
		break;
	case Layer::Overlay: insertAfter = HWND_TOPMOST; break;
	}

	this->restackHwnd(hwnd, insertAfter, panel.layer != Layer::Overlay);
	if (panel.layer == Layer::Bottom) this->lowerBackgrounds();
}

void PanelStack::restackHwnd(HWND hwnd, HWND insertAfter, bool raiseOverlays) {
	constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;

	QList<HWND> ownAbove;
	auto inPlace = false;
	const auto top = insertAfter == HWND_TOPMOST;
	if (top) {
		insertAfter = PanelStack::cornerStackingAnchor();
		inPlace = onTopOfOthers(hwnd, ownAbove)
		    && (insertAfter == HWND_TOPMOST || ownAbove.contains(insertAfter));
	} else if (insertAfter == HWND_BOTTOM) {
		inPlace = onlyBelow(hwnd, &isOwnProcessWindow);
	}

	QList<HWND> overlays;
	if (raiseOverlays && top) {
		for (const auto& panel: this->members() | std::views::reverse) {
			if (panel.layer != Layer::Overlay) continue;
			auto* overlay = panel.hwnd;
			if (overlay == nullptr || overlay == hwnd || !IsWindowVisible(overlay)) continue;
			if (inPlace && ownAbove.contains(overlay)) continue;
			if (overlaps(hwnd, overlay)) overlays.append(overlay);
		}
	}

	if (overlays.isEmpty()) {
		if (!inPlace) SetWindowPos(hwnd, insertAfter, 0, 0, 0, 0, flags);
		return;
	}

	auto* previous = insertAfter;
	for (auto* overlay: overlays) {
		SetWindowPos(overlay, previous, 0, 0, 0, 0, flags);
		previous = overlay;
	}
	if (!inPlace) SetWindowPos(hwnd, previous, 0, 0, 0, 0, flags);
}

void PanelStack::lowerBackgrounds() {
	const auto panels = this->members();
	auto isBackground = [&panels](HWND hwnd) {
		return std::ranges::any_of(panels, [hwnd](const Panel& panel) {
			return panel.layer == Layer::Background && panel.hwnd == hwnd;
		});
	};

	for (const auto& panel: panels) {
		if (panel.layer != Layer::Background || panel.embedded) continue;
		auto* hwnd = panel.hwnd;
		if (hwnd == nullptr || onlyBelow(hwnd, isBackground)) continue;
		SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
	}
}

bool PanelStack::fullscreenAppActive() const {
	if (!this->mFullscreenApp && !this->mTrackedFullscreen) return false;
	auto* foreground = GetForegroundWindow();
	if (foreground != nullptr && isOwnProcessWindow(foreground)) return false;
	// The desktop itself has the foreground on an empty workspace, and it is as big as the screen.
	if (foreground == GetShellWindow()) return false;
	wchar_t name[32] {};
	if (foreground != nullptr && GetClassNameW(foreground, name, 32) > 0 && std::wcscmp(name, L"WorkerW") == 0) return false;
	RECT frame {};
	MONITORINFO monitor {.cbSize = sizeof(MONITORINFO)};
	if (foreground == nullptr || !GetWindowRect(foreground, &frame)
	    || !GetMonitorInfoW(MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST), &monitor))
		return false;
	const auto& screen = monitor.rcMonitor;
	if (frame.left > screen.left || frame.top > screen.top || frame.right < screen.right
	    || frame.bottom < screen.bottom)
		return false;
	if (!DwindleScene::enabled()) return true;
	auto* tiling = TilingManager::active();
	return tiling == nullptr || !tiling->occupiesDwindleTile(foreground);
}

bool PanelStack::shellFullscreen(HWND hwnd) const {
	return this->mShellFullscreen.contains(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
}

bool PanelStack::barLeavingScreen(const Panel& panel) const {
	return hiddenByFullscreen(panel) && this->mFullscreenBarTransition.contains(MonitorFromWindow(panel.hwnd, MONITOR_DEFAULTTONULL));
}

HWND PanelStack::managedFullscreenForBar(const Panel& panel) const {
	if (!hiddenByFullscreen(panel)) return nullptr;
	return this->mManagedFullscreen.value(MonitorFromWindow(panel.hwnd, MONITOR_DEFAULTTONULL));
}

bool PanelStack::holdingFullscreenBar(HWND hwnd) const {
	return this->mFullscreenBarHandoffs.contains(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL));
}

bool PanelStack::dwindleBarAbove(const Panel& panel) const {
	return hiddenByFullscreen(panel) && this->dwindleBarMonitors.contains(MonitorFromWindow(panel.hwnd, MONITOR_DEFAULTTONULL));
}

void PanelStack::setFullscreenAppActive(bool active) {
	if (active == this->mFullscreenApp) return;
	this->mFullscreenApp = active;
	this->restackTop();
}

void PanelStack::setTrackedFullscreen(bool active) {
	this->mTrackedFullscreen = active;
	this->recheckFullscreenApp();
}

void PanelStack::restackTop() {
	this->mFullscreenBehind = this->fullscreenAppActive();
	for (auto id: QList(this->order)) {
		auto found = this->info.find(id);
		if (found != this->info.end() && found->layer == Layer::Top) this->requestLayer(id);
	}
}

QList<HWND> PanelStack::aboveWindowHandles() const {
	QList<HWND> list;
	for (const auto& panel: this->members()) {
		if (panel.embedded || !aboveWindows(panel)) continue;
		auto* hwnd = panel.hwnd;
		if (hwnd != nullptr && IsWindowVisible(hwnd)) list.append(hwnd);
	}
	return list;
}

bool PanelStack::isAbovePanel(HWND hwnd) const {
	return hwnd != nullptr && std::ranges::any_of(this->info, [hwnd](const Panel& panel) {
		return panel.hwnd == hwnd && !panel.embedded && aboveWindows(panel);
	});
}

bool PanelStack::isWallpaper(HWND hwnd) const {
	if (hwnd == nullptr) return false;
	return hwnd == GetShellWindow() || std::ranges::any_of(this->info, [hwnd](const Panel& panel) {
		return panel.hwnd == hwnd && !panel.embedded && !aboveWindows(panel);
	});
}

QList<HWND> PanelStack::panelsOverFullscreen(HMONITOR monitor) const {
	QSet<HWND> panels;
	for (const auto& panel: this->members()) {
		auto* hwnd = panel.hwnd;
		if (hwnd != nullptr && IsWindowVisible(hwnd) && topmost(hwnd)
		    && MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL) == monitor
		    && this->managedFullscreenForBar(panel) != nullptr)
			panels.insert(hwnd);
	}
	return fromLowest(panels);
}

void PanelStack::prepareReturn(HMONITOR monitor) {
	if (!this->mManagedFullscreen.contains(monitor)) return;
	QSet<HWND> panels;
	for (const auto& panel: this->members()) {
		if (panel.hwnd != nullptr && hiddenByFullscreen(panel) && IsWindowVisible(panel.hwnd)
		    && MonitorFromWindow(panel.hwnd, MONITOR_DEFAULTTONULL) == monitor)
			panels.insert(panel.hwnd);
	}
	this->mFullscreenBarHandoffs.remove(monitor);
	if (!panels.isEmpty()) this->mReturning.insert(monitor, panels);
}

void PanelStack::placeReturning(HMONITOR monitor) {
	if (!this->mReturning.contains(monitor)) return;
	if (!DwindleScene::active(monitor)) {
		this->finishReturn(monitor);
		return;
	}
	const auto panels = this->mReturning.value(monitor);
	for (const auto& panel: this->members()) {
		if (panels.contains(panel.hwnd) && !topmost(panel.hwnd)) this->requestLayer(panel.id);
	}
}

void PanelStack::finishReturn(HMONITOR monitor) {
	if (this->mReturning.remove(monitor)) this->restackTop();
}

QList<HWND> PanelStack::returningPanels(HMONITOR monitor) const { return fromLowest(this->mReturning.value(monitor)); }

void PanelStack::prepareFullscreenBarHandoff(HMONITOR monitor) {
	// Still coming back: the scene shows their copies already, so the real ones go down without showing over it.
	if (this->mReturning.remove(monitor)) return;
	this->mFullscreenBarHandoffs.insert(monitor);
}

void PanelStack::finishFullscreenBarHandoff(HMONITOR monitor, bool presenting) {
	if (!this->mFullscreenBarHandoffs.remove(monitor)) return;
	if (presenting) DwmFlush();
	this->restackTop();
}

void PanelStack::setDwindleBarAbove(HMONITOR monitor, bool above) {
	if (monitor == nullptr || this->dwindleBarMonitors.contains(monitor) == above) return;
	if (above) this->dwindleBarMonitors.insert(monitor);
	else this->dwindleBarMonitors.remove(monitor);

	for (auto id: QList(this->order)) {
		auto found = this->info.find(id);
		if (found == this->info.end()) continue;
		if (hiddenByFullscreen(*found) && found->hwnd != nullptr
		    && MonitorFromWindow(found->hwnd, MONITOR_DEFAULTTONULL) == monitor)
			this->requestLayer(id);
	}
}

QList<HWND> PanelStack::raiseDemoted() {
	QList<HWND> raised;
	for (auto id: QList(this->order)) {
		auto found = this->info.find(id);
		if (found == this->info.end()) continue;
		if (found->embedded || !aboveWindows(*found)) continue;
		auto* hwnd = found->hwnd;
		if (hwnd == nullptr || !IsWindowVisible(hwnd)) continue;
		if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) continue;
		this->requestLayer(id);
		raised.append(hwnd);
	}
	return raised;
}

void PanelStack::restack(const QList<HWND>& hwnds) {
	for (auto id: QList(this->order)) {
		auto found = this->info.find(id);
		if (found != this->info.end() && hwnds.contains(found->hwnd)) this->requestLayer(id);
	}
}

void PanelStack::setCoverActive(bool active) { this->mCoverActive = active; }

void PanelStack::setCoverOverPanels(bool active) {
	if (active == this->mCoverOverPanels) return;
	this->mCoverOverPanels = active;
	for (auto id: QList(this->order)) {
		auto found = this->info.find(id);
		if (found == this->info.end()) continue;
		if (found->embedded || !aboveWindows(*found)) continue;
		auto* hwnd = found->hwnd;
		if (hwnd == nullptr || !IsWindowVisible(hwnd)) continue;
		this->requestLayer(id);
	}
}

void PanelStack::recheckFullscreenApp() {
	if (this->fullscreenAppActive() != this->mFullscreenBehind) this->restackTop();
}

void PanelStack::setShellFullscreen(const QSet<HMONITOR>& monitors, const QHash<HMONITOR, HWND>& managed) {
	if (monitors == this->mShellFullscreen && managed == this->mManagedFullscreen) return;
	for (auto* monitor: monitors) {
		if (managed.contains(monitor)) {
			if (this->mFullscreenBarTransition.remove(monitor))
				++this->mBarTransitionGeneration[monitor];
			continue;
		}
		if (this->mShellFullscreen.contains(monitor)) continue;
		this->mFullscreenBarTransition.insert(monitor);
		auto generation = ++this->mBarTransitionGeneration[monitor];
		QTimer::singleShot(BAR_TRANSITION_MS, VirtualDesktops::instance(), [this, monitor, generation]() {
			if (this->mBarTransitionGeneration.value(monitor) != generation) return;
			this->mFullscreenBarTransition.remove(monitor);
			this->restackTop();
		});
	}
	for (auto* monitor: this->mShellFullscreen) {
		if (monitors.contains(monitor)) continue;
		this->mFullscreenBarHandoffs.remove(monitor);
		this->mFullscreenBarTransition.remove(monitor);
		++this->mBarTransitionGeneration[monitor];
	}
	this->mShellFullscreen = monitors;
	this->mManagedFullscreen = managed;
	this->restackTop();
}

bool PanelStack::isCornerWindow(HWND hwnd) {
	return GetPropW(hwnd, CORNER_PROP) != nullptr && isOwnProcessWindow(hwnd) && IsWindowVisible(hwnd);
}

HWND PanelStack::cornerStackingAnchor() {
	auto anchor = HWND_TOPMOST;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) break;
		if (isCornerWindow(hwnd)) anchor = hwnd;
	}
	return anchor;
}

bool PanelStack::staysAbove(HWND hwnd) {
	if (!topmost(hwnd) || isOwnProcessWindow(hwnd)) return false;
	if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
	if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0) return false;
	DWORD cloaked = 0;
	DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
	RECT rect {};
	return cloaked == 0 && GetWindowRect(hwnd, &rect) && rect.right - rect.left >= MINIMUM_SIZE
	    && rect.bottom - rect.top >= MINIMUM_SIZE;
}

void PanelStack::liftIntoBand(HWND hwnd, HWND after, UINT flags) {
	if (after == nullptr || after == HWND_TOPMOST || topmost(hwnd) || !topmost(after)) return;
	auto* next = GetWindow(after, GW_HWNDNEXT);
	if (next == hwnd) next = GetWindow(next, GW_HWNDNEXT);
	if (next != nullptr && topmost(next)) return;
	elevated::setWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, flags & ~static_cast<UINT>(SWP_SHOWWINDOW));
	qCDebug(logLayers) << "Lifted" << hwnd << "first:" << after << "is the last of the topmost windows";
}

HWND PanelStack::layerAnchor(const std::function<bool(HWND)>& skip) const {
	const auto panels = this->aboveWindowHandles();
	HWND lowest = nullptr;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (!topmost(hwnd)) continue;
		if (skip && skip(hwnd)) continue;
		if (panels.contains(hwnd) || PanelStack::isCornerWindow(hwnd) || PanelStack::staysAbove(hwnd)) lowest = hwnd;
	}
	return lowest;
}

bool PanelStack::applyLayers(const QList<HWND>& chain) {
	QList<quintptr> ids;
	for (auto* hwnd: chain) {
		if (hwnd != nullptr && IsWindow(hwnd) && !IsHungAppWindow(hwnd)) ids.append(idOf(hwnd));
	}
	auto* top = this->layerAnchor([&chain](HWND hwnd) { return chain.contains(hwnd); });
	auto moves = planLayers(currentOrder(), idOf(top), ids);
	// An app takes a while to move; a blur window of ours does not, and would land over the window it belongs
	// under. It goes first to where the window is sent, and the window then lands right over it.
	for (qsizetype i = 0; i + 1 < moves.size(); ++i) {
		auto& window = moves[i];
		auto& under = moves[i + 1];
		if (under.after != window.id || GetPropW(windowOf(under.id), blur::OWNER_PROP) != windowOf(window.id)) continue;
		under.after = window.after;
		std::swap(window, under);
		++i;
	}

	constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS;
	for (const auto& move: moves) {
		auto* hwnd = windowOf(move.id);
		auto* after = move.after == 0 ? HWND_TOPMOST : windowOf(move.after);
		PanelStack::liftIntoBand(hwnd, after, flags);
		auto moved = SetWindowPos(hwnd, after, 0, 0, 0, 0, flags) != FALSE;
		qCDebug(logLayers) << "Moved" << hwnd << "after" << after << moved;
	}
	return !moves.isEmpty();
}

} // namespace qs::windows
