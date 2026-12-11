#include "window_decorations.hpp"
#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <array>
#include <atomic>
#include <cstddef>

#include <qcolor.h>
#include <qcoreapplication.h>
#include <qhash.h>
#include <qobject.h>
#include <qpointer.h>
#include <qset.h>
#include <qstring.h>

#include "elevated_helper/client.hpp"
#include "hypr_window_rules.hpp"
#include "lua_config.hpp"
#include "inactive_dim.hpp"
#include "scratchpad.hpp"
#include "thumbnail_alpha.hpp"
#include "tiling.hpp"
#include "title_style.hpp"
#include "util.hpp"
#include "window_tracker.hpp"

#include <dwmapi.h>
#include <qloggingcategory.h>
#include <sddl.h>

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logDecorations, "riceport.wm.decorations", QtWarningMsg);

constexpr DWORD WINDOWS_11_BUILD = 22000;
constexpr std::size_t CRASH_SLOTS = 512;
constexpr auto LAYERED_MARK = L"RiceportAddedLayered";

std::array<std::atomic<HWND>, CRASH_SLOTS> gSlots {};        // NOLINT
std::array<std::atomic<HWND>, CRASH_SLOTS> gLayeredSlots {}; // NOLINT
std::atomic<bool> gBordersOverridden = false;          // NOLINT
std::atomic<bool> gCornersOverridden = false;          // NOLINT
std::atomic<bool> gOpacityOverridden = false;          // NOLINT
std::atomic<bool> gTitlesOverridden = false;           // NOLINT

void rememberIn(std::array<std::atomic<HWND>, CRASH_SLOTS>& table, HWND hwnd) {
	std::atomic<HWND>* free = nullptr;

	for (auto& slot: table) {
		auto* value = slot.load();
		if (value == hwnd) return;
		if (value == nullptr && free == nullptr) free = &slot;
	}

	if (free != nullptr) free->store(hwnd);
}

void forgetIn(std::array<std::atomic<HWND>, CRASH_SLOTS>& table, HWND hwnd) {
	for (auto& slot: table) {
		if (slot.load() == hwnd) slot.store(nullptr);
	}
}

void rememberForCrash(HWND hwnd) { rememberIn(gSlots, hwnd); }
void forgetForCrash(HWND hwnd) {
	forgetIn(gSlots, hwnd);
	forgetIn(gLayeredSlots, hwnd);
}

COLORREF colorRef(const QColor& color) {
	auto rgb = color.toRgb();
	return RGB(rgb.red(), rgb.green(), rgb.blue());
}

bool setBorder(HWND hwnd, COLORREF color) {
	return elevated::setDwmAttribute(hwnd, DWMWA_BORDER_COLOR, color);
}

bool setCorner(HWND hwnd, DWORD preference) {
	return elevated::setDwmAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, preference);
}

bool reachable(HWND hwnd) { return IsWindow(hwnd) && !IsHungAppWindow(hwnd); }

bool coversMonitor(HWND hwnd) {
	RECT rect {};
	if (!GetWindowRect(hwnd, &rect)) return false;

	MONITORINFO info {};
	info.cbSize = sizeof(info);
	if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info)) return false;

	const auto& screen = info.rcMonitor;
	return rect.left <= screen.left && rect.top <= screen.top && rect.right >= screen.right
	    && rect.bottom >= screen.bottom;
}

bool layered(HWND hwnd) { return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED) != 0; }

// Layered but fully opaque, with no colour key: it looks like a window that is not layered, so taking its alpha
// over changes nothing the app wants. Chromium leaves its windows like this.
bool plainLayered(HWND hwnd) {
	COLORREF key = 0;
	BYTE alpha = 0;
	DWORD flags = 0;
	return layered(hwnd) && GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags) && flags == LWA_ALPHA && alpha == 255;
}

// An app that keeps taking its alpha back is let be after this many times.
constexpr int MAX_ALPHA_LOSSES = 5;

