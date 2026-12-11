#include "lua_config.hpp"

#include <algorithm>

#include <qdir.h>
#include <qfileinfo.h>
#include <qjsonarray.h>
#include <qjsondocument.h>
#include <qjsonobject.h>
#include <qloggingcategory.h>
#include <qregularexpression.h>
#include <qtimer.h>

#include "dispatcher.hpp"
#include "dwindle_scene.hpp"
#include "inactive_dim.hpp"
#include "linux_class.hpp"
#include "hypr_blur.hpp"
#include "hypr_model.hpp"
#include "hypr_options.hpp"
#include "scratchpad.hpp"
#include "shell_bridge.hpp"
#include "super_drag.hpp"
#include "tiling.hpp"
#include "virtual_desktops.hpp"
#include "window_decorations.hpp"
#include "window_tracker.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logLua, "quickshell.hyprland.lua", QtInfoMsg);

constexpr const char* DispatcherProxy = "riceport.dispatcher";
constexpr const char* WindowObject = "riceport.window";

QString toQString(lua_State* L, int index) {
	size_t length = 0;
	const auto* text = luaL_tolstring(L, index, &length);
	auto value = QString::fromUtf8(text, static_cast<qsizetype>(length));
	lua_pop(L, 1);
	return value;
}

QString sourceInfo(lua_State* L) {
	lua_Debug ar {};
	for (int level = 1; lua_getstack(L, level, &ar) != 0; ++level) {
		if (lua_getinfo(L, "Sl", &ar) != 0 && ar.currentline > 0) {
			return QString::fromUtf8(ar.short_src) + ':' + QString::number(ar.currentline);
		}
	}
	return QStringLiteral("?");
}

int traceback(lua_State* L) {
	const auto* message = lua_tostring(L, 1);
	luaL_traceback(L, L, message != nullptr ? message : "(error object is not a string)", 1);
	return 1;
}

void flatten(lua_State* L, int index, const QString& prefix, QList<std::pair<QString, QString>>& out) {
	index = lua_absindex(L, index);
	lua_pushnil(L);
	while (lua_next(L, index) != 0) {
		if (lua_type(L, -2) == LUA_TSTRING) {
			const auto key = prefix.isEmpty() ? toQString(L, -2) : prefix + '.' + toQString(L, -2);
			if (lua_istable(L, -1)) flatten(L, -1, key, out);
			else if (lua_isboolean(L, -1)) out.append({key, lua_toboolean(L, -1) != 0 ? "true" : "false"});
			else out.append({key, toQString(L, -1)});
		}
		lua_pop(L, 1);
	}
}

Dispatcher::LuaCall callFromArgument(const QString& function, lua_State* L, int index) {
	Dispatcher::LuaCall call;
	call.function = function;
	call.ok = true;
	if (lua_istable(L, index)) {
		index = lua_absindex(L, index);
		lua_pushnil(L);
		while (lua_next(L, index) != 0) {
			const auto value = lua_isboolean(L, -1) ? QString(lua_toboolean(L, -1) != 0 ? "true" : "false")
			                                        : toQString(L, -1);
			if (lua_type(L, -2) == LUA_TSTRING) call.table.insert(toQString(L, -2), value);
			else call.positional.append(value);
			lua_pop(L, 1);
		}
	} else if (!lua_isnoneornil(L, index)) {
		call.scalar = lua_isboolean(L, index) ? QString(lua_toboolean(L, index) != 0 ? "true" : "false")
		                                      : toQString(L, index);
	}
	return call;
}

QString snakeCase(const QString& key) {
	QString out;
	for (const auto ch: key) {
		if (ch.isUpper()) {
			out += '_';
			out += ch.toLower();
		} else {
			out += ch;
		}
	}
	return out;
}

void pushJson(lua_State* L, const QJsonValue& value);

void pushJsonObject(lua_State* L, const QJsonObject& object) {
	lua_newtable(L);
	for (auto it = object.begin(); it != object.end(); ++it) {
		pushJson(L, it.value());
		lua_setfield(L, -2, snakeCase(it.key()).toUtf8().constData());
	}
}

