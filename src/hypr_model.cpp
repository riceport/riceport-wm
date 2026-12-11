#include "hypr_model.hpp"

#include "black_box.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include <qdir.h>
#include <qfileinfo.h>
#include <qguiapplication.h>
#include <qjsondocument.h>
#include <qstringlist.h>
#include <qt_windows.h>

#include "dispatcher.hpp"
#include "focus_shadow.hpp"
#include "key_input.hpp"
#include "hypr_binds.hpp"
#include "lua_config.hpp"
#include "hypr_options.hpp"
#include "scratchpad.hpp"
#include "tiling.hpp"
#include "util.hpp"
#include "virtual_desktops.hpp"
#include "window_tracker.hpp"
#include "output_names.hpp"

namespace qs::windows {

namespace {

constexpr int TITLE_EVENT_MS = 200;
constexpr int GEOMETRY_EVENT_MS = 500;
constexpr int CURSOR_POLL_MS = 100;
constexpr int LAYOUT_POLL_MS = 500;
constexpr auto KEYBOARD_NAME = "windows-keyboard";
constexpr qint32 SPECIAL_ID = -98;
constexpr QLatin1StringView BatchPrefix("[[BATCH]]");

QByteArray hex(TrackedWindow* window) { return QByteArray::number(window->address(), 16); }

QStringList batchCommands(QStringView text) {
	QStringList commands;
	QString command;
	for (qsizetype i = 0; i < text.size(); ++i) {
		const auto ch = text.at(i);
		if (ch == u'\\' && i + 1 < text.size() && (text.at(i + 1) == u';' || text.at(i + 1) == u'\\')) {
			command += text.at(++i);
		} else if (ch == u';') {
			commands.append(std::exchange(command, QString {}));
		} else {
			command += ch;
		}
	}
	commands.append(command);
	return commands;
}

QString fieldText(const QJsonValue& value) {
	if (value.isArray() || value.isObject()) {
		return QString::fromUtf8(QJsonDocument::fromVariant(value.toVariant()).toJson(QJsonDocument::Compact));
	}
	return value.toVariant().toString();
}

QString describe(const QString& command, const QJsonObject& object) {
	if (object.isEmpty()) return {};
	QString text;
	if (command == "clients" || command == "activewindow") {
		auto address = object.value("address").toString();
		if (address.startsWith("0x")) address.remove(0, 2);
		text = QStringLiteral("Window %1 -> %2:\n").arg(address, object.value("title").toString());
	} else if (command == "workspaces" || command == "activeworkspace") {
		text = QStringLiteral("workspace ID %1 (%2) on monitor %3:\n")
		           .arg(fieldText(object.value("id")), object.value("name").toString(), object.value("monitor").toString());
	} else if (command == "monitors") {
		text = QStringLiteral("Monitor %1 (ID %2):\n").arg(object.value("name").toString(), fieldText(object.value("id")));
	}
	for (auto it = object.begin(); it != object.end(); ++it) {
		text += QStringLiteral("\t%1: %2\n").arg(it.key(), fieldText(it.value()));
	}
	return text;
}

QByteArray render(const QString& command, const QJsonObject& object, bool json) {
	return json ? QJsonDocument(object).toJson(QJsonDocument::Compact) : describe(command, object).toUtf8();
}

QByteArray render(const QString& command, const QJsonArray& objects, bool json) {
	if (json) return QJsonDocument(objects).toJson(QJsonDocument::Compact);
	QStringList records;
	for (const auto& entry: objects) records.append(describe(command, entry.toObject()));
	return records.join(u'\n').toUtf8();
}

QJsonArray pair(int a, int b) { return QJsonArray {a, b}; }

QString localeName(HKL layout) {
	const auto language = LOWORD(reinterpret_cast<quintptr>(layout)); // NOLINT
	wchar_t buffer[LOCALE_NAME_MAX_LENGTH] {};
	if (LCIDToLocaleName(MAKELCID(language, SORT_DEFAULT), buffer, LOCALE_NAME_MAX_LENGTH, 0) == 0) return {};
	return QString::fromWCharArray(buffer);
}

QString displayName(const QString& locale) {
	if (locale.isEmpty()) return {};
	wchar_t buffer[256] {};
	const auto name = locale.toStdWString();
	if (GetLocaleInfoEx(name.c_str(), LOCALE_SLOCALIZEDDISPLAYNAME, buffer, 256) > 0) return QString::fromWCharArray(buffer);
	if (GetLocaleInfoEx(name.c_str(), LOCALE_SENGLISHLANGUAGENAME, buffer, 256) > 0) return QString::fromWCharArray(buffer);
	return locale;
}

QList<HKL> installedLayouts() {
	const auto count = GetKeyboardLayoutList(0, nullptr);
	if (count <= 0) return {};
	QList<HKL> layouts(count);
	layouts.resize(std::max(GetKeyboardLayoutList(count, layouts.data()), 0));
	return layouts;
}

HKL currentLayout() {
	auto* foreground = GetForegroundWindow();
	const auto thread = foreground == nullptr ? 0 : GetWindowThreadProcessId(foreground, nullptr);
	return GetKeyboardLayout(thread);
}

} // namespace

namespace {
HyprModel* gCurrentModel = nullptr;
}

HyprModel* HyprModel::current() { return gCurrentModel; }

HyprModel::~HyprModel() {
	if (gCurrentModel == this) gCurrentModel = nullptr;
}

HyprModel::HyprModel(Publish publish, QObject* parent): QObject(parent), publish(std::move(publish)) {
	gCurrentModel = this;
	blackbox::describeWith([this] {
		const auto text = [](const QJsonArray& array) { return QJsonDocument(array).toJson(); };
		return QHash<QString, QByteArray> {
		    {QStringLiteral("clientes.json"), text(this->clients())},
		    {QStringLiteral("escritorios.json"), text(this->workspaces())},
		    {QStringLiteral("monitores.json"), text(this->monitors())},
		};
	});
	auto* tracker = WindowTracker::instance();
	auto* desktops = VirtualDesktops::instance();
	auto* scratchpad = Scratchpad::instance();

	this->titleTimer.setSingleShot(true);
	this->titleTimer.setInterval(TITLE_EVENT_MS);
	QObject::connect(&this->titleTimer, &QTimer::timeout, this, &HyprModel::emitTitles);
	this->geometryTimer.setSingleShot(true);
	QObject::connect(&this->geometryTimer, &QTimer::timeout, this, [this] { this->publishEvent("windowgeometry", ""); });
	this->cursorTimer.setInterval(CURSOR_POLL_MS);
	QObject::connect(&this->cursorTimer, &QTimer::timeout, this, &HyprModel::pollCursorMonitor);

	QObject::connect(tracker, &WindowTracker::windowAdded, this, &HyprModel::onWindowAdded);
	QObject::connect(tracker, &WindowTracker::windowRemoved, this, &HyprModel::onWindowRemoved);
	QObject::connect(tracker, &WindowTracker::activeWindowChanged, this, &HyprModel::onActiveWindowChanged);
	QObject::connect(tracker, &WindowTracker::moveSizeEnded, this, [this] { this->geometryAfterFlush = true; });
	QObject::connect(tracker, &WindowTracker::flushed, this, [this] {
		if (!std::exchange(this->geometryAfterFlush, false)) return;
		this->scheduleGeometry(true);
	});
	QObject::connect(desktops, &VirtualDesktops::desktopsChanged, this, &HyprModel::syncWorkspaces);
	QObject::connect(desktops, &VirtualDesktops::currentChanged, this, &HyprModel::onCurrentDesktopChanged);
	QObject::connect(desktops, &VirtualDesktops::shownChanged, this, &HyprModel::onCurrentDesktopChanged);
	QObject::connect(scratchpad, &Scratchpad::membershipChanged, this, [this] {
		this->publishEvent("scratchpad", "");
		this->syncVisibleWorkspaces(true);
	});
	QObject::connect(scratchpad, &Scratchpad::announcedChanged, this, [this, scratchpad] {
		this->syncVisibleWorkspaces(true);
		const auto name = this->monitorName(this->mFocusedMonitor);
		if (scratchpad->announced()) {
			const auto special = QByteArray("special:") + scratchpad->activeName().toUtf8();
			this->publishEvent("activespecial", special + "," + name);
			this->publishEvent("activespecialv2", special + "," + special + "," + name);
		} else {
			this->publishEvent("activespecial", "," + name);
			this->publishEvent("activespecialv2", ",," + name);
		}
	});
	if (auto* app = qobject_cast<QGuiApplication*>(QGuiApplication::instance())) {
		QObject::connect(app, &QGuiApplication::screenAdded, this, [this] { this->syncMonitors(true); });
		QObject::connect(app, &QGuiApplication::screenRemoved, this, [this] { this->syncMonitors(true); });
	}

	this->syncMonitors(false);
	this->syncWorkspaces();
	this->lastFocusedWorkspace = this->focusedWorkspace();
	for (auto* window: tracker->windows()) {
		this->focusOrder.append(window);
		this->lastWorkspace.insert(window, this->workspaceOf(window));
		this->watch(window);
	}
	this->sortFocusByStacking();
	this->lastActive = tracker->activeWindow();
	if (this->lastActive != nullptr) this->focusOrder.move(std::max<qsizetype>(0, this->focusOrder.indexOf(this->lastActive)), 0);
	this->syncVisibleWorkspaces(false);
	this->cursorTimer.start();
	this->lastLayout = displayName(localeName(currentLayout()));
	this->layoutTimer.setInterval(LAYOUT_POLL_MS);
	QObject::connect(&this->layoutTimer, &QTimer::timeout, this, &HyprModel::checkKeyboardLayout);
	QObject::connect(tracker, &WindowTracker::activeWindowChanged, this, &HyprModel::checkKeyboardLayout);
	this->layoutTimer.start();
}

QJsonObject HyprModel::keyboard() const {
	const auto layouts = installedLayouts();
	const auto active = currentLayout();
	QStringList codes;
	auto index = 0;
	for (qsizetype i = 0; i < layouts.size(); ++i) {
		codes.append(localeName(layouts[i]).section(u'-', 0, 0).toLower());
		if (layouts[i] == active) index = static_cast<int>(i);
	}
	return {
	    {"address", QString::fromLatin1("0x" + QByteArray::number(reinterpret_cast<quintptr>(active), 16))}, // NOLINT
	    {"name", QString::fromLatin1(KEYBOARD_NAME)},
	    {"rules", QString()},
	    {"model", QString()},
	    {"layout", codes.join(u',')},
	    {"variant", QString()},
	    {"options", QString()},
	    {"active_keymap", displayName(localeName(active))},
	    {"active_layout_index", index},
	    {"capsLock", (GetKeyState(VK_CAPITAL) & 1) != 0},
	    {"numLock", (GetKeyState(VK_NUMLOCK) & 1) != 0},
	    {"main", true},
	};
}

void HyprModel::checkKeyboardLayout() {
	const auto name = displayName(localeName(currentLayout()));
	if (name.isEmpty() || name == this->lastLayout) return;
	this->lastLayout = name;
	this->publishEvent("activelayout", QByteArray(KEYBOARD_NAME) + "," + name.toUtf8());
}

qint32 HyprModel::focusedWorkspace() const {
	const auto shown = VirtualDesktops::instance()->shownIndex();
	return shown < 0 ? -1 : static_cast<qint32>(shown + 1);
}

qint32 HyprModel::workspaceOf(TrackedWindow* window) const {
	auto* scratchpad = Scratchpad::instance();
	if (const auto special = scratchpad->nameOf(window); !special.isEmpty()) return scratchpad->idFor(special);
	const auto desktop = window->desktop();
	return desktop < 0 ? this->focusedWorkspace() : desktop + 1;
}

QString HyprModel::workspaceName(qint32 id) const {
	if (id <= SPECIAL_ID) {
		const auto special = Scratchpad::instance()->nameForId(id);
		return special.isEmpty() ? QString() : QStringLiteral("special:") + special;
	}
	if (id < 1 || id > this->names.size()) return {};
	return this->names.at(id - 1);
}

// Hyprland 0.57 names workspaces by address: the number for numbered ones, "special:<name>" for special ones.
QString HyprModel::workspaceAddress(qint32 id) const {
	if (id <= SPECIAL_ID) return this->workspaceName(id);
	return id >= 1 ? QString::number(id) : QString();
}

// The {address, id, type, name} object Hyprland 0.57 nests in clients and monitors; "id" only for numbered workspaces.
QJsonObject HyprModel::workspaceRef(qint32 id) const {
	const auto address = this->workspaceAddress(id);
	if (address.isEmpty()) return {{"address", QString()}, {"type", QString()}, {"name", QString()}};
	QJsonObject ref {{"address", address}, {"type", id <= SPECIAL_ID ? "special" : "normal"}, {"name", this->workspaceName(id)}};
	if (id >= 1) ref.insert("id", id);
	return ref;
}

QByteArray HyprModel::monitorName(QScreen* screen) const { return riceport::outputs::name(screen).toUtf8(); }

QJsonObject HyprModel::client(TrackedWindow* window) const {
	const auto rect = window->rect();
	const auto fullscreen = window->fullscreen() ? 2 : (window->maximized() ? 1 : 0);
	auto* tiling = TilingManager::active();
	const auto tiled = tiling == nullptr ? -1 : (tiling->isTiled(window) ? 1 : 0);
	const auto floating = tiled >= 0 ? tiled == 0 : fullscreen == 0;
	const auto overview = tiled >= 0 && fullscreen == 0 ? tiling->overviewTileRect(window) : QRect();
	const auto id = this->workspaceOf(window);
	auto* screen = window->screen();
	const auto monitorIndex = screen == nullptr ? -1 : static_cast<int>(QGuiApplication::screens().indexOf(screen));
	return {
	    {"address", QString::fromLatin1("0x" + hex(window))},
	    {"mapped", true},
	    {"hidden", false},
	    {"at", pair(rect.x(), rect.y())},
	    {"size", pair(rect.width(), rect.height())},
	    {"overviewAt", overview.isEmpty() ? QJsonArray() : pair(overview.x(), overview.y())},
	    {"overviewSize", overview.isEmpty() ? QJsonArray() : pair(overview.width(), overview.height())},
	    {"workspace", this->workspaceRef(id)},
	    {"floating", floating},
	    {"pseudo", false},
	    {"monitor", monitorIndex},
	    {"class", window->linuxClass()},
	    {"title", window->title()},
	    {"initialClass", window->initialClass()},
	    {"initialTitle", window->initialTitle()},
	    {"pid", static_cast<int>(window->pid())},
	    {"xwayland", false},
	    {"pinned", false},
	    {"fullscreen", fullscreen},
	    {"fullscreenClient", fullscreen},
	    {"grouped", QJsonArray {}},
	    {"tags", QJsonArray {}},
	    {"swallowing", "0x0"},
	    {"focusHistoryID", static_cast<int>(this->focusOrder.indexOf(window))},
	    {"inhibitingIdle", false},
	    {"minimized", window->minimized()},
	    {"exe", window->exePath()},
	};
}

QJsonArray HyprModel::clients() const {
	QJsonArray list;
	for (auto* window: WindowTracker::instance()->windows()) list.append(this->client(window));
	return list;
}

QJsonObject HyprModel::workspace(qint32 id) const {
	auto* monitor = this->mFocusedMonitor.data();
	int count = 0;
	bool fullscreen = false;
	TrackedWindow* last = nullptr;
	for (auto* window: this->focusOrder) {
		if (this->workspaceOf(window) != id) continue;
		count++;
		fullscreen = fullscreen || window->fullscreen();
		if (last == nullptr) last = window;
	}
	QJsonObject object {
	    {"address", this->workspaceAddress(id)},
	    {"type", id <= SPECIAL_ID ? "special" : "normal"},
	    {"name", this->workspaceName(id)},
	    {"monitor", riceport::outputs::name(monitor)},
	    {"monitorID", monitor == nullptr ? -1 : static_cast<int>(QGuiApplication::screens().indexOf(monitor))},
	    {"windows", count},
	    {"hasfullscreen", fullscreen},
	    {"lastwindow", last == nullptr ? QStringLiteral("0x0") : QString::fromLatin1("0x" + hex(last))},
	    {"lastwindowtitle", last == nullptr ? QString() : last->title()},
	    {"ispersistent", false},
	};
	if (id >= 1) object.insert("id", id);
	return object;
}

QJsonArray HyprModel::workspaces() const {
	QList<qint32> ids(this->visible.begin(), this->visible.end());
	std::ranges::sort(ids);
	QJsonArray list;
	for (auto id: ids) list.append(this->workspace(id));
	return list;
}

QJsonObject HyprModel::monitor(QScreen* screen) const {
	const auto geometry = screen->geometry();
	const auto dpr = screen->devicePixelRatio();
	const auto rects = monitorRects(monitorForScreen(screen));
	QJsonArray reserved {0, 0, 0, 0};
	if (rects.valid) {
		auto logical = [dpr](int physical) { return static_cast<int>(std::lround(physical / dpr)); };
		reserved = {
		    logical(rects.work.left() - rects.monitor.left()),
		    logical(rects.work.top() - rects.monitor.top()),
		    logical(rects.monitor.right() - rects.work.right()),
		    logical(rects.monitor.bottom() - rects.work.bottom()),
		};
	}
	auto* scratchpad = Scratchpad::instance();
	const auto special = scratchpad->announced() && scratchpad->monitor() == monitorForScreen(screen);
	const auto active = this->focusedWorkspace();
	return {
	    {"id", static_cast<int>(QGuiApplication::screens().indexOf(screen))},
	    {"name", riceport::outputs::name(screen)},
	    {"description", (screen->manufacturer() + " " + screen->model()).trimmed()},
	    {"make", screen->manufacturer()},
	    {"model", screen->model()},
	    {"serial", screen->serialNumber()},
	    {"width", static_cast<int>(std::lround(geometry.width() * dpr))},
	    {"height", static_cast<int>(std::lround(geometry.height() * dpr))},
	    {"refreshRate", screen->refreshRate()},
	    {"x", geometry.x()},
	    {"y", geometry.y()},
	    {"activeWorkspace", this->workspaceRef(active)},
	    {"specialWorkspace", this->workspaceRef(special ? scratchpad->idFor(scratchpad->activeName()) : 0)},
	    {"reserved", reserved},
	    {"scale", dpr},
	    {"transform", 0},
	    {"focused", screen == this->mFocusedMonitor},
	    {"dpmsStatus", true},
	    {"vrr", false},
	    {"activelyTearing", false},
	    {"disabled", false},
	    {"currentFormat", QString()},
	    {"availableModes", QJsonArray {}},
	};
}

QJsonArray HyprModel::monitors() const {
	QJsonArray list;
	for (auto* screen: QGuiApplication::screens()) list.append(this->monitor(screen));
	return list;
}

void HyprModel::publishEvent(const QByteArray& name, const QByteArray& data) {
	if (this->publish) this->publish(name, data);
}

void HyprModel::watch(TrackedWindow* window) {
	QObject::connect(window, &TrackedWindow::titleChanged, this, [this, window] {
		if (!this->pendingTitles.contains(window)) this->pendingTitles.append(window);
		if (!this->titleTimer.isActive()) this->titleTimer.start();
	});
	QObject::connect(window, &TrackedWindow::desktopChanged, this, [this, window] {
		const auto current = this->workspaceOf(window);
		if (this->lastWorkspace.value(window) == current) return;
		this->lastWorkspace.insert(window, current);
		const auto address = this->workspaceAddress(current).toUtf8();
		this->publishEvent("movewindowv2", hex(window) + "," + address + "," + this->workspaceName(current).toUtf8());
		this->publishEvent("movewindow", hex(window) + "," + address);
		this->syncVisibleWorkspaces(true);
	});
	QObject::connect(window, &TrackedWindow::fullscreenChanged, this, [this, window] {
		this->publishEvent("fullscreen", window->fullscreen() ? "1" : "0");
	});
	QObject::connect(window, &TrackedWindow::rectChanged, this, [this] { this->scheduleGeometry(false); });
	QObject::connect(window, &TrackedWindow::minimizedChanged, this, [this] { this->scheduleGeometry(true); });
	QObject::connect(window, &TrackedWindow::maximizedChanged, this, [this] { this->scheduleGeometry(true); });
	QObject::connect(window, &TrackedWindow::screenChanged, this, [this] { this->scheduleGeometry(true); });
}

void HyprModel::onWindowAdded(TrackedWindow* window) {
	if (this->focusOrder.contains(window)) return;
	this->focusOrder.append(window);
	const auto id = this->workspaceOf(window);
	this->lastWorkspace.insert(window, id);
	this->watch(window);
	this->syncVisibleWorkspaces(true);
	this->publishEvent(
	    "openwindow",
	    hex(window) + "," + this->workspaceAddress(id).toUtf8() + "," + window->appId().toUtf8() + "," + window->title().toUtf8()
	);
}

void HyprModel::onWindowRemoved(TrackedWindow* window) {
	if (!this->focusOrder.removeOne(window)) return;
	this->lastWorkspace.remove(window);
	this->pendingTitles.removeAll(window);
	QObject::disconnect(window, nullptr, this, nullptr);
	if (this->lastActive == window) this->lastActive = nullptr;
	this->publishEvent("closewindow", hex(window));
	this->syncVisibleWorkspaces(true);
}

void HyprModel::onActiveWindowChanged() {
	auto* window = WindowTracker::instance()->activeWindow();
	if (window == this->lastActive && window != nullptr) return;
	this->lastActive = window;
	if (window == nullptr) {
		this->publishEvent("activewindowv2", "");
		this->publishEvent("activewindow", ",");
		return;
	}
	const auto index = this->focusOrder.indexOf(window);
	if (index > 0) this->focusOrder.move(index, 0);
	this->publishEvent("activewindowv2", hex(window));
	this->publishEvent("activewindow", window->appId().toUtf8() + "," + window->title().toUtf8());
}

void HyprModel::onCurrentDesktopChanged() {
	const auto id = this->focusedWorkspace();
	this->syncVisibleWorkspaces(true);
	if (id < 1 || id == this->lastFocusedWorkspace) return;
	this->lastFocusedWorkspace = id;
	this->promiseFocus(id);
	const auto address = this->workspaceAddress(id).toUtf8();
	this->publishEvent("workspacev2", address + "," + this->workspaceName(id).toUtf8());
	this->publishEvent("workspace", address);
	if (this->mFocusedMonitor != nullptr) this->publishFocusedMonitor();
}

// Hyprland's changeWorkspace focuses the destination's window before it posts "workspace", in the same call.
void HyprModel::promiseFocus(qint32 id) {
	auto* shadow = FocusShadow::instance();
	if (!shadow->ownsWorkspaceFocus() || Scratchpad::instance()->shown()) return;
	auto* tracker = WindowTracker::instance();
	TrackedWindow* window = nullptr;
	if (tracker->activationPending()) {
		window = tracker->pendingActivation();
	} else {
		window = tracker->windowFor(shadow->focusAfterSwitch(id - 1));
	}
	if (window != nullptr && this->workspaceOf(window) != id) window = nullptr;
	tracker->promiseActive(window);
}

void HyprModel::syncWorkspaces() {
	const auto& desktops = VirtualDesktops::instance()->desktops();
	QList<QString> fresh;
	for (qsizetype i = 0; i < desktops.size(); ++i) {
		fresh.append(desktops[i].name.isEmpty() ? QString::number(i + 1) : desktops[i].name);
	}
	for (qsizetype i = 0; i < std::min(fresh.size(), this->names.size()); ++i) {
		if (fresh[i] == this->names[i] || !this->visible.contains(static_cast<qint32>(i + 1))) continue;
		this->publishEvent("renameworkspace", QByteArray::number(i + 1) + "," + fresh[i].toUtf8());
	}
	this->names = fresh;
	this->syncVisibleWorkspaces(true);
}

void HyprModel::syncVisibleWorkspaces(bool announce) {
	QSet<qint32> now;
	const auto focused = this->focusedWorkspace();
	if (focused >= 1) now.insert(focused);
	for (auto* window: this->focusOrder) {
		const auto id = this->workspaceOf(window);
		if ((id >= 1 && id <= this->names.size()) || id <= SPECIAL_ID) now.insert(id);
	}
	if (auto* scratchpad = Scratchpad::instance(); scratchpad->announced()) now.insert(scratchpad->idFor(scratchpad->activeName()));
	if (now == this->visible) return;
	const auto before = std::exchange(this->visible, now);
	if (!announce) return;
	for (auto id: before) {
		if (now.contains(id)) continue;
		const auto address = this->workspaceAddress(id).isEmpty() ? QByteArray::number(id) : this->workspaceAddress(id).toUtf8();
		const auto name = this->workspaceName(id).isEmpty() ? address : this->workspaceName(id).toUtf8();
		this->publishEvent("destroyworkspacev2", address + "," + name);
		this->publishEvent("destroyworkspace", address);
	}
	for (auto id: now) {
		if (before.contains(id)) continue;
		const auto address = this->workspaceAddress(id).toUtf8();
		this->publishEvent("createworkspacev2", address + "," + this->workspaceName(id).toUtf8());
		this->publishEvent("createworkspace", address);
	}
}

void HyprModel::syncMonitors(bool announce) {
	const auto current = QGuiApplication::screens();
	for (const auto& screen: std::as_const(this->screens)) {
		if (screen == nullptr || current.contains(screen.data())) continue;
		if (announce) this->publishEvent("monitorremoved", this->monitorName(screen));
	}
	for (auto* screen: current) {
		if (this->screens.contains(screen)) continue;
		if (!announce) continue;
		const auto name = this->monitorName(screen);
		const auto description = (screen->manufacturer() + " " + screen->model()).trimmed().toUtf8();
		this->publishEvent("monitoraddedv2", QByteArray::number(current.indexOf(screen)) + "," + name + "," + description);
		this->publishEvent("monitoradded", name);
	}
	this->screens.clear();
	for (auto* screen: current) this->screens.append(screen);
	if (this->mFocusedMonitor == nullptr || !current.contains(this->mFocusedMonitor.data())) {
		this->mFocusedMonitor = nullptr;
		this->pollCursorMonitor();
		if (this->mFocusedMonitor == nullptr && !current.isEmpty()) this->setFocusedMonitor(QGuiApplication::primaryScreen());
	}
}

void HyprModel::pollCursorMonitor() {
	POINT cursor {};
	if (!GetCursorPos(&cursor)) return;
	auto* screen = screenForMonitor(MonitorFromPoint(cursor, MONITOR_DEFAULTTONULL));
	if (screen != nullptr) this->setFocusedMonitor(screen);
}

void HyprModel::setFocusedMonitor(QScreen* screen) {
	if (screen == nullptr || screen == this->mFocusedMonitor) return;
	const auto first = this->mFocusedMonitor == nullptr;
	this->mFocusedMonitor = screen;
	if (first) return;
	this->publishFocusedMonitor();
}

void HyprModel::publishFocusedMonitor() {
	const auto data = this->monitorName(this->mFocusedMonitor) + "," + this->workspaceAddress(this->focusedWorkspace()).toUtf8();
	this->publishEvent("focusedmon", data);
	this->publishEvent("focusedmonv2", data);
}

void HyprModel::emitTitles() {
	const auto pending = std::exchange(this->pendingTitles, {});
	for (const auto& window: pending) {
		if (window == nullptr || !this->focusOrder.contains(window.data())) continue;
		this->publishEvent("windowtitlev2", hex(window) + "," + window->title().toUtf8());
		this->publishEvent("windowtitle", hex(window));
	}
}

void HyprModel::scheduleGeometry(bool prompt) {
	if (prompt) {
		if (!this->geometryTimer.isActive() || this->geometryTimer.interval() != 0) this->geometryTimer.start(0);
	} else if (!this->geometryTimer.isActive()) {
		this->geometryTimer.start(GEOMETRY_EVENT_MS);
	}
}

void HyprModel::sortFocusByStacking() {
	QHash<HWND, qsizetype> stacking;
	EnumWindows(
	    [](HWND hwnd, LPARAM param) -> BOOL {
		    auto* order = reinterpret_cast<QHash<HWND, qsizetype>*>(param); // NOLINT
		    order->insert(hwnd, order->size());
		    return TRUE;
	    },
	    reinterpret_cast<LPARAM>(&stacking)
	);
	const auto last = stacking.size();
	std::ranges::stable_sort(this->focusOrder, {}, [&stacking, last](TrackedWindow* window) {
		return stacking.value(window->hwnd(), last);
	});
}

QList<HyprModel::Command> HyprModel::split(const QString& text) {
	auto commandLine = text.trimmed();
	auto json = false;
	const auto slash = commandLine.indexOf(u'/');
	const auto whitespace = commandLine.indexOf(u' ');
	if (!commandLine.startsWith(BatchPrefix) && slash >= 0 && (whitespace < 0 || slash < whitespace)) {
		json = commandLine.first(slash).contains(u'j');
		commandLine = commandLine.mid(slash + 1).trimmed();
	}
	if (!commandLine.startsWith(BatchPrefix)) return {{.text = commandLine, .json = json}};
	QList<Command> commands;
	for (const auto& part: batchCommands(QStringView(commandLine).mid(BatchPrefix.size()))) {
		if (part.trimmed().isEmpty()) continue;
		auto inner = split(part);
		for (auto& command: inner) command.json = command.json || json;
		commands.append(inner);
	}
	return commands;
}

std::optional<QByteArray> HyprModel::answer(const Command& request) {
	const auto& commandLine = request.text;
	const auto json = request.json;
	const auto separator = commandLine.indexOf(u' ');
	const auto command = separator < 0 ? commandLine : commandLine.first(separator);
	const auto args = separator < 0 ? QString() : commandLine.mid(separator + 1).trimmed();

	if (command == "clients") return render(command, this->clients(), json);
	if (command == "activewindow") {
		auto* window = WindowTracker::instance()->activeWindow();
		return render(command, window == nullptr ? QJsonObject() : this->client(window), json);
	}
	if (command == "workspaces") return render(command, this->workspaces(), json);
	if (command == "activeworkspace") return render(command, this->workspace(this->focusedWorkspace()), json);
	if (command == "monitors") return render(command, this->monitors(), json);
	if (command == "cursorpos") {
		POINT position {};
		if (!GetCursorPos(&position)) return QByteArray("could not read cursor position");
		if (!json) return QByteArray::number(position.x) + ", " + QByteArray::number(position.y);
		return render(command, QJsonObject {{"x", static_cast<int>(position.x)}, {"y", static_cast<int>(position.y)}}, true);
	}
	if (command == "status") {
		const auto provider = QFileInfo::exists(LuaConfig::configPath()) ? QStringLiteral("lua") : QStringLiteral("hyprlang");
		if (!json) return "configProvider: " + provider.toUtf8();
		return render(command, QJsonObject {{"configProvider", provider}}, true);
	}
	if (command == "devices") {
		const auto keys = this->keyboard();
		if (!json) return "mice:\n\nKeyboards:\n" + describe(command, keys).toUtf8() + "\nTablets:\n\nTouch:\n\nSwitches:\n";
		return render(command, QJsonObject {{"mice", QJsonArray {}}, {"keyboards", QJsonArray {keys}}, {"tablets", QJsonArray {}},
		                                    {"touch", QJsonArray {}}, {"switches", QJsonArray {}}}, true);
	}
	if (command == "dispatch" && !args.isEmpty()) {
		keys::noteOrder();
		Dispatcher::instance()->dispatch(args);
		return QByteArray("ok");
	}
	// Ours, not Hyprland's: the user just saw something go wrong.
	if (command == "fallo") {
		const auto folder = blackbox::fileFault(args);
		return folder.isEmpty() ? QByteArray("could not file the fault") : QDir::toNativeSeparators(folder).toUtf8();
	}
	if (command == "getoption") return hypr::getOption(args, json);
	if (command == "keyword") {
		const auto split = args.indexOf(u' ');
		if (split < 0) return QByteArray("missing keyword value");
		return hypr::keyword(args.first(split), args.mid(split + 1).trimmed());
	}
	if (command == "eval") return LuaConfig::instance()->evaluate(args);
	if (command == "reload") {
		LuaConfig::instance()->reload();
		return QByteArray("ok");
	}
	if (command == "binds") {
		const auto& binds = LuaConfig::instance()->binds();
		if (!json) return hypr::bindsText(binds);
		return QJsonDocument(hypr::bindsArray(binds)).toJson(QJsonDocument::Compact);
	}
	if (command == "workspacerules" || command == "animations") {
		return json ? QByteArray("[]") : QByteArray();
	}
	return std::nullopt;
}

} // namespace qs::windows