void stripTitle(HWND hwnd) { elevated::stripTitle(hwnd); }
void giveTitleBack(HWND hwnd) { elevated::giveTitleBack(hwnd); }

} // namespace

DecorationManager* DecorationManager::instance() {
	static QPointer<DecorationManager> manager; // NOLINT

	if (manager.isNull()) {
		manager = new DecorationManager(QCoreApplication::instance());
	}

	return manager.data();
}

DecorationManager::DecorationManager(QObject* parent): QObject(parent) {
	this->pendingTimer = new QTimer(this);
	this->pendingTimer->setInterval(2000);
	QObject::connect(this->pendingTimer, &QTimer::timeout, this, &DecorationManager::retryPending);
	this->fadeTimer.setInterval(16);
	QObject::connect(&this->fadeTimer, &QTimer::timeout, this, &DecorationManager::stepFades);
	this->publishCornerRadius();
	QTimer::singleShot(0, this, &DecorationManager::update);
	QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this]() {
		this->restoreAll();
		this->stop();
	});
}

DecorationManager::~DecorationManager() { this->restoreAll(); }

bool DecorationManager::supported() { return windowsBuild() >= WINDOWS_11_BUILD; }

void DecorationManager::restoreForCrash() {
	auto borders = gBordersOverridden.load();
	auto corners = gCornersOverridden.load();
	auto opacity = gOpacityOverridden.load();
	auto titles = gTitlesOverridden.load();
	if (!borders && !corners && !opacity && !titles) return;

	for (auto& slot: gSlots) {
		auto* hwnd = slot.load();
		if (hwnd == nullptr || !reachable(hwnd)) continue;
		DWORD value = DWMWA_COLOR_DEFAULT;
		if (borders) DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &value, sizeof(value));
		value = DWMWCP_DEFAULT;
		if (corners) DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &value, sizeof(value));
		if (titles) qs::windows::titles::giveTitleBack(hwnd);
	}

	if (!opacity) return;
	for (auto& slot: gLayeredSlots) {
		auto* hwnd = slot.load();
		if (hwnd == nullptr || !reachable(hwnd) || !layered(hwnd)) continue;
		SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
	}
}

void DecorationManager::setBorders(const QString& borders) {
	auto value = borders.trimmed().toLower();
	if (value != QStringLiteral("colors") && value != QStringLiteral("none")) {
		value = QStringLiteral("system");
	}

	if (value == this->mBorders) return;
	this->mBorders = value;
	this->update();
	emit this->bordersChanged();
}

void DecorationManager::setActiveColor(const QColor& color) {
	if (color == this->mActiveColor) return;
	this->mActiveColor = color;
	if (this->borderMode() == BorderMode::Colors) this->update();
	emit this->activeColorChanged();
}

void DecorationManager::setInactiveColor(const QColor& color) {
	if (color == this->mInactiveColor) return;
	this->mInactiveColor = color;
	if (this->borderMode() == BorderMode::Colors) this->update();
	emit this->inactiveColorChanged();
}

void DecorationManager::setCorners(const QString& corners) {
	auto value = corners.trimmed();
	if (value != QStringLiteral("environment") && value != QStringLiteral("custom")) {
		value = QStringLiteral("windows");
	}

	if (value == this->mCorners) return;
	this->mCorners = value;
	this->publishCornerRadius();
	this->mRefreshCorners = true;
	this->update();
	this->mRefreshCorners = false;
	emit this->cornersChanged();
}

void DecorationManager::setCornerRadius(int radius) {
	radius = qBound(0, radius, 200);
	if (radius == this->mCornerRadius) return;
	this->mCornerRadius = radius;
	this->publishCornerRadius();
	this->mRefreshCorners = true;
	this->update();
	this->mRefreshCorners = false;
	emit this->cornerRadiusChanged();
}

int DecorationManager::cornerRadiusOverride() const {
	return this->mCorners == QStringLiteral("windows") ? 0 : this->mCornerRadius;
}