void pushJson(lua_State* L, const QJsonValue& value) {
	switch (value.type()) {
	case QJsonValue::Bool: lua_pushboolean(L, value.toBool() ? 1 : 0); break;
	case QJsonValue::Double: {
		const auto number = value.toDouble();
		if (number == static_cast<double>(static_cast<lua_Integer>(number))) lua_pushinteger(L, static_cast<lua_Integer>(number));
		else lua_pushnumber(L, number);
		break;
	}
	case QJsonValue::String: lua_pushstring(L, value.toString().toUtf8().constData()); break;
	case QJsonValue::Array: {
		const auto array = value.toArray();
		lua_createtable(L, static_cast<int>(array.size()), 0);
		for (qsizetype i = 0; i < array.size(); i++) {
			pushJson(L, array.at(i));
			lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
		}
		break;
	}
	case QJsonValue::Object: pushJsonObject(L, value.toObject()); break;
	default: lua_pushnil(L); break;
	}
}

void pushWindow(lua_State* L, const QJsonObject& client) {
	pushJsonObject(L, client);
	luaL_setmetatable(L, WindowObject);
}

int windowToString(lua_State* L) {
	lua_getfield(L, 1, "address");
	lua_pushfstring(L, "address:%s", lua_tostring(L, -1));
	return 1;
}

bool startsShell(const QString& command) {
	static const QRegularExpression shell(
	    QStringLiteral(R"(^\s*(qs|quickshell)(\s+(-c|--config|-n|--no-duplicate|-d|--daemonize)(\s+[^\s-]\S*)?)*\s*$)")
	);
	return shell.match(command).hasMatch() && (command.contains(" -c") || command.contains(" --config"));
}

} // namespace

LuaConfig* LuaConfig::instance() {
	static auto* config = new LuaConfig();
	return config;
}

LuaConfig::~LuaConfig() { this->close(); }

LuaConfig* LuaConfig::self(lua_State*) { return LuaConfig::instance(); }

QString LuaConfig::configPath() {
	auto* bridge = ShellBridge::instance();
	auto config = bridge != nullptr ? bridge->environmentValue(QStringLiteral("XDG_CONFIG_HOME")) : QString();
	if (config.isEmpty()) {
		const auto home = bridge != nullptr ? bridge->environmentValue(QStringLiteral("HOME")) : QDir::homePath();
		config = home + QStringLiteral("/.config");
	}
	return QDir::cleanPath(QDir::fromNativeSeparators(config) + QStringLiteral("/hypr/hyprland.lua"));
}

QString LuaConfig::environmentValue(const QString& name) const {
	if (auto it = this->mEnvironment.find(name); it != this->mEnvironment.end()) return *it;
	auto* bridge = ShellBridge::instance();
	auto value = bridge != nullptr ? bridge->environmentValue(name) : QString();
	if (value.isEmpty()) value = qEnvironmentVariable(name.toUtf8().constData());
	return value;
}

void LuaConfig::close() {
	if (this->state != nullptr) lua_close(this->state);
	this->state = nullptr;
	this->mBinds.clear();
	this->events.clear();
	this->recorded.clear();
	this->mWindowRules.clear();
	this->mWorkspaceRules.clear();
	this->mLayerRules.clear();
	this->mAnimations.reset();
	this->mErrors.clear();
	this->currentSubmap.clear();
}

void LuaConfig::addError(const QString& error) {
	this->mErrors.append(error);
	qCWarning(logLua).noquote() << error;
}

bool LuaConfig::call(int arguments, const QString& what) {
	auto* L = this->state;
	const auto base = lua_gettop(L) - arguments;
	lua_pushcfunction(L, traceback);
	lua_insert(L, base);
	const auto status = lua_pcall(L, arguments, 0, base);
	lua_remove(L, base);
	if (status == LUA_OK) return true;
	this->addError(what + QStringLiteral(": ") + toQString(L, -1));
	lua_pop(L, 1);
	return false;
}

