#include "state_link.hpp"

#include <algorithm>
#include <utility>

#include <qhash.h>

#include <qcborarray.h>
#include <qcbormap.h>
#include <qcborvalue.h>
#include <qguiapplication.h>
#include <qobject.h>
#include <qrect.h>
#include <qscreen.h>
#include <qstring.h>
#include <qtimer.h>

#include "dispatcher.hpp"
#include "hypr_options.hpp"
#include "key_binds.hpp"
#include "lua_config.hpp"
#include "mouse_hook.hpp"
#include "panel_stack.hpp"
#include "scratchpad.hpp"
#include "shell_bridge.hpp"
#include "super_drag.hpp"
#include "touchpad_driver.hpp"
#include "tiling.hpp"
#include "virtual_desktops.hpp"
#include "window_decorations.hpp"
#include "util.hpp"
#include "window_tracker.hpp"
#include "output_names.hpp"
#include "focus_shadow.hpp"
#include "hypr_blur.hpp"
#include "blur_layer.hpp"
#include "blurred_wallpaper.hpp"
#include "panel_behind.hpp"
#include "hypr_window_rules.hpp"

namespace qs::windows {

namespace {

QCborValue rectValue(const QRect& rect) {
	if (rect.isEmpty()) return QCborValue();
	return QCborArray {rect.x(), rect.y(), rect.width(), rect.height()};
}

QRect rectFrom(const QCborValue& value) {
	const auto array = value.toArray();
	if (array.size() != 4) return {};
	return {
	    static_cast<int>(array[0].toInteger()),
	    static_cast<int>(array[1].toInteger()),
	    static_cast<int>(array[2].toInteger()),
	    static_cast<int>(array[3].toInteger()),
	};
}

HWND hwndFrom(const QCborMap& command) {
	return reinterpret_cast<HWND>(static_cast<quintptr>(command.value(QStringLiteral("h")).toInteger())); // NOLINT
}

QString screenName(QScreen* screen) { return screen == nullptr ? QString() : screen->name(); }

QScreen* screenNamed(const QString& name) {
	if (name.isEmpty()) return nullptr;
	return riceport::outputs::screenNamed(name);
}

PanelStack::Panel panelFrom(const QCborMap& command) {
	return {
	    .id = command.value(QStringLiteral("id")).toInteger(),
	    .hwnd = reinterpret_cast<HWND>(static_cast<quintptr>(command.value(QStringLiteral("h")).toInteger())), // NOLINT
	    .layer = static_cast<PanelStack::Layer>(command.value(QStringLiteral("layer")).toInteger()),
	    .embedded = command.value(QStringLiteral("emb")).toBool(),
	};
}

qint64 addressOf(const TrackedWindow* window) {
	return window == nullptr ? 0 : static_cast<qint64>(window->address());
}

QCborMap tilingFields(TrackedWindow* window) {
	auto* tiling = TilingManager::active();
	auto tiled = tiling == nullptr ? -1 : (tiling->isTiled(window) ? 1 : 0);
	auto overview = tiling == nullptr ? QRect() : tiling->overviewTileRect(window);
	return {{QStringLiteral("tiled"), tiled}, {QStringLiteral("ov"), rectValue(overview)}};
}

} // namespace

void StateLink::restoreForCrash() {
	DecorationManager::restoreForCrash();
	TilingManager::restoreForCrash();
	Scratchpad::restoreForCrash();
}

StateLink* StateLink::instance() {
	static auto* link = new StateLink(); // NOLINT
	return link;
}

void StateLink::send(const QCborMap& message) const {
	if (this->sink) this->sink(message);
}

void StateLink::sendSet(TrackedWindow* window, const QCborMap& fields) const {
	auto message = fields;
	message.insert(QStringLiteral("t"), QStringLiteral("set"));
	message.insert(QStringLiteral("w"), addressOf(window));
	this->send(message);
}

void StateLink::refreshTiling(TrackedWindow* window) {
	auto fields = tilingFields(window);
	auto& sent = this->tilingSent[window];
	if (sent == fields) return;
	sent = fields;
	this->sendSet(window, fields);
}

void StateLink::refreshBlur(TrackedWindow* window) {
	auto blur = HyprBlur::behind(window);
	auto& sent = this->blurSent[window];
	if (sent == blur) return;
	sent = blur;
	this->sendSet(window, {{QStringLiteral("blur"), blur}});
}

void StateLink::refreshAllTiling() {
	for (auto* window: WindowTracker::instance()->windows()) this->refreshTiling(window);
}

void StateLink::refreshSpecial() {
	auto* scratchpad = Scratchpad::instance();
	for (auto* window: WindowTracker::instance()->windows()) {
		auto special = scratchpad->contains(window);
		auto& sent = this->specialSent[window];
		if (sent == special) continue;
		sent = special;
		this->sendSet(window, {{QStringLiteral("special"), special}});
	}
}

void StateLink::sendSliding(bool sliding) {
	if (sliding == this->slidingSent) return;
	this->slidingSent = sliding;
	this->send({{QStringLiteral("t"), QStringLiteral("sliding")}, {QStringLiteral("on"), sliding}});
}

void StateLink::sendShown() {
	auto shown = VirtualDesktops::instance()->shownIndex();
	if (shown == this->shownSent) return;
	this->shownSent = shown;
	this->send({{QStringLiteral("t"), QStringLiteral("shown")}, {QStringLiteral("i"), shown}});
}

void StateLink::sendDesktops() {
	static const GUID null {};
	auto* desktops = VirtualDesktops::instance();
	QCborArray list;
	for (const auto& desktop: desktops->desktops()) {
		const auto id = IsEqualGUID(desktop.id, null) ? QString() : VirtualDesktops::guidToString(desktop.id);
		list.append(QCborArray {id, desktop.name});
	}
	this->send({
	    {QStringLiteral("t"), QStringLiteral("desktops")},
	    {QStringLiteral("list"), list},
	    {QStringLiteral("cur"), desktops->currentIndex()},
	    {QStringLiteral("acc"), desktops->accessorLoaded()},
	});
}

void StateLink::sendBinds() {
	auto* lua = LuaConfig::instance();
	QCborArray list;
	for (const auto& bind: lua->binds()) {
		list.append(QCborMap {
		    {QStringLiteral("keys"), bind.keys},
		    {QStringLiteral("desc"), bind.description},
		    {QStringLiteral("submap"), bind.submap},
		    {QStringLiteral("handler"), bind.handler},
		    {QStringLiteral("disp"), bind.dispatcher},
		    {QStringLiteral("arg"), bind.argument},
		    {QStringLiteral("fn"), bind.function},
		    {QStringLiteral("release"), bind.release},
		    {QStringLiteral("repeat"), bind.repeating},
		    {QStringLiteral("mouse"), bind.mouse},
		});
	}
	this->send({
	    {QStringLiteral("t"), QStringLiteral("binds")},
	    {QStringLiteral("loaded"), lua->loaded()},
	    {QStringLiteral("owner"), KeyBinds::instance()->owning() ? QStringLiteral("wm") : QStringLiteral("shell")},
	    {QStringLiteral("path"), LuaConfig::configPath()},
	    {QStringLiteral("list"), list},
	});
}

void StateLink::sendLayerRules(bool always) {
	const auto pairs = [](const QList<std::pair<QString, QString>>& list) {
		QCborArray array;
		for (const auto& [key, value]: list) array.append(QCborArray {key, value});
		return array;
	};
	QCborArray list;
	auto blurs = false;
	for (const auto& rule: LuaConfig::instance()->layerRules()) {
		list.append(QCborMap {{QStringLiteral("match"), pairs(rule.match)}, {QStringLiteral("fx"), pairs(rule.effects)}});
		for (const auto& [key, value]: rule.effects)
			if (key == QStringLiteral("blur") && hyprRuleEnabled(value)) blurs = true;
	}
	BlurLayer::instance()->setWallpaperWanted(blurs);
	const QCborMap message {{QStringLiteral("t"), QStringLiteral("layerRules")}, {QStringLiteral("list"), list}};
	if (!always && message == this->layerRulesSent) return;
	this->layerRulesSent = message;
	this->send(message);
}

void StateLink::sendWallpaperBlur(bool always) {
	QCborArray list;
	// What lies behind the panels, where it is made; the blurred wallpaper elsewhere.
	const auto behind = PanelBehind::instance()->shared();
	for (const auto& picture: behind) {
		list.append(QCborMap {
		    {QStringLiteral("mon"), rectValue(picture.monitor)},
		    {QStringLiteral("h"), static_cast<qint64>(picture.handle)},
		    {QStringLiteral("n"), static_cast<qint64>(picture.painted)},
		});
	}
	for (const auto& picture: BlurredWallpaper::shared()) {
		if (std::ranges::any_of(behind, [&picture](const auto& made) { return made.monitor == picture.monitor; })) continue;
		list.append(QCborMap {
		    {QStringLiteral("mon"), rectValue(picture.monitor)},
		    {QStringLiteral("h"), static_cast<qint64>(picture.handle)},
		    {QStringLiteral("n"), static_cast<qint64>(picture.painted)},
		});
	}
	const QCborMap message {{QStringLiteral("t"), QStringLiteral("wallBlur")}, {QStringLiteral("list"), list}};
	if (!always && message == this->wallpaperBlurSent) return;
	this->wallpaperBlurSent = message;
	this->send(message);
}

void StateLink::loadHyprlandConfig() {
	if (this->hyprlandConfig) {
		this->sendBinds();
		return;
	}
	this->hyprlandConfig = true;
	auto* lua = LuaConfig::instance();
	lua->setBindsChangedCallback([this] {
		KeyBinds::instance()->load();
		this->sendBinds();
	});
	lua->setSubmapHandler([lua](const QString& name) {
		auto* binds = KeyBinds::instance();
		if (!binds->owning()) return false;
		const auto submap = name.trimmed() == QStringLiteral("reset") ? QString() : name.trimmed();
		if (submap == lua->activeSubmap()) return true;
		lua->setActiveSubmap(submap);
		SuperDragManager::setSuspended(!submap.isEmpty());
		binds->load();
		if (auto* bridge = ShellBridge::instance()) bridge->publishEvent("submap", submap.toUtf8());
		return true;
	});
	lua->setLayerRulesChangedCallback([this] { this->sendLayerRules(false); });
	if (lua->load()) {
		KeyBinds::instance()->load();
		QTimer::singleShot(0, this, [lua] { lua->start(); });
	}
	this->sendBinds();
}

void StateLink::publishSetting(const QString& key, bool changed) const {
	auto found = this->settings.find(key);
	if (found == this->settings.end()) return;
	this->send({
	    {QStringLiteral("t"), QStringLiteral("setting")},
	    {QStringLiteral("k"), key},
	    {QStringLiteral("v"), QCborValue::fromVariant(found->get())},
	    {QStringLiteral("changed"), changed},
	});
}

void StateLink::watchSettings(const QString& group) {
	if (this->settingGroups.contains(group)) {
		for (auto it = this->settings.begin(); it != this->settings.end(); ++it) {
			if (it.key().startsWith(group + '.')) this->publishSetting(it.key(), false);
		}
		return;
	}
	this->settingGroups.insert(group);

	const auto entries = settingEntries(group);
	for (const auto& entry: entries) {
		this->settings.insert(entry.key, entry);
		if (entry.watch) {
			entry.watch(this, [this, key = entry.key]() { this->publishSetting(key, true); });
		}
	}

	for (const auto& entry: entries) this->publishSetting(entry.key, false);
}

void StateLink::sendAdd(TrackedWindow* window) {
	auto special = Scratchpad::instance()->contains(window);
	auto tiling = tilingFields(window);
	this->specialSent.insert(window, special);
	this->tilingSent.insert(window, tiling);
	auto blur = HyprBlur::behind(window);
	this->blurSent.insert(window, blur);

	QCborMap message {
	    {QStringLiteral("t"), QStringLiteral("add")},
	    {QStringLiteral("w"), addressOf(window)},
	    {QStringLiteral("title"), window->title()},
	    {QStringLiteral("app"), window->appId()},
	    {QStringLiteral("exe"), window->exePath()},
	    {QStringLiteral("pid"), window->pid()},
	    {QStringLiteral("screen"), screenName(window->screen())},
	    {QStringLiteral("rect"), QCborArray {window->rect().x(), window->rect().y(), window->rect().width(), window->rect().height()}},
	    {QStringLiteral("min"), window->minimized()},
	    {QStringLiteral("max"), window->maximized()},
	    {QStringLiteral("fs"), window->fullscreen()},
	    {QStringLiteral("act"), window->activated()},
	    {QStringLiteral("desk"), window->desktop()},
	    {QStringLiteral("special"), special},
	    {QStringLiteral("blur"), blur},
	};
	for (const auto& [key, value]: tiling) message.insert(key, value);
	this->send(message);
}

void StateLink::watch(TrackedWindow* window) {
	auto property = [this, window](const QString& key, auto value, bool tiling) {
		return [this, window, key, value, tiling]() {
			QCborMap fields;
			if (tiling) {
				auto refreshed = tilingFields(window);
				auto& sent = this->tilingSent[window];
				if (sent != refreshed) {
					sent = refreshed;
					for (const auto& [k, v]: refreshed) fields.insert(k, v);
				}
			}
			fields.insert(key, value(window));
			this->sendSet(window, fields);
		};
	};

	auto rect = [](TrackedWindow* w) {
		auto r = w->rect();
		return QCborValue(QCborArray {r.x(), r.y(), r.width(), r.height()});
	};

	QObject::connect(window, &TrackedWindow::fullscreenChanged, this, [] {
		auto* tracker = WindowTracker::instance();
		const auto windows = tracker->windows();
		PanelStack::instance()->setTrackedFullscreen(std::ranges::any_of(windows, [](TrackedWindow* w) { return w->fullscreen(); }));
	});

	// clang-format off
	QObject::connect(window, &TrackedWindow::titleChanged, this, property(QStringLiteral("title"), [](TrackedWindow* w) { return QCborValue(w->title()); }, false));
	QObject::connect(window, &TrackedWindow::titleChanged, this, [this, window] { this->refreshBlur(window); });
	QObject::connect(window, &TrackedWindow::appIdChanged, this, property(QStringLiteral("app"), [](TrackedWindow* w) { return QCborValue(w->appId()); }, false));
	QObject::connect(window, &TrackedWindow::exePathChanged, this, property(QStringLiteral("exe"), [](TrackedWindow* w) { return QCborValue(w->exePath()); }, false));
	QObject::connect(window, &TrackedWindow::pidChanged, this, property(QStringLiteral("pid"), [](TrackedWindow* w) { return QCborValue(w->pid()); }, false));
	QObject::connect(window, &TrackedWindow::screenChanged, this, property(QStringLiteral("screen"), [](TrackedWindow* w) { return QCborValue(screenName(w->screen())); }, true));
	QObject::connect(window, &TrackedWindow::rectChanged, this, property(QStringLiteral("rect"), rect, true));
	QObject::connect(window, &TrackedWindow::minimizedChanged, this, property(QStringLiteral("min"), [](TrackedWindow* w) { return QCborValue(w->minimized()); }, true));
	QObject::connect(window, &TrackedWindow::maximizedChanged, this, property(QStringLiteral("max"), [](TrackedWindow* w) { return QCborValue(w->maximized()); }, true));
	QObject::connect(window, &TrackedWindow::fullscreenChanged, this, property(QStringLiteral("fs"), [](TrackedWindow* w) { return QCborValue(w->fullscreen()); }, true));
	QObject::connect(window, &TrackedWindow::activatedChanged, this, property(QStringLiteral("act"), [](TrackedWindow* w) { return QCborValue(w->activated()); }, false));
	QObject::connect(window, &TrackedWindow::desktopChanged, this, property(QStringLiteral("desk"), [](TrackedWindow* w) { return QCborValue(w->desktop()); }, true));
	// clang-format on
}

void StateLink::attach(Sink sink) {
	auto first = !this->sink;
	addCrashRestorer(&StateLink::restoreForCrash);
	this->sink = std::move(sink);
	auto* tracker = WindowTracker::instance();
	auto* desktops = VirtualDesktops::instance();
	auto* scratchpad = Scratchpad::instance();
	auto* tiling = TilingManager::instance();

	if (first) {
		FocusShadow::instance()->start();
		QObject::connect(HyprBlur::instance(), &HyprBlur::changed, this, [this, tracker] {
			for (auto* window: tracker->windows()) this->refreshBlur(window);
		});
		QObject::connect(tracker, &WindowTracker::windowAdded, this, [this](TrackedWindow* window) {
			this->watch(window);
			this->sendAdd(window);
		});
		QObject::connect(tracker, &WindowTracker::windowRemoved, this, [this](TrackedWindow* window) {
			this->tilingSent.remove(window);
			this->specialSent.remove(window);
			this->blurSent.remove(window);
			QObject::disconnect(window, nullptr, this, nullptr);
			this->send({{QStringLiteral("t"), QStringLiteral("remove")}, {QStringLiteral("w"), addressOf(window)}});
		});
		QObject::connect(tracker, &WindowTracker::activeWindowChanged, this, [this, tracker]() {
			this->send({{QStringLiteral("t"), QStringLiteral("active")}, {QStringLiteral("w"), addressOf(tracker->activeWindow())}});
		});
		QObject::connect(tracker, &WindowTracker::flushed, this, [this]() {
			this->send({{QStringLiteral("t"), QStringLiteral("flushed")}});
		});
		QObject::connect(tracker, &WindowTracker::moveSizeStarted, this, [this](TrackedWindow* window) {
			this->send({{QStringLiteral("t"), QStringLiteral("moveSizeStarted")}, {QStringLiteral("w"), addressOf(window)}});
		});
		QObject::connect(tracker, &WindowTracker::moveSizeEnded, this, [this](TrackedWindow* window) {
			this->send({{QStringLiteral("t"), QStringLiteral("moveSizeEnded")}, {QStringLiteral("w"), addressOf(window)}});
		});
		QObject::connect(tracker, &WindowTracker::foregroundChanged, this, [this](HWND hwnd, quint32 time) {
			this->send({
			    {QStringLiteral("t"), QStringLiteral("foreground")},
			    {QStringLiteral("h"), static_cast<qint64>(reinterpret_cast<quintptr>(hwnd))},
			    {QStringLiteral("time"), static_cast<qint64>(time)},
			});
		});

		QObject::connect(desktops, &VirtualDesktops::desktopsChanged, this, &StateLink::sendDesktops);
		QObject::connect(desktops, &VirtualDesktops::currentChanged, this, &StateLink::sendDesktops);
		QObject::connect(desktops, &VirtualDesktops::accessorReady, this, &StateLink::sendDesktops);
		QObject::connect(desktops, &VirtualDesktops::currentChanged, this, &StateLink::sendShown);
		QObject::connect(desktops, &VirtualDesktops::shownChanged, this, &StateLink::sendShown);

		QObject::connect(scratchpad, &Scratchpad::shownChanged, this, [this, scratchpad]() {
			this->send({
			    {QStringLiteral("t"), QStringLiteral("special")},
			    {QStringLiteral("shown"), scratchpad->shown()},
			    {QStringLiteral("mon"), static_cast<qint64>(reinterpret_cast<quintptr>(scratchpad->monitor()))},
			});
		});
		QObject::connect(scratchpad, &Scratchpad::membershipChanged, this, [this]() {
			this->refreshSpecial();
			this->send({{QStringLiteral("t"), QStringLiteral("members")}});
		});

		QObject::connect(tiling, &TilingManager::windowTilingChanged, this, [this](TrackedWindow* window) {
			this->refreshTiling(window);
			this->send({{QStringLiteral("t"), QStringLiteral("tiling")}, {QStringLiteral("w"), addressOf(window)}});
		});
		QObject::connect(tiling, &TilingManager::layoutApplied, this, [this]() {
			this->refreshAllTiling();
			this->send({{QStringLiteral("t"), QStringLiteral("layout")}});
		});
		QObject::connect(tiling, &TilingManager::enabledChanged, this, &StateLink::refreshAllTiling);

		for (auto* window: tracker->windows()) this->watch(window);

		PanelStack::instance()->setLayerRequest([this](qint64 id) {
			this->send({{QStringLiteral("t"), QStringLiteral("panelLayer")}, {QStringLiteral("id"), id}});
		});
		BlurredWallpaper::setPublished([this] { this->sendWallpaperBlur(false); });
		PanelBehind::instance()->setPublished([this] { this->sendWallpaperBlur(false); });
	}

	this->sendDesktops();
	if (this->hyprlandConfig) {
		this->sendBinds();
		this->sendLayerRules(true);
	}
	this->sendWallpaperBlur(true);
	this->shownSent = -2;
	this->sendShown();
	this->send({
	    {QStringLiteral("t"), QStringLiteral("special")},
	    {QStringLiteral("shown"), scratchpad->shown()},
	    {QStringLiteral("mon"), static_cast<qint64>(reinterpret_cast<quintptr>(scratchpad->monitor()))},
	    {QStringLiteral("initial"), true},
	});
	for (auto* window: tracker->windows()) this->sendAdd(window);
	this->send({{QStringLiteral("t"), QStringLiteral("active")}, {QStringLiteral("w"), addressOf(tracker->activeWindow())}});
	this->send({{QStringLiteral("t"), QStringLiteral("ready")}});
}

QByteArray StateLink::query(const QCborMap& command) {
	const auto type = command.value(QStringLiteral("t")).toString();
	const auto name = command.value(QStringLiteral("name")).toString();
	if (type == QStringLiteral("getoption")) {
		return hypr::getOption(name, command.value(QStringLiteral("json")).toBool());
	}
	if (type == QStringLiteral("keyword")) {
		return hypr::keyword(name, command.value(QStringLiteral("value")).toString());
	}
	if (type == QStringLiteral("reload")) {
		LuaConfig::instance()->reload();
		return QByteArrayLiteral("ok");
	}
	const auto hwnd = reinterpret_cast<HWND>(static_cast<quintptr>(command.value(QStringLiteral("h")).toInteger())); // NOLINT
	const auto answer = [](bool value) { return value ? QByteArrayLiteral("1") : QByteArrayLiteral("0"); };
	if (type == QStringLiteral("deskOnCurrent")) return answer(VirtualDesktops::instance()->isWindowOnCurrent(hwnd));
	if (type == QStringLiteral("deskPinned")) return answer(VirtualDesktops::instance()->isWindowPinned(hwnd));
	if (type == QStringLiteral("deskPin")) {
		return answer(VirtualDesktops::instance()->pinWindow(hwnd, command.value(QStringLiteral("v")).toBool()));
	}
	return "unknown request";
}

void StateLink::handle(const QCborMap& command) {
	auto type = command.value(QStringLiteral("t")).toString();

	if (type == QStringLiteral("win")) {
		auto address = static_cast<quintptr>(command.value(QStringLiteral("w")).toInteger());
		auto* window = WindowTracker::instance()->windowFor(reinterpret_cast<HWND>(address)); // NOLINT
		if (window == nullptr) return;

		auto op = command.value(QStringLiteral("op")).toString();
		auto value = command.value(QStringLiteral("v"));
		if (op == QStringLiteral("activate")) window->activate(value.toBool(true));
		else if (op == QStringLiteral("close")) window->close();
		else if (op == QStringLiteral("minimize")) window->setMinimized(value.toBool());
		else if (op == QStringLiteral("maximize")) window->setMaximized(value.toBool());
		else if (op == QStringLiteral("fullscreen")) window->setFullscreen(value.toBool());
		else if (op == QStringLiteral("fullscreenOn")) window->fullscreenOn(screenNamed(value.toString()));
	} else if (type == QStringLiteral("panelAdd")) {
		auto* stack = PanelStack::instance();
		auto panel = panelFrom(command);
		stack->updatePanel(panel);
		stack->addPanel(panel.id);
	} else if (type == QStringLiteral("panelRemove")) {
		PanelStack::instance()->removePanel(command.value(QStringLiteral("id")).toInteger());
	} else if (type == QStringLiteral("panelForget")) {
		PanelStack::instance()->forgetPanel(command.value(QStringLiteral("id")).toInteger());
	} else if (type == QStringLiteral("panelStack")) {
		auto* stack = PanelStack::instance();
		auto panel = panelFrom(command);
		stack->updatePanel(panel);
		stack->stack(panel.id);
	} else if (type == QStringLiteral("blurZones")) {
		QList<QRect> zones;
		for (const auto& zone: command.value(QStringLiteral("r")).toArray()) {
			const auto rect = rectFrom(zone);
			if (!rect.isEmpty()) zones.append(rect);
		}
		PanelBehind::instance()->setZones(command.value(QStringLiteral("id")).toInteger(), hwndFrom(command), zones);
	} else if (type == QStringLiteral("hyprConfig")) {
		this->loadHyprlandConfig();
	} else if (type == QStringLiteral("luaInvoke")) {
		LuaConfig::instance()->invoke(static_cast<int>(command.value(QStringLiteral("fn")).toInteger(-1)));
	} else if (type == QStringLiteral("deskMove")) {
		VirtualDesktops::instance()->moveWindow(
		    reinterpret_cast<HWND>(static_cast<quintptr>(command.value(QStringLiteral("h")).toInteger())), // NOLINT
		    command.value(QStringLiteral("i")).toInteger()
		);
	} else if (type == QStringLiteral("fullscreenApp")) {
		PanelStack::instance()->setFullscreenAppActive(command.value(QStringLiteral("v")).toBool());
	} else if (type == QStringLiteral("watchSettings")) {
		this->watchSettings(command.value(QStringLiteral("g")).toString());
	} else if (type == QStringLiteral("relayout")) {
		TilingManager::instance()->relayout();
	} else if (type == QStringLiteral("expectBarSpace")) {
		TilingManager::instance()->expectBarSpace(
		    command.value(QStringLiteral("screen")).toString(),
		    command.value(QStringLiteral("top")).toBool(),
		    static_cast<int>(command.value(QStringLiteral("reserved")).toInteger())
		);
	} else if (type == QStringLiteral("touchpad") || type == QStringLiteral("simulateSwipe")) {
		auto* driver = TouchpadDriver::instance();
		if (!this->touchpadWatched) {
			this->touchpadWatched = true;
			QObject::connect(driver, &TouchpadDriver::verticalSwiped, this, [this]() {
				this->send({{QStringLiteral("t"), QStringLiteral("verticalSwiped")}});
			});
			QObject::connect(driver, &TouchpadDriver::pinched, this, [this]() {
				this->send({{QStringLiteral("t"), QStringLiteral("pinched")}});
			});
		}
		if (type == QStringLiteral("touchpad")) {
			driver->setFingers(command.value(QStringLiteral("four")).toBool(), command.value(QStringLiteral("three")).toBool());
		} else {
			driver->simulateSwipe(
			    command.value(QStringLiteral("distance")).toDouble(),
			    static_cast<int>(command.value(QStringLiteral("ms")).toInteger())
			);
		}
	} else if (type == QStringLiteral("shellMouseHook")) {
		MouseHook::instance()->moveToFront();
	} else if (type == QStringLiteral("dispatch")) {
		Dispatcher::instance()->dispatch(command.value(QStringLiteral("r")).toString());
	} else if (type == QStringLiteral("workArea")) {
		auto* tiling = command.value(QStringLiteral("off")).toBool() ? TilingManager::instance() : TilingManager::active();
		if (tiling != nullptr) tiling->workAreaChanged();
	} else if (type == QStringLiteral("reservation")) {
		setOwnReservation(
		    hwndFrom(command),
		    rectFrom(command.value(QStringLiteral("m"))),
		    static_cast<UINT>(command.value(QStringLiteral("e")).toInteger()),
		    rectFrom(command.value(QStringLiteral("r")))
		);
		if (auto* tiling = TilingManager::active()) tiling->workAreaChanged();
	} else if (type == QStringLiteral("reservationClear")) {
		clearOwnReservation(hwndFrom(command));
		if (auto* tiling = TilingManager::active()) tiling->workAreaChanged();
	} else if (type == QStringLiteral("taskbarHidden")) {
		setRiceportWorkArea(command.value(QStringLiteral("v")).toBool());
		if (auto* tiling = TilingManager::active()) tiling->workAreaChanged();
	} else if (type == QStringLiteral("superDragSuspended")) {
		SuperDragManager::setSuspended(command.value(QStringLiteral("v")).toBool());
	} else if (type == QStringLiteral("workspaceWheel")) {
		using WheelBind = SuperDragManager::WheelBind;
		SuperDragManager::instance()->setWorkspaceWheel([](int steps, WheelBind bind) {
			auto amount = QString(steps > 0 ? "+%1" : "-%1").arg(qAbs(steps));
			switch (bind) {
			case WheelBind::Workspace: Dispatcher::instance()->dispatch("workspace " + amount); break;
			case WheelBind::OccupiedWorkspace: Dispatcher::instance()->dispatch("workspace r" + amount); break;
			case WheelBind::MoveWindow: Dispatcher::instance()->dispatch("movetoworkspace r" + amount); break;
			}
		});
	}
}

} // namespace qs::windows