void DecorationManager::publishCornerRadius() {
	static LONG* view = nullptr;
	if (view == nullptr) {
		PSECURITY_DESCRIPTOR descriptor = nullptr;
		if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
		        L"D:(A;;GR;;;WD)(A;;GA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr
		    ))
			return;
		SECURITY_ATTRIBUTES attributes {sizeof(attributes), descriptor, FALSE};
		auto* mapping = CreateFileMappingW(
		    INVALID_HANDLE_VALUE, &attributes, PAGE_READWRITE, 0, 2 * sizeof(LONG), L"Local\\RiceportDecorations"
		);
		LocalFree(descriptor);
		if (mapping == nullptr) return;
		view = static_cast<LONG*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 2 * sizeof(LONG)));
		if (view == nullptr) return;
	}
	InterlockedExchange(view, this->cornerRadiusOverride());
	InterlockedExchange(view + 1, this->borderMode() == BorderMode::None ? 1 : 0);
}

void DecorationManager::setActiveOpacity(qreal opacity) {
	opacity = qBound(0.1, opacity, 1.0);
	if (qFuzzyCompare(opacity, this->mActiveOpacity)) return;
	this->mActiveOpacity = opacity;
	emit this->activeOpacityChanged();
	this->update();
}

void DecorationManager::setInactiveOpacity(qreal opacity) {
	opacity = qBound(0.1, opacity, 1.0);
	if (qFuzzyCompare(opacity, this->mInactiveOpacity)) return;
	this->mInactiveOpacity = opacity;
	emit this->inactiveOpacityChanged();
	this->update();
}

DecorationManager::BorderMode DecorationManager::borderMode() const {
	if (this->mBorders == QStringLiteral("colors")) return BorderMode::Colors;
	if (this->mBorders == QStringLiteral("none")) return BorderMode::None;
	return BorderMode::System;
}

DWORD DecorationManager::cornerPreference() const {
	if (this->mCorners == QStringLiteral("windows")) return DWMWCP_DEFAULT;
	if (this->mCornerRadius == 0) return DWMWCP_DONOTROUND;
	return DWMWCP_ROUND;
}

void DecorationManager::setTitleBars(bool shown) {
	if (shown == this->mTitleBars) return;
	this->mTitleBars = shown;
	this->update();
	emit this->titleBarsChanged();
}

bool DecorationManager::overriding() const {
	if (this->opacityOverriding() || !this->mTitleBars) return true;
	if (!DecorationManager::supported()) return false;
	return this->borderMode() != BorderMode::System || this->cornerPreference() != DWMWCP_DEFAULT;
}

bool DecorationManager::opacityOverriding() const {
	return this->alphaFor(true) != 255 || this->alphaFor(false) != 255
	    || LuaConfig::instance()->hasRuleEffect(QStringLiteral("opacity"));
}

BYTE DecorationManager::windowAlpha(HWND hwnd) const {
	const auto found = this->applied.constFind(hwnd);
	if (found != this->applied.constEnd() && found->painted) return DecorationManager::copyAlpha(hwnd);
	return found != this->applied.constEnd() && found->opacity ? found->alpha : BYTE(255);
}

namespace {
std::mutex gOpacityMutex;                         // NOLINT
std::unordered_map<HWND, DimLevel> gOpacityShown; // NOLINT
std::unordered_set<HWND> gPainted;                // NOLINT

void notePainted(HWND hwnd, bool painted) {
	auto lock = std::lock_guard(gOpacityMutex);
	if (painted) gPainted.insert(hwnd);
	else gPainted.erase(hwnd);
}

void publishOpacity(HWND hwnd, const DimLevel& level) {
	auto lock = std::lock_guard(gOpacityMutex);
	if (level.from == 1.0f && level.to == 1.0f) gOpacityShown.erase(hwnd);
	else gOpacityShown[hwnd] = level;
}
} // namespace