bool LuaConfig::load() {
	this->close();
	const auto path = LuaConfig::configPath();
	if (!QFileInfo::exists(path)) {
		qCInfo(logLua) << "No Hyprland config at" << path;
		return false;
	}

	auto* L = luaL_newstate();
	this->state = L;
	luaL_openlibs(L);

	const auto directory = QFileInfo(path).absolutePath();
	lua_getglobal(L, "package");
	lua_pushstring(L, (directory + QStringLiteral("/?.lua;") + directory + QStringLiteral("/?/init.lua")).toUtf8().constData());
	lua_setfield(L, -2, "path");
	lua_pushstring(L, "");
	lua_setfield(L, -2, "cpath");
	lua_pop(L, 1);

	lua_getglobal(L, "os");
	lua_pushcfunction(L, LuaConfig::osGetenv);
	lua_setfield(L, -2, "getenv");
	lua_pushcfunction(L, LuaConfig::osExecute);
	lua_setfield(L, -2, "execute");
	lua_pop(L, 1);

	lua_getglobal(L, "require");
	lua_pushcclosure(L, LuaConfig::safeRequire, 1);
	lua_setglobal(L, "require");
	lua_pushcfunction(L, LuaConfig::print);
	lua_setglobal(L, "print");

	this->registerApi();

	if (luaL_loadfile(L, QDir::toNativeSeparators(path).toUtf8().constData()) != LUA_OK) {
		this->addError(toQString(L, -1));
		lua_pop(L, 1);
		return false;
	}
	this->call(0, path);
	qCInfo(logLua).nospace() << "Loaded " << path << ": " << this->mBinds.size() << " binds, "
	                         << this->mEnvironment.size() << " env, " << this->mErrors.size() << " errors";
	if (this->bindsChanged) this->bindsChanged();
	this->refreshAnimations();
	QTimer::singleShot(0, DecorationManager::instance(), [] { DecorationManager::instance()->rulesChanged(); });
	HyprBlur::instance()->notifyChanged();
	if (this->layerRulesChanged) this->layerRulesChanged();
	return true;
}

void LuaConfig::refreshAnimations() const {
	DwindleScene::followAnimations(this->mAnimations);
	followFadeAnimations(this->mAnimations);
}

void LuaConfig::actAsHyprland() const {
	TilingManager::instance()->setEnabled(true);
	const auto mouseMoves = std::ranges::any_of(this->mBinds, [](const LuaBind& bind) {
		return bind.mouse
		    && (bind.dispatcher == QStringLiteral("hl.dsp.window.drag") || bind.dispatcher == QStringLiteral("hl.dsp.window.resize"));
	});
	SuperDragManager::instance()->setEnabled(mouseMoves);
}

void LuaConfig::start() {
	if (this->started || this->state == nullptr) return;
	this->started = true;
	this->actAsHyprland();
	this->starting = true;
	this->emitEvent(QStringLiteral("hyprland.start"));
	this->starting = false;
}

QByteArray LuaConfig::evaluate(const QString& code) {
	auto* L = this->state;
	if (L == nullptr) return QByteArray("no lua config loaded");
	const auto chunk = code.toUtf8();
	if (luaL_loadbuffer(L, chunk.constData(), static_cast<size_t>(chunk.size()), "=eval") != LUA_OK) {
		const auto error = toQString(L, -1);
		lua_pop(L, 1);
		this->addError(QStringLiteral("eval: ") + error);
		return error.toUtf8();
	}
	if (!this->call(0, QStringLiteral("eval"))) return this->mErrors.last().toUtf8();
	QTimer::singleShot(0, DecorationManager::instance(), [] { DecorationManager::instance()->rulesChanged(); });
	HyprBlur::instance()->notifyChanged();
	if (this->layerRulesChanged) this->layerRulesChanged();
	return QByteArray("ok");
}

void LuaConfig::reload() {
	hypr::reloadOptions();
	if (this->load()) this->actAsHyprland();
	this->emitEvent(QStringLiteral("config.reloaded"));
	if (auto* bridge = ShellBridge::instance()) bridge->publishEvent("configreloaded", {});
}

