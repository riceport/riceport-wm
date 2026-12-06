#include "hypr_animations.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
}

namespace qs::windows {

namespace {

QString text(lua_State* L, int index) {
	size_t length = 0;
	const auto* value = lua_tolstring(L, index, &length);
	return value == nullptr ? QString() : QString::fromUtf8(value, static_cast<qsizetype>(length));
}

bool stringField(lua_State* L, int table, const char* name, QString& out, QString& error) {
	lua_getfield(L, table, name);
	const auto type = lua_type(L, -1);
	if (type == LUA_TNIL) {
		lua_pop(L, 1);
		return false;
	}
	if (type != LUA_TSTRING) error = QStringLiteral("field \"%1\": expected a string").arg(QString::fromLatin1(name));
	else out = text(L, -1);
	lua_pop(L, 1);
	return true;
}

QString springField(lua_State* L, int table, const char* name, const char* fallback, float& out) {
	lua_getfield(L, table, name);
	if (lua_isnil(L, -1) && fallback != nullptr) {
		lua_pop(L, 1);
		lua_getfield(L, table, fallback);
	}
	if (lua_isnumber(L, -1) == 0) {
		lua_pop(L, 1);
		return QStringLiteral("%1 expects a number").arg(QString::fromLatin1(name));
	}
	out = static_cast<float>(lua_tonumber(L, -1));
	lua_pop(L, 1);
	if (out <= 0.5F) return QStringLiteral("%1 expects a number >= 0.5").arg(QString::fromLatin1(name));
	return {};
}

} // namespace

QString parseHyprCurve(lua_State* L, HyprAnimationTree& tree) {
	if (lua_type(L, 1) != LUA_TSTRING) return QStringLiteral("hl.curve: first argument (name) must be a string");
	const auto name = text(L, 1);
	if (!lua_istable(L, 2))
		return QStringLiteral("hl.curve: second argument must be a table, e.g. { type = \"bezier\", points = { {0, 0}, {1, 1} } }");

	const auto prefix = QStringLiteral("hl.curve(\"%1\"): ").arg(name);
	QString type;
	QString error;
	stringField(L, 2, "type", type, error);
	if (!error.isEmpty()) return prefix + error;

	if (type == QStringLiteral("bezier")) {
		lua_getfield(L, 2, "points");
		if (!lua_istable(L, -1)) {
			lua_pop(L, 1);
			return prefix + QStringLiteral("missing or invalid \"points\" field, expected a table of two points");
		}
		const auto points = lua_gettop(L);
		if (luaL_len(L, points) != 2) {
			lua_pop(L, 1);
			return prefix + QStringLiteral("\"points\" must contain exactly 2 points");
		}
		double coords[4] = {};
		for (int pt = 1; pt <= 2; ++pt) {
			lua_rawgeti(L, points, pt);
			if (!lua_istable(L, -1) || luaL_len(L, -1) != 2) {
				lua_pop(L, 2);
				return prefix + QStringLiteral("point %1 must be a table of 2 numbers").arg(pt);
			}
			const auto point = lua_gettop(L);
			for (int comp = 0; comp < 2; ++comp) {
				lua_rawgeti(L, point, comp + 1);
				const auto ok = lua_isnumber(L, -1) != 0;
				const auto value = lua_tonumber(L, -1);
				lua_pop(L, 1);
				if (!ok || value < -1.0 || value > 2.0) {
					lua_pop(L, 2);
					return prefix + QStringLiteral("point %1[%2]: expected a number between -1 and 2").arg(pt).arg(comp + 1);
				}
				coords[((pt - 1) * 2) + comp] = value;
			}
			lua_pop(L, 1);
		}
		lua_pop(L, 1);
		tree.addBezier(name, {coords[0], coords[1]}, {coords[2], coords[3]});
		return {};
	}

	if (type == QStringLiteral("spring")) {
		HyprSpring spring;
		for (const auto& result: {springField(L, 2, "stiffness", nullptr, spring.stiffness),
		                          springField(L, 2, "damping", "dampening", spring.damping),
		                          springField(L, 2, "mass", nullptr, spring.mass)})
		{
			if (!result.isEmpty()) return prefix + result;
		}
		tree.addSpring(name, spring);
		return {};
	}

	return prefix + QStringLiteral("unknown curve type \"%1\", expected \"bezier\" or \"spring\"").arg(type);
}

QString parseHyprAnimation(lua_State* L, HyprAnimationTree& tree) {
	if (!lua_istable(L, 1))
		return QStringLiteral("hl.animation: expected a table, e.g. { leaf = \"global\", enabled = true, speed = 5, bezier = \"default\" }");

	QString leaf;
	QString error;
	stringField(L, 1, "leaf", leaf, error);
	if (!error.isEmpty()) return QStringLiteral("hl.animation: ") + error;
	if (!tree.hasLeaf(leaf)) return QStringLiteral("hl.animation: no such animation leaf \"%1\"").arg(leaf);

	const auto prefix = QStringLiteral("hl.animation(\"%1\"): ").arg(leaf);

	lua_getfield(L, 1, "enabled");
	const auto enabled = lua_isnil(L, -1) || lua_toboolean(L, -1) != 0;
	lua_pop(L, 1);
	if (!enabled) return tree.setAnimation(leaf, false, 1.F, {}, {});

	lua_getfield(L, 1, "speed");
	const auto speedOk = lua_isnumber(L, -1) != 0;
	const auto speed = static_cast<float>(lua_tonumber(L, -1));
	lua_pop(L, 1);
	if (!speedOk || speed > 100.F) return prefix + QStringLiteral("field \"speed\": expected a number up to 100");

	QString curve;
	QString spring;
	if (stringField(L, 1, "bezier", curve, error)) {
		if (!error.isEmpty()) return prefix + error;
	} else if (stringField(L, 1, "spring", spring, error)) {
		if (!error.isEmpty()) return prefix + error;
		curve = QStringLiteral("spring:") + spring;
	} else {
		return prefix + QStringLiteral("bezier or spring is required");
	}

	QString style;
	stringField(L, 1, "style", style, error);
	if (!error.isEmpty()) return prefix + error;

	const auto result = tree.setAnimation(leaf, true, speed, curve, style);
	return result.isEmpty() ? QString() : prefix + result;
}

} // namespace qs::windows