DimLevel DecorationManager::opacityOf(HWND hwnd) {
	auto lock = std::lock_guard(gOpacityMutex);
	const auto found = gOpacityShown.find(hwnd);
	return found == gOpacityShown.end() ? DimLevel {.from = 1.0f, .to = 1.0f, .kind = FadeKind::Switch} : found->second;
}

bool DecorationManager::painted(HWND hwnd) {
	auto lock = std::lock_guard(gOpacityMutex);
	return gPainted.contains(hwnd);
}

BYTE DecorationManager::copyAlpha(HWND hwnd) {
	if (!DecorationManager::painted(hwnd)) return layeredWindowAlpha(hwnd);
	return static_cast<BYTE>(std::clamp(qRound(DecorationManager::opacityOf(hwnd).now() * 255), 0, 255));
}

// Behind a tiled window there is only the wallpaper, or its blur. A floating one may have others behind.
bool DecorationManager::canPaint(TrackedWindow* window) {
	auto* tiling = TilingManager::active();
	return tiling != nullptr && InactiveDim::instance()->enabled() && tiling->isTiled(window) && !Scratchpad::holds(window)
	    && !window->fullscreen() && !window->minimized() && !window->isUwpFrame();
}

void DecorationManager::recheckPainted() {
	if (!this->running || this->tracker == nullptr) return;
	for (auto* window: this->tracker->windows()) {
		const auto state = this->applied.value(window->hwnd());
		if (!state.foreign && !state.denied && DecorationManager::canPaint(window) != state.painted) this->apply(window);
	}
}

void DecorationManager::fadePainted(HWND hwnd, float goal) {
	const auto level = DecorationManager::opacityOf(hwnd);
	if (level.to == goal) return;
	publishOpacity(hwnd, {.from = level.now(), .to = goal, .start = dimNowMs(), .kind = FadeKind::Switch});
	InactiveDim::instance()->refreshSoon();
}

void DecorationManager::fadeAlpha(HWND hwnd, Applied& state, BYTE alpha) {
	const auto goal = static_cast<float>(alpha) / 255;
	const auto existing = this->fades.constFind(hwnd);
	if (existing != this->fades.constEnd() && existing->to == goal) return;
	if (!state.opacity) {
		this->fades.remove(hwnd);
		if (alpha == 255 || elevated::setLayeredAlpha(hwnd, 255) == FALSE) return;
		state.opacity = true;
		state.alpha = 255;
	}
	if (existing == this->fades.constEnd() && state.alpha == alpha) return;
	const auto from = existing != this->fades.constEnd() ? existing->now() : static_cast<float>(state.alpha) / 255;
	const auto level = DimLevel {.from = from, .to = goal, .start = dimNowMs(), .kind = FadeKind::Switch};
	this->fades.insert(hwnd, level);
	publishOpacity(hwnd, level);
	if (!this->fadeTimer.isActive()) this->fadeTimer.start();
}

bool DecorationManager::fadesOpacity(HWND hwnd) const {
	if (!this->running || !this->opacityOverriding() || this->tracker == nullptr) return false;
	auto* window = this->tracker->windowFor(hwnd);
	if (window == nullptr || window->isUwpFrame() || window->fullscreen()) return false;
	const auto found = this->applied.constFind(hwnd);
	return found == this->applied.constEnd() || (!found->foreign && !found->denied);
}

void DecorationManager::fadeTo(HWND hwnd, const DimLevel& level) {
	const auto found = this->applied.constFind(hwnd);
	if (found != this->applied.constEnd() && found->painted) {
		publishOpacity(hwnd, level);
		InactiveDim::instance()->refreshSoon();
		return;
	}
	if (found == this->applied.constEnd() || !found->addedLayered || !found->opacity || !this->fadesOpacity(hwnd)) return;
	this->fades.insert(hwnd, level);
	publishOpacity(hwnd, level);
	if (!this->fadeTimer.isActive()) this->fadeTimer.start();
}