void LuaConfig::emitEvent(const QString& event) {
	if (this->state == nullptr) return;
	const auto functions = this->events.value(event);
	for (const auto function: functions) {
		lua_rawgeti(this->state, LUA_REGISTRYINDEX, function);
		this->call(0, QStringLiteral("hl.on(\"%1\")").arg(event));
	}
}

void LuaConfig::invoke(int function) {
	if (this->state == nullptr || function < 0) return;
	lua_rawgeti(this->state, LUA_REGISTRYINDEX, function);
	this->call(0, QStringLiteral("hl.bind callback"));
}

void LuaConfig::enterSubmap(const QString& name) {
	if (this->submapHandler && this->submapHandler(name)) return;
	if (auto* bridge = ShellBridge::instance()) bridge->submap(name);
}

void LuaConfig::spawn(const QString& command) const {
	if (command.trimmed().isEmpty()) return;
	if (!this->mStartsShell && startsShell(command)) {
		qCInfo(logLua) << "Shell already hosts the window manager; not starting" << command;
		return;
	}
	if (auto* bridge = ShellBridge::instance()) bridge->spawn(command, this->mEnvironment, this->starting);
}

void LuaConfig::registerApi() {
	auto* L = this->state;
	lua_newtable(L);

	const auto setFn = [L](const char* name, lua_CFunction fn) {
		lua_pushcfunction(L, fn);
		lua_setfield(L, -2, name);
	};
	setFn("bind", LuaConfig::bind);
	setFn("unbind", LuaConfig::unbind);
	setFn("define_submap", LuaConfig::defineSubmap);
	setFn("on", LuaConfig::on);
	setFn("env", LuaConfig::env);
	setFn("exec_cmd", LuaConfig::execCmd);
	setFn("dispatch", LuaConfig::dispatch);
	setFn("config", LuaConfig::config);
	setFn("get_config", LuaConfig::getConfig);
	setFn("get_active_workspace", LuaConfig::getActiveWorkspace);
	setFn("get_active_special_workspace", LuaConfig::getActiveSpecialWorkspace);
	setFn("get_windows", LuaConfig::getWindows);
	setFn("get_active_window", LuaConfig::getActiveWindow);
	setFn("get_current_submap", LuaConfig::getCurrentSubmap);
	setFn("version", LuaConfig::version);

	setFn("window_rule", LuaConfig::windowRule);
	setFn("workspace_rule", LuaConfig::workspaceRule);
	setFn("curve", LuaConfig::curve);
	setFn("animation", LuaConfig::animation);

	setFn("layer_rule", LuaConfig::layerRule);

	for (const auto* name: {"monitor", "gesture", "device", "permission", "plugin", "timer"})
	{
		lua_pushstring(L, name);
		lua_pushcclosure(L, LuaConfig::record, 1);
		lua_setfield(L, -2, name);
	}

	lua_newtable(L);
	setFn("create", LuaConfig::notificationCreate);
	lua_setfield(L, -2, "notification");

	luaL_newmetatable(L, WindowObject);
	lua_pushcfunction(L, windowToString);
	lua_setfield(L, -2, "__tostring");
	lua_pop(L, 1);

	luaL_newmetatable(L, DispatcherProxy);
	lua_pushcfunction(L, LuaConfig::dispatcherIndex);
	lua_setfield(L, -2, "__index");
	lua_pushcfunction(L, LuaConfig::dispatcherFactory);
	lua_setfield(L, -2, "__call");
	lua_pushcfunction(L, LuaConfig::dispatcherToString);
	lua_setfield(L, -2, "__tostring");
	lua_pop(L, 1);

	lua_newtable(L);
	lua_pushstring(L, "hl.dsp");
	lua_setfield(L, -2, "__path");
	luaL_setmetatable(L, DispatcherProxy);
	lua_setfield(L, -2, "dsp");

	lua_setglobal(L, "hl");
}

int LuaConfig::print(lua_State* L) {
	QStringList parts;
	for (int i = 1; i <= lua_gettop(L); ++i) parts.append(toQString(L, i));
	qCInfo(logLua).noquote() << parts.join('\t');
	return 0;
}

