#pragma once

#include <functional>

#include <qhash.h>
#include <qlist.h>
#include <qstring.h>
#include <qstringlist.h>
#include <qtclasshelpermacros.h>

#include "hypr_animations.hpp"
#include "hypr_window_rules.hpp"
#include "hypr_workspace_rules.hpp"

struct lua_State;

namespace qs::windows {

class TrackedWindow;

struct LuaBind {
	QString keys;
	QString description;
	QString submap;
	QString handler;
	QString dispatcher;
	QString argument;
	int function = -1;
	bool release = false;
	bool repeating = false;
	bool locked = false;
	bool ignoreMods = false;
	bool transparent = false;
	bool nonConsuming = false;
	bool mouse = false;
	bool click = false;
	bool drag = false;
	bool longPress = false;
	bool universal = false;
};

class LuaConfig {
public:
	static LuaConfig* instance();
	~LuaConfig();
	Q_DISABLE_COPY_MOVE(LuaConfig);

	[[nodiscard]] static QString configPath();
	void setStartsShell(bool startsShell) { this->mStartsShell = startsShell; }
	bool load();
	void start();
	void reload();
	// Re-reads cached animation timings (scene, fades) after animations:enabled changes.
	void refreshAnimations() const;
	QByteArray evaluate(const QString& code);

	[[nodiscard]] bool loaded() const { return this->state != nullptr; }
	[[nodiscard]] const QList<LuaBind>& binds() const { return this->mBinds; }
	[[nodiscard]] QString workspaceRuleFor(TrackedWindow* window) const;
	[[nodiscard]] QString ruleEffectFor(TrackedWindow* window, const QString& key) const;
	[[nodiscard]] bool hasRuleEffect(const QString& key) const;
	[[nodiscard]] const QList<HyprWorkspaceRule>& workspaceRules() const { return this->mWorkspaceRules; }
	// hl.layer_rule calls in the order they came, from the config and from eval.
	[[nodiscard]] const QList<HyprWindowRule>& layerRules() const { return this->mLayerRules; }
	// Runs after the config is loaded and after each eval: the layer rules may have changed.
	void setLayerRulesChangedCallback(std::function<void()> callback) { this->layerRulesChanged = std::move(callback); }
	[[nodiscard]] const QHash<QString, QString>& environment() const { return this->mEnvironment; }
	[[nodiscard]] const HyprAnimationTree& animations() const { return this->mAnimations; }
	[[nodiscard]] const QStringList& errors() const { return this->mErrors; }
	[[nodiscard]] QString environmentValue(const QString& name) const;

	void invoke(int function);
	void spawn(const QString& command) const;
	void setBindsChangedCallback(std::function<void()> callback) { this->bindsChanged = std::move(callback); }
	void setSubmapHandler(std::function<bool(const QString&)> handler) { this->submapHandler = std::move(handler); }
	[[nodiscard]] const QString& activeSubmap() const { return this->mActiveSubmap; }
	void setActiveSubmap(const QString& name) { this->mActiveSubmap = name; }
	void enterSubmap(const QString& name);

private:
	LuaConfig() = default;

	void close();
	void registerApi();
	void addError(const QString& error);
	bool call(int arguments, const QString& what);
	void emitEvent(const QString& event);

	static LuaConfig* self(lua_State* L);
	static int print(lua_State* L);
	static int osGetenv(lua_State* L);
	static int osExecute(lua_State* L);
	static int safeRequire(lua_State* L);
	static int bind(lua_State* L);
	static int unbind(lua_State* L);
	static int defineSubmap(lua_State* L);
	static int on(lua_State* L);
	static int env(lua_State* L);
	static int execCmd(lua_State* L);
	static int dispatch(lua_State* L);
	static int config(lua_State* L);
	static int getConfig(lua_State* L);
	static int getActiveWorkspace(lua_State* L);
	static int getActiveSpecialWorkspace(lua_State* L);
	static int getWindows(lua_State* L);
	static int getActiveWindow(lua_State* L);
	static int getCurrentSubmap(lua_State* L);
	static int version(lua_State* L);
	static int notificationCreate(lua_State* L);
	static int dispatcherFactory(lua_State* L);
	static int dispatcherIndex(lua_State* L);
	static int dispatcherCallable(lua_State* L);
	static int dispatcherToString(lua_State* L);
	static int record(lua_State* L);
	static int curve(lua_State* L);
	static int animation(lua_State* L);
	static int windowRule(lua_State* L);
	static int layerRule(lua_State* L);
	static int workspaceRule(lua_State* L);
	static bool pushDispatcherFunction(lua_State* L, int index);

	lua_State* state = nullptr;
	bool mStartsShell = false;
	bool started = false;
	bool starting = false;
	QString currentSubmap;
	void actAsHyprland() const;
	QList<LuaBind> mBinds;
	QHash<QString, QString> mEnvironment;
	QHash<QString, QList<int>> events;
	QHash<QString, int> recorded;
	QList<HyprWindowRule> mWindowRules;
	QList<HyprWorkspaceRule> mWorkspaceRules;
	QList<HyprWindowRule> mLayerRules;
	HyprAnimationTree mAnimations;
	QStringList mErrors;
	std::function<void()> bindsChanged;
	std::function<void()> layerRulesChanged;
	std::function<bool(const QString&)> submapHandler;
	QString mActiveSubmap;
};

} // namespace qs::windows