void DecorationManager::stepFades() {
	for (auto it = this->fades.begin(); it != this->fades.end();) {
		auto* hwnd = it.key();
		auto state = this->applied.find(hwnd);
		if (state == this->applied.end() || IsWindow(hwnd) == FALSE || !state->addedLayered) {
			it = this->fades.erase(it);
			continue;
		}
		const auto alpha = static_cast<BYTE>(std::clamp(qRound(it->now() * 255), 26, 255));
		if (elevated::setLayeredAlpha(hwnd, alpha)) {
			state->alpha = alpha;
			state->opacity = true;
		}
		if (it->finished()) {
			const auto settled = static_cast<float>(alpha) / 255;
			publishOpacity(hwnd, DimLevel {.from = settled, .to = settled, .kind = FadeKind::Switch});
			if (alpha == 255) DecorationManager::restoreOpacity(hwnd, *state);
			it = this->fades.erase(it);
		} else {
			++it;
		}
	}
	if (this->fades.isEmpty()) this->fadeTimer.stop();
}

BYTE DecorationManager::alphaFor(bool active) const {
	auto opacity = active ? this->mActiveOpacity : this->mInactiveOpacity;
	return static_cast<BYTE>(qRound(qBound(0.1, opacity, 1.0) * 255));
}

BYTE DecorationManager::alphaFor(TrackedWindow* window, bool active) const {
	if (hyprRuleEnabled(LuaConfig::instance()->ruleEffectFor(window, QStringLiteral("opaque")))) return 255;
	const auto global = static_cast<float>(active ? this->mActiveOpacity : this->mInactiveOpacity);
	const auto rule = parseOpacityRule(LuaConfig::instance()->ruleEffectFor(window, QStringLiteral("opacity")));
	const auto opacity = rule.has_value() ? (active ? rule->active : rule->inactive).applied(global) : global;
	return static_cast<BYTE>(qRound(qBound(0.1, static_cast<double>(opacity), 1.0) * 255));
}

void DecorationManager::update() {
	this->publishCornerRadius();
	auto supported = DecorationManager::supported();
	auto borders = supported && this->borderMode() != BorderMode::System;
	auto corners = supported && this->cornerPreference() != DWMWCP_DEFAULT;

	auto opacity = this->opacityOverriding();
	auto titles = !this->mTitleBars;

	if (borders) gBordersOverridden.store(true);
	if (titles) gTitlesOverridden.store(true);
	if (corners) gCornersOverridden.store(true);
	if (opacity) gOpacityOverridden.store(true);

	if (this->overriding()) {
		if (!this->running) this->start();
		this->applyAll();
	} else if (this->running) {
		this->applyAll();
		this->stop();
	}

	gBordersOverridden.store(borders);
	gCornersOverridden.store(corners);
	gOpacityOverridden.store(opacity);
	gTitlesOverridden.store(titles);
}

void DecorationManager::start() {
	this->tracker = WindowTracker::instance();
	this->running = true;

	auto& c = this->connections;
	c.append(QObject::connect(this->tracker, &WindowTracker::windowAdded, this, [this](TrackedWindow* window) {
		this->watch(window);
		this->apply(window);
	}));
	c.append(
	    QObject::connect(this->tracker, &WindowTracker::windowRemoved, this, &DecorationManager::forget)
	);
	c.append(QObject::connect(
	    this->tracker,
	    &WindowTracker::activeWindowChanged,
	    this,
	    &DecorationManager::onActiveWindowChanged
	));

	const auto recheck = [this] { this->recheckPainted(); };
	c.append(QObject::connect(this->tracker, &WindowTracker::flushed, this, recheck));
	c.append(QObject::connect(InactiveDim::instance(), &InactiveDim::enabledChanged, this, recheck));
	c.append(QObject::connect(Scratchpad::instance(), &Scratchpad::membershipChanged, this, recheck));
	if (auto* tiling = TilingManager::instance()) c.append(QObject::connect(tiling, &TilingManager::layoutChanged, this, recheck));

	auto* active = this->tracker->activeWindow();
	this->lastActive = active == nullptr ? nullptr : active->hwnd();
}