int LuaConfig::osGetenv(lua_State* L) {
	const auto value = LuaConfig::self(L)->environmentValue(QString::fromUtf8(luaL_checkstring(L, 1)));
	if (value.isEmpty()) lua_pushnil(L);
	else lua_pushstring(L, value.toUtf8().constData());
	return 1;
}

int LuaConfig::osExecute(lua_State* L) {
	if (lua_isnoneornil(L, 1)) {
		lua_pushboolean(L, 1);
		return 1;
	}
	auto* bridge = ShellBridge::instance();
	const auto code = bridge != nullptr
	                    ? bridge->run(QString::fromUtf8(luaL_checkstring(L, 1)), LuaConfig::self(L)->mEnvironment)
	                    : -1;
	if (code == 0) lua_pushboolean(L, 1);
	else lua_pushnil(L);
	lua_pushstring(L, "exit");
	lua_pushinteger(L, code);
	return 3;
}

int LuaConfig::safeRequire(lua_State* L) {
	const auto name = toQString(L, 1);
	lua_pushvalue(L, lua_upvalueindex(1));
	lua_insert(L, 1);
	lua_pushcfunction(L, traceback);
	lua_insert(L, 1);
	const auto status = lua_pcall(L, lua_gettop(L) - 2, LUA_MULTRET, 1);
	lua_remove(L, 1);
	if (status == LUA_OK) return lua_gettop(L);
	LuaConfig::self(L)->addError(QStringLiteral("require(\"%1\"): %2").arg(name, toQString(L, -1)));
	lua_pop(L, 1);
	lua_pushnil(L);
	return 1;
}

bool LuaConfig::pushDispatcherFunction(lua_State* L, int index) {
	if (!lua_isfunction(L, index)) return false;
	lua_pushvalue(L, index);
	return true;
}

int LuaConfig::bind(lua_State* L) {
	auto* self = LuaConfig::self(L);
	LuaBind bind;
	bind.keys = QString::fromUtf8(luaL_checkstring(L, 1));
	bind.handler = toQString(L, 2);
	if (!LuaConfig::pushDispatcherFunction(L, 2)) {
		self->addError(sourceInfo(L) + QStringLiteral(": hl.bind: expected a dispatcher or a lua function"));
		return 0;
	}
	bind.function = luaL_ref(L, LUA_REGISTRYINDEX);
	bind.submap = self->currentSubmap;
	if (lua_tocfunction(L, 2) == LuaConfig::dispatcherCallable) {
		lua_getupvalue(L, 2, 1);
		bind.dispatcher = toQString(L, -1);
		lua_pop(L, 1);
		lua_getupvalue(L, 2, 2);
		if (lua_type(L, -1) == LUA_TSTRING || lua_type(L, -1) == LUA_TNUMBER) bind.argument = toQString(L, -1);
		lua_pop(L, 1);
		bind.handler = bind.dispatcher;
	}
	if (lua_istable(L, 3)) {
		const auto flag = [L](const char* name) {
			lua_getfield(L, 3, name);
			const auto value = lua_toboolean(L, -1) != 0;
			lua_pop(L, 1);
			return value;
		};
		bind.release = flag("release");
		bind.repeating = flag("repeating");
		bind.locked = flag("locked");
		bind.ignoreMods = flag("ignore_mods");
		bind.transparent = flag("transparent");
		bind.nonConsuming = flag("non_consuming");
		bind.mouse = flag("mouse");
		bind.click = flag("click");
		bind.drag = flag("drag");
		bind.longPress = flag("long_press");
		bind.universal = flag("submap_universal");
		if (bind.click || bind.drag) bind.release = true;
		lua_getfield(L, 3, "description");
		if (lua_isnil(L, -1)) {
			lua_pop(L, 1);
			lua_getfield(L, 3, "desc");
		}
		if (lua_isstring(L, -1)) bind.description = toQString(L, -1);
		lua_pop(L, 1);
	}
	self->mBinds.append(bind);
	return 0;
}

int LuaConfig::unbind(lua_State* L) {
	auto* self = LuaConfig::self(L);
	const auto keys = QString::fromUtf8(luaL_checkstring(L, 1));
	if (keys == "all" && lua_gettop(L) == 1) {
		self->mBinds.clear();
		return 0;
	}
	self->mBinds.removeIf([&keys](const LuaBind& bind) { return bind.keys.compare(keys, Qt::CaseInsensitive) == 0; });
	return 0;
}

int LuaConfig::defineSubmap(lua_State* L) {
	auto* self = LuaConfig::self(L);
	const auto name = QString::fromUtf8(luaL_checkstring(L, 1));
	const auto functionIndex = lua_gettop(L) >= 3 && lua_isstring(L, 2) ? 3 : 2;
	luaL_checktype(L, functionIndex, LUA_TFUNCTION);
	const auto previous = std::exchange(self->currentSubmap, name);
	lua_pushvalue(L, functionIndex);
	self->call(0, QStringLiteral("hl.define_submap(\"%1\")").arg(name));
	self->currentSubmap = previous;
	return 0;
}

int LuaConfig::on(lua_State* L) {
	const auto event = QString::fromUtf8(luaL_checkstring(L, 1));
	luaL_checktype(L, 2, LUA_TFUNCTION);
	lua_pushvalue(L, 2);
	LuaConfig::self(L)->events[event].append(luaL_ref(L, LUA_REGISTRYINDEX));
	return 0;
}

int LuaConfig::env(lua_State* L) {
	LuaConfig::self(L)->mEnvironment.insert(QString::fromUtf8(luaL_checkstring(L, 1)), toQString(L, 2));
	return 0;
}

int LuaConfig::execCmd(lua_State* L) {
	LuaConfig::self(L)->spawn(QString::fromUtf8(luaL_checkstring(L, 1)));
	return 0;
}

int LuaConfig::dispatch(lua_State* L) {
	if (!LuaConfig::pushDispatcherFunction(L, 1)) {
		LuaConfig::self(L)->addError(sourceInfo(L) + QStringLiteral(": hl.dispatch: expected a dispatcher"));
		return 0;
	}
	lua_call(L, 0, 0);
	return 0;
}

int LuaConfig::config(lua_State* L) {
	auto* self = LuaConfig::self(L);
	if (!lua_istable(L, 1)) {
		self->addError(sourceInfo(L) + QStringLiteral(": hl.config: argument must be a table"));
		return 0;
	}
	QList<std::pair<QString, QString>> values;
	flatten(L, 1, {}, values);
	for (const auto& [name, value]: values) {
		const auto result = hypr::keyword(name, value);
		if (result != "ok") qCDebug(logLua) << "hl.config" << name << "=" << value << ":" << result;
	}
	return 0;
}

int LuaConfig::getConfig(lua_State* L) {
	const auto json = QJsonDocument::fromJson(hypr::getOption(QString::fromUtf8(luaL_checkstring(L, 1)), true)).object();
	if (json.contains("int")) lua_pushinteger(L, json.value("int").toInteger());
	else if (json.contains("float")) lua_pushnumber(L, json.value("float").toDouble());
	else if (json.contains("str")) lua_pushstring(L, json.value("str").toString().toUtf8().constData());
	else if (json.contains("custom")) lua_pushstring(L, json.value("custom").toString().toUtf8().constData());
	else lua_pushnil(L);
	return 1;
}

int LuaConfig::getActiveWorkspace(lua_State* L) {
	lua_newtable(L);
	const auto id = VirtualDesktops::instance()->shownIndex() + 1;
	lua_pushinteger(L, id);
	lua_setfield(L, -2, "id");
	lua_pushstring(L, QByteArray::number(id).constData());
	lua_setfield(L, -2, "name");
	return 1;
}

int LuaConfig::getActiveSpecialWorkspace(lua_State* L) {
	auto* scratchpad = Scratchpad::instance();
	if (!scratchpad->shown()) {
		lua_pushnil(L);
		return 1;
	}
	const auto name = scratchpad->activeName();
	lua_newtable(L);
	lua_pushinteger(L, scratchpad->idFor(name));
	lua_setfield(L, -2, "id");
	lua_pushstring(L, (QStringLiteral("special:") + name).toUtf8().constData());
	lua_setfield(L, -2, "name");
	lua_pushboolean(L, 1);
	lua_setfield(L, -2, "special");
	return 1;
}