void DecorationManager::stop() {
	for (const auto& connection: this->connections) QObject::disconnect(connection);
	this->connections.clear();
	for (const auto& list: std::as_const(this->watched)) {
		for (const auto& connection: list) QObject::disconnect(connection);
	}
	this->watched.clear();
	this->restoreAll();
	this->lastActive = nullptr;
	this->running = false;
}

void DecorationManager::applyAll() {
	if (this->tracker == nullptr) return;

	QSet<HWND> tracked;
	for (auto* window: this->tracker->windows()) {
		tracked.insert(window->hwnd());
		if (this->running) this->watch(window);
		this->apply(window);
	}

	for (auto iter = this->applied.begin(); iter != this->applied.end();) {
		if (tracked.contains(iter.key())) {
			++iter;
			continue;
		}

		this->restore(iter.key(), iter.value());
		iter = this->applied.erase(iter);
	}
}

void DecorationManager::apply(TrackedWindow* window) {
	if (window == nullptr || this->tracker == nullptr) return;

	auto* hwnd = window->hwnd();
	if ((isOwnProcessWindow(hwnd) && !isShellAppWindow(hwnd)) || !reachable(hwnd)) return;

	auto state = this->applied.value(hwnd);
	auto tinyRoundedTile = GetPropW(hwnd, L"QuickshellTilingTinyRounded") != nullptr;

	auto supported = DecorationManager::supported();
	auto active = window == this->tracker->activeWindow();
	auto mode = supported ? this->borderMode() : BorderMode::System;
	auto color = active ? this->mActiveColor : this->mInactiveColor;
	if (mode == BorderMode::Colors && !color.isValid()) mode = BorderMode::System;
	auto covering = supported && window->fullscreen();
	if (covering) mode = BorderMode::None;

	auto preference = supported ? this->cornerPreference() : DWORD(DWMWCP_DEFAULT);
	if (covering) preference = DWMWCP_DONOTROUND;
	if (!tinyRoundedTile && preference != DWMWCP_DEFAULT) {
		if (this->mRefreshCorners && state.corner && setCorner(hwnd, DWMWCP_DONOTROUND)) {
			state.corner = false;
			state.border = false;
		}
		if ((!state.corner || state.preference != preference) && setCorner(hwnd, preference)) {
			state.corner = true;
			state.preference = preference;
		}
	} else if (!tinyRoundedTile && state.corner) {
		setCorner(hwnd, DWMWCP_DEFAULT);
		state.corner = false;
	}

	if (!tinyRoundedTile && mode != BorderMode::System) {
		auto value = mode == BorderMode::None ? DWMWA_COLOR_NONE : colorRef(color);
		if (setBorder(hwnd, value)) {
			state.border = true;
			state.color = value;
		}
	} else if (!tinyRoundedTile && state.border) {
		setBorder(hwnd, DWMWA_COLOR_DEFAULT);
		state.border = false;
	}

	if (state.addedLayered && !layered(hwnd)) {
		state.addedLayered = false;
		state.opacity = false;
		state.alpha = 255;
	} else if (state.opacity && !DecorationManager::ownsAlpha(hwnd, state)) {
		state.addedLayered = false;
		state.opacity = false;
		state.alpha = 255;
		state.foreign = !plainLayered(hwnd) || ++state.lost > MAX_ALPHA_LOSSES;
		this->fades.remove(hwnd);
		qCInfo(logDecorations) << "Window" << hwnd << window->linuxClass() << "took its opacity back, times" << state.lost
		                       << "left to it" << state.foreign;
	}

	auto alpha = this->alphaFor(window, active);
	auto fullscreen = window->fullscreen() || (coversMonitor(hwnd) && !IsZoomed(hwnd));
	// A minimized window may come back fullscreen (games minimize on focus loss): never leave it layered,
	// or Windows composes it instead of letting it flip, and every animation stutters while it runs.
	auto eligible = !state.foreign && !state.denied && !window->isUwpFrame() && !fullscreen && !window->minimized();
	const auto paint = eligible && DecorationManager::canPaint(window);
	// What it looks like now, for whichever of the two ways takes over.
	const auto shown = DecorationManager::opacityOf(hwnd);
	const auto wasPainted = state.painted;
	if (wasPainted && !paint) {
		state.painted = false;
		notePainted(hwnd, false);
		publishOpacity(hwnd, DimLevel {.from = 1.0f, .to = 1.0f, .kind = FadeKind::Switch});
		InactiveDim::instance()->refreshSoon();
	}
	if (paint) {
		if (state.opacity || state.addedLayered) {
			this->fades.remove(hwnd);
			DecorationManager::restoreOpacity(hwnd, state);
			publishOpacity(hwnd, shown);
		}
		state.painted = true;
		notePainted(hwnd, true);
		DecorationManager::fadePainted(hwnd, static_cast<float>(alpha) / 255);
	} else if (alpha != 255 && eligible) {
		if (!state.addedLayered) {
			if (layered(hwnd) && GetPropW(hwnd, LAYERED_MARK) != nullptr) {
				state.addedLayered = true;
			} else if (layered(hwnd) && !plainLayered(hwnd)) {
				state.foreign = true;
				qCInfo(logDecorations) << "Window" << hwnd << window->linuxClass() << "has an opacity of its own; left to it";
			} else {
				state.addedLayered = elevated::addLayered(hwnd);
				state.denied = !state.addedLayered;
				if (state.denied) qCInfo(logDecorations) << "Window" << hwnd << window->linuxClass() << "refused its opacity";
			}
		}
		if (wasPainted && state.addedLayered) {
			const auto carried = static_cast<BYTE>(std::clamp(qRound(shown.now() * 255), 26, 255));
			if (elevated::setLayeredAlpha(hwnd, carried)) {
				state.alpha = carried;
				state.opacity = true;
			}
		}
		if (state.addedLayered) this->fadeAlpha(hwnd, state, alpha);
	} else if (eligible && alpha == 255 && state.opacity && state.addedLayered && state.alpha != 255) {
		this->fadeAlpha(hwnd, state, alpha);
	} else if (state.opacity || state.addedLayered) {
		this->fades.remove(hwnd);
		DecorationManager::restoreOpacity(hwnd, state);
	} else if (!state.foreign && layered(hwnd) && GetPropW(hwnd, LAYERED_MARK) != nullptr) {
		state.addedLayered = true;
		DecorationManager::restoreOpacity(hwnd, state);
	}

	auto untitled = !this->mTitleBars && !window->isUwpFrame();
	if (untitled && (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION) == WS_CAPTION) {
		stripTitle(hwnd);
		state.title = GetPropW(hwnd, NO_TITLE_PROP) != nullptr;
	} else if (untitled && !state.title && GetPropW(hwnd, NO_TITLE_PROP) != nullptr) {
		state.title = true;
	} else if (!untitled && state.title) {
		giveTitleBack(hwnd);
		state.title = false;
	}

	if (state.border || state.corner || state.opacity || state.addedLayered || state.foreign || state.denied
	    || state.title || state.painted)
	{
		this->applied.insert(hwnd, state);
		if (state.border || state.corner || state.title) rememberForCrash(hwnd);
		if (state.addedLayered) rememberIn(gLayeredSlots, hwnd);
		else forgetIn(gLayeredSlots, hwnd);
	} else {
		this->applied.remove(hwnd);
		forgetForCrash(hwnd);
	}
}