int LuaConfig::getWindows(lua_State* L) {
	auto* model = HyprModel::current();
	const auto clients = model == nullptr ? QJsonArray() : model->clients();
	lua_createtable(L, static_cast<int>(clients.size()), 0);
	for (qsizetype i = 0; i < clients.size(); i++) {
		pushWindow(L, clients.at(i).toObject());
		lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
	}
	return 1;
}

int LuaConfig::getActiveWindow(lua_State* L) {
	auto* model = HyprModel::current();
	auto* window = WindowTracker::instance()->activeWindow();
	if (model == nullptr || window == nullptr) {
		lua_pushnil(L);
		return 1;
	}
	pushWindow(L, model->client(window));
	return 1;
}

int LuaConfig::getCurrentSubmap(lua_State* L) {
	const auto* self = LuaConfig::self(L);
	const auto& name = self->currentSubmap.isEmpty() ? self->mActiveSubmap : self->currentSubmap;
	lua_pushstring(L, name.toUtf8().constData());
	return 1;
}

int LuaConfig::version(lua_State* L) {
	lua_pushstring(L, "0.55.0");
	return 1;
}

int LuaConfig::notificationCreate(lua_State* L) {
	if (lua_istable(L, 1)) {
		lua_getfield(L, 1, "text");
		qCInfo(logLua).noquote() << "Notification:" << toQString(L, -1);
		lua_pop(L, 1);
	}
	return 0;
}

namespace {

// The table of hl.window_rule and hl.layer_rule: what it matches and what it does.
HyprWindowRule readRule(lua_State* L) {
	const auto scalar = [L](int index) {
		if (lua_isboolean(L, index)) return QString(lua_toboolean(L, index) != 0 ? "true" : "false");
		if (lua_istable(L, index)) return QString();
		return toQString(L, index);
	};
	HyprWindowRule rule;
	lua_pushnil(L);
	while (lua_next(L, 1) != 0) {
		if (lua_type(L, -2) == LUA_TSTRING) {
			const auto key = toQString(L, -2);
			if (key == QStringLiteral("match") && lua_istable(L, -1)) {
				const auto match = lua_absindex(L, -1);
				lua_pushnil(L);
				while (lua_next(L, match) != 0) {
					if (lua_type(L, -2) == LUA_TSTRING) {
						const auto field = toQString(L, -2);
						rule.match.append({lua_istable(L, -1) ? QStringLiteral("unsupported:") + field : field, scalar(-1)});
					}
					lua_pop(L, 1);
				}
			} else if (key != QStringLiteral("name") && key != QStringLiteral("enabled")) {
				rule.effects.append({key, scalar(-1)});
			}
		}
		lua_pop(L, 1);
	}
	return rule;
}

} // namespace

int LuaConfig::windowRule(lua_State* L) {
	auto* self = LuaConfig::self(L);
	if (!lua_istable(L, 1)) {
		self->addError(sourceInfo(L) + QStringLiteral(": hl.window_rule: argument must be a table"));
		return 0;
	}
	self->mWindowRules.append(readRule(L));
	return 0;
}

int LuaConfig::layerRule(lua_State* L) {
	auto* self = LuaConfig::self(L);
	if (!lua_istable(L, 1)) {
		self->addError(sourceInfo(L) + QStringLiteral(": hl.layer_rule: argument must be a table"));
		return 0;
	}
	self->mLayerRules.append(readRule(L));
	return 0;
}

int LuaConfig::workspaceRule(lua_State* L) {
	auto* self = LuaConfig::self(L);
	if (!lua_istable(L, 1)) {
		self->addError(sourceInfo(L) + QStringLiteral(": hl.workspace_rule: argument must be a table"));
		return 0;
	}
	HyprWorkspaceRule rule;
	lua_pushnil(L);
	while (lua_next(L, 1) != 0) {
		if (lua_type(L, -2) == LUA_TSTRING && !lua_istable(L, -1)) {
			const auto key = toQString(L, -2);
			const auto value = lua_isboolean(L, -1) ? QString(lua_toboolean(L, -1) != 0 ? "true" : "false") : toQString(L, -1);
			if (key == QStringLiteral("workspace")) rule.selector = value;
			else rule.effects.append({key, value});
		}
		lua_pop(L, 1);
	}
	if (!rule.selector.isEmpty()) self->mWorkspaceRules.append(rule);
	if (auto* tiling = TilingManager::active()) tiling->relayoutAll();
	return 0;
}

QString LuaConfig::workspaceRuleFor(TrackedWindow* window) const {
	return this->ruleEffectFor(window, QStringLiteral("workspace"));
}

bool LuaConfig::hasRuleEffect(const QString& key) const {
	for (const auto& rule: this->mWindowRules) {
		for (const auto& effect: rule.effects) {
			if (effect.first == key) return true;
		}
	}
	return false;
}

QString LuaConfig::ruleEffectFor(TrackedWindow* window, const QString& key) const {
	if (window == nullptr || this->mWindowRules.isEmpty()) return {};
	auto* tiling = TilingManager::active();
	const HyprWindowFacts facts {
	    .className = window->linuxClass(),
	    .classStandIns = linuxClassStandIns(window->linuxClass()),
	    .title = window->title(),
	    .initialClass = window->initialClass(),
	    .initialClassStandIns = linuxClassStandIns(window->initialClass()),
	    .initialTitle = window->initialTitle(),
	    .floating = tiling != nullptr && !tiling->isTiled(window),
	    .fullscreen = window->fullscreen(),
	};
	return evaluateWindowRules(this->mWindowRules, facts).effects.value(key);
}

int LuaConfig::curve(lua_State* L) {
	auto* self = LuaConfig::self(L);
	const auto error = parseHyprCurve(L, self->mAnimations);
	if (!error.isEmpty()) self->addError(sourceInfo(L) + QStringLiteral(": ") + error);
	return 0;
}

int LuaConfig::animation(lua_State* L) {
	auto* self = LuaConfig::self(L);
	const auto error = parseHyprAnimation(L, self->mAnimations);
	if (!error.isEmpty()) self->addError(sourceInfo(L) + QStringLiteral(": ") + error);
	return 0;
}

int LuaConfig::record(lua_State* L) {
	auto* self = LuaConfig::self(L);
	const auto name = toQString(L, lua_upvalueindex(1));
	if (self->recorded[name]++ == 0) qCInfo(logLua) << "hl." + name << "is not applied on Windows yet";
	return 0;
}

int LuaConfig::dispatcherIndex(lua_State* L) {
	const auto key = toQString(L, 2);
	lua_getfield(L, 1, "__path");
	const auto path = toQString(L, -1) + '.' + key;
	lua_pop(L, 1);
	lua_newtable(L);
	lua_pushstring(L, path.toUtf8().constData());
	lua_setfield(L, -2, "__path");
	luaL_setmetatable(L, DispatcherProxy);
	lua_pushvalue(L, 2);
	lua_pushvalue(L, -2);
	lua_rawset(L, 1);
	return 1;
}

int LuaConfig::dispatcherFactory(lua_State* L) {
	lua_getfield(L, 1, "__path");
	if (lua_gettop(L) == 2) lua_pushnil(L);
	else lua_pushvalue(L, 2);
	lua_pushcclosure(L, LuaConfig::dispatcherCallable, 2);
	return 1;
}

int LuaConfig::dispatcherToString(lua_State* L) {
	lua_getfield(L, 1, "__path");
	return 1;
}

int LuaConfig::dispatcherCallable(lua_State* L) {
	const auto path = toQString(L, lua_upvalueindex(1));
	auto call = callFromArgument(path, L, lua_upvalueindex(2));
	if (path == "hl.dsp.exec_cmd" || path == "hl.dsp.exec") {
		LuaConfig::self(L)->spawn(call.scalar);
	} else if (path == "hl.dsp.submap") {
		LuaConfig::self(L)->enterSubmap(call.scalar);
	} else {
		Dispatcher::instance()->dispatchLua(call);
	}
	return 0;
}

} // namespace qs::windows