void DecorationManager::forget(TrackedWindow* window) {
	if (window == nullptr) return;

	auto* hwnd = window->hwnd();
	if (hwnd == this->lastActive) this->lastActive = nullptr;
	notePainted(hwnd, false);
	for (const auto& connection: this->watched.take(window)) QObject::disconnect(connection);

	auto iter = this->applied.find(hwnd);
	if (iter == this->applied.end()) return;

	this->restore(hwnd, iter.value());
	this->applied.erase(iter);
}

void DecorationManager::restoreAll() {
	for (auto iter = this->applied.cbegin(); iter != this->applied.cend(); ++iter) {
		this->restore(iter.key(), iter.value());
	}

	this->applied.clear();
}

void DecorationManager::watch(TrackedWindow* window) {
	if (window == nullptr || this->watched.contains(window)) return;

	auto reapply = [this, window]() {
		if (this->running && (this->opacityOverriding() || !this->mTitleBars)) this->apply(window);
	};
	this->watched.insert(
	    window,
	    {QObject::connect(window, &TrackedWindow::rectChanged, this, reapply),
	     QObject::connect(window, &TrackedWindow::fullscreenChanged, this, [this, window]() {
		     if (this->running) this->apply(window);
	     })}
	);
}

void DecorationManager::restore(HWND hwnd, const Applied& state) {
	if (!IsWindow(hwnd)) {
		forgetForCrash(hwnd);
		return;
	}

	if (IsHungAppWindow(hwnd)) {
		this->pendingRestore.insert(hwnd, state);
		if (!this->pendingTimer->isActive()) this->pendingTimer->start();
		return;
	}

	if (state.border) setBorder(hwnd, DWMWA_COLOR_DEFAULT);
	if (state.corner) setCorner(hwnd, DWMWCP_DEFAULT);
	if (state.title) giveTitleBack(hwnd);

	auto copy = state;
	DecorationManager::restoreOpacity(hwnd, copy);
	forgetForCrash(hwnd);
}

void DecorationManager::retryPending() {
	for (auto iter = this->pendingRestore.begin(); iter != this->pendingRestore.end();) {
		auto* hwnd = iter.key();
		if (!IsWindow(hwnd)) {
			forgetForCrash(hwnd);
			iter = this->pendingRestore.erase(iter);
			continue;
		}
		if (IsHungAppWindow(hwnd)) {
			++iter;
			continue;
		}

		auto state = iter.value();
		iter = this->pendingRestore.erase(iter);
		this->restore(hwnd, state);
	}

	if (this->pendingRestore.isEmpty()) this->pendingTimer->stop();
}

bool DecorationManager::ownsAlpha(HWND hwnd, const Applied& state) {
	if (!layered(hwnd)) return false;

	COLORREF key = 0;
	BYTE alpha = 0;
	DWORD flags = 0;
	if (!GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags)) return false;
	return flags == LWA_ALPHA && alpha == state.alpha;
}

void DecorationManager::restoreOpacity(HWND hwnd, Applied& state) {
	if (state.addedLayered && reachable(hwnd) && (!state.opacity || DecorationManager::ownsAlpha(hwnd, state))) {
		elevated::restoreLayered(hwnd);
	} else if (state.addedLayered && IsWindow(hwnd) && !elevated::needsHelper(hwnd)) {
		RemovePropW(hwnd, LAYERED_MARK);
	}

	forgetIn(gLayeredSlots, hwnd);
	state.opacity = false;
	state.addedLayered = false;
	state.alpha = 255;
	notePainted(hwnd, false);
	publishOpacity(hwnd, DimLevel {.from = 1.0f, .to = 1.0f, .kind = FadeKind::Switch});
}

void DecorationManager::onActiveWindowChanged() {
	auto* active = this->tracker->activeWindow();
	auto* hwnd = active == nullptr ? nullptr : active->hwnd();
	if (hwnd == this->lastActive) return;

	if (auto* previous = this->tracker->windowFor(this->lastActive)) this->apply(previous);
	this->lastActive = hwnd;
	if (active != nullptr) this->apply(active);
}

} // namespace qs::windows
