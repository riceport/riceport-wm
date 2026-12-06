#include <qfile.h>
#include <qobject.h>
#include <qstringlist.h>
#include <qtest.h>
#include <qtestcase.h>

#include "hypr_animations.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

using qs::windows::HyprAnimationTree;
using qs::windows::HyprBezier;
using qs::windows::HyprSpring;
using qs::windows::HyprSpringStep;

namespace {

struct Loaded {
	HyprAnimationTree tree;
	QStringList errors;
};

int callCurve(lua_State* L) {
	auto* loaded = static_cast<Loaded*>(lua_touserdata(L, lua_upvalueindex(1)));
	const auto error = qs::windows::parseHyprCurve(L, loaded->tree);
	if (!error.isEmpty()) loaded->errors.append(error);
	return 0;
}

int callAnimation(lua_State* L) {
	auto* loaded = static_cast<Loaded*>(lua_touserdata(L, lua_upvalueindex(1)));
	const auto error = qs::windows::parseHyprAnimation(L, loaded->tree);
	if (!error.isEmpty()) loaded->errors.append(error);
	return 0;
}

int ignore(lua_State* /*L*/) { return 0; }

void loadInto(Loaded& loaded, const QByteArray& chunk) {
	auto* L = luaL_newstate();
	luaL_openlibs(L);
	lua_newtable(L);
	lua_pushlightuserdata(L, &loaded);
	lua_pushcclosure(L, callCurve, 1);
	lua_setfield(L, -2, "curve");
	lua_pushlightuserdata(L, &loaded);
	lua_pushcclosure(L, callAnimation, 1);
	lua_setfield(L, -2, "animation");
	lua_pushcfunction(L, ignore);
	lua_setfield(L, -2, "config");
	lua_setglobal(L, "hl");
	if (luaL_loadbuffer(L, chunk.constData(), chunk.size(), "test") != LUA_OK || lua_pcall(L, 0, 0, 0) != LUA_OK)
		loaded.errors.append(QString::fromUtf8(lua_tostring(L, -1)));
	lua_close(L);
}

void loadFile(Loaded& loaded, const QString& name) {
	QFile file(QStringLiteral(RICEPORT_TEST_DATA "/") + name);
	QVERIFY(file.open(QIODevice::ReadOnly));
	loadInto(loaded, file.readAll());
}

float referenceCurve(double x1, double y1, double x2, double y2, double x) {
	const auto axis = [](double a, double b, double t) { return 3 * t * (1 - t) * (1 - t) * a + 3 * t * t * (1 - t) * b + t * t * t; };
	double lo = 0;
	double hi = 1;
	for (int i = 0; i < 60; ++i) {
		const auto mid = (lo + hi) / 2;
		if (axis(x1, x2, mid) < x) lo = mid;
		else hi = mid;
	}
	return static_cast<float>(axis(y1, y2, (lo + hi) / 2));
}

} // namespace

class HyprAnimationsTest: public QObject {
	Q_OBJECT

private slots:
	static void defaultsMatchHyprland() {
		const HyprAnimationTree tree;
		const auto global = tree.animation(QStringLiteral("global"));
		QCOMPARE(global.durationMs(), 800.0);
		QCOMPARE(global.curve, QStringLiteral("default"));
		QVERIFY(global.enabled);
		QCOMPARE(tree.animation(QStringLiteral("specialWorkspaceOut")).source, QStringLiteral("global"));
		QVERIFY(!tree.animation(QStringLiteral("borderangle")).enabled);
		QCOMPARE(tree.animation(QStringLiteral("__internal_fadeCTM")).curve, QStringLiteral("linear"));
		QCOMPARE(tree.leaves().size(), 35);
	}

	static void childKeepsItsOwnValuesWhenParentChangesLater() {
		HyprAnimationTree tree;
		QVERIFY(tree.setAnimation(QStringLiteral("windowsIn"), true, 3.F, QStringLiteral("linear"), QStringLiteral("popin 80%")).isEmpty());
		QVERIFY(tree.setAnimation(QStringLiteral("windows"), true, 6.F, QStringLiteral("default"), QStringLiteral("slide")).isEmpty());
		QCOMPARE(tree.animation(QStringLiteral("windowsIn")).durationMs(), 300.0);
		QCOMPARE(tree.animation(QStringLiteral("windowsIn")).style, QStringLiteral("popin 80%"));
		QCOMPARE(tree.animation(QStringLiteral("windowsOut")).durationMs(), 600.0);
		QCOMPARE(tree.animation(QStringLiteral("windowsOut")).style, QStringLiteral("slide"));
		QCOMPARE(tree.animation(QStringLiteral("windowsOut")).source, QStringLiteral("windows"));
	}

	static void disablingReachesChildren() {
		HyprAnimationTree tree;
		QVERIFY(tree.setAnimation(QStringLiteral("global"), false, 0.F, {}, {}).isEmpty());
		QVERIFY(!tree.animation(QStringLiteral("fadeLayersIn")).enabled);
		QCOMPARE(tree.progress(QStringLiteral("fadeLayersIn"), 0.0), 1.F);
	}

	static void rejectsWhatHyprlandRejects() {
		HyprAnimationTree tree;
		QVERIFY(!tree.setAnimation(QStringLiteral("nope"), true, 1.F, QStringLiteral("default"), {}).isEmpty());
		QVERIFY(!tree.setAnimation(QStringLiteral("windows"), true, 1.F, QStringLiteral("missing"), {}).isEmpty());
		QVERIFY(!tree.setAnimation(QStringLiteral("windows"), true, 0.F, QStringLiteral("default"), {}).isEmpty());
		QVERIFY(!tree.setAnimation(QStringLiteral("workspaces"), true, 1.F, QStringLiteral("default"), QStringLiteral("popin")).isEmpty());
		QVERIFY(!tree.setAnimation(QStringLiteral("fade"), true, 1.F, QStringLiteral("default"), QStringLiteral("slide")).isEmpty());
		QCOMPARE(tree.animation(QStringLiteral("windows")).source, QStringLiteral("global"));

		Loaded loaded;
		loadInto(loaded, "hl.animation({ leaf = 'windows', speed = 2, bezier = 'later' })\n"
		                 "hl.curve('later', { type = 'bezier', points = { {0, 0}, {1, 1} } })\n"
		                 "hl.curve('bad', { type = 'bezier', points = { {0, 3}, {1, 1} } })\n"
		                 "hl.curve('weak', { type = 'spring', stiffness = 0.2, damping = 10, mass = 1 })");
		QCOMPARE(loaded.errors.size(), 3);
		QVERIFY(loaded.tree.hasBezier(QStringLiteral("later")));
		QVERIFY(!loaded.tree.hasBezier(QStringLiteral("bad")));
		QVERIFY(!loaded.tree.hasSpring(QStringLiteral("weak")));
	}

	static void springsAreReadAndSettle() {
		Loaded loaded;
		loadInto(loaded, "hl.curve('bouncy', { type = 'spring', stiffness = 200, dampening = 12, mass = 1 })\n"
		                 "hl.animation({ leaf = 'windowsMove', speed = 4, spring = 'bouncy' })");
		QVERIFY2(loaded.errors.isEmpty(), qPrintable(loaded.errors.join('\n')));
		const auto anim = loaded.tree.animation(QStringLiteral("windowsMove"));
		QVERIFY(anim.spring());
		const auto spring = loaded.tree.spring(anim.springName());
		QCOMPARE(spring.damping, 12.F);

		HyprSpringStep step;
		auto overshoot = false;
		for (int i = 0; i < 600 && !step.finished; ++i) {
			step = HyprAnimationTree::advanceSpring(step, spring, 1.0 / 120.0);
			overshoot = overshoot || step.value > 1.F;
		}
		QVERIFY(step.finished);
		QVERIFY(overshoot);
		QCOMPARE(step.value, 1.F);
	}

	static void bezierMatchesExactCurve() {
		const HyprBezier menuDecel({0.1, 1}, {0, 1});
		const HyprBezier expressive({0.42, 1.67}, {0.21, 0.90});
		for (int i = 1; i < 100; ++i) {
			const auto x = static_cast<float>(i) / 100.F;
			QVERIFY(qAbs(menuDecel.at(x) - referenceCurve(0.1, 1, 0, 1, x)) < 0.01F);
			QVERIFY(qAbs(expressive.at(x) - referenceCurve(0.42, 1.67, 0.21, 0.90, x)) < 0.01F);
		}
		QCOMPARE(menuDecel.at(0.F), 0.F);
		QCOMPARE(menuDecel.at(1.F), 1.F);
	}

	static void end4() {
		Loaded loaded;
		loadFile(loaded, QStringLiteral("end4_animations.lua"));
		QVERIFY2(loaded.errors.isEmpty(), qPrintable(loaded.errors.join('\n')));
		const auto& tree = loaded.tree;

		const auto check = [&tree](const char* leaf, double ms, const char* curve, const char* style) {
			const auto anim = tree.animation(QString::fromLatin1(leaf));
			QVERIFY2(qAbs(anim.durationMs() - ms) < 0.01, leaf);
			QCOMPARE(anim.curve, QString::fromLatin1(curve));
			QCOMPARE(anim.style, QString::fromLatin1(style));
		};

		check("workspaces", 700, "menu_decel", "slide");
		check("workspacesIn", 700, "menu_decel", "slide");
		check("specialWorkspace", 700, "menu_decel", "slide");
		check("specialWorkspaceIn", 280, "emphasizedDecel", "slidevert");
		check("specialWorkspaceOut", 120, "emphasizedAccel", "slidevert");
		check("windowsIn", 300, "emphasizedDecel", "popin 80%");
		check("windowsOut", 200, "emphasizedDecel", "popin 90%");
		check("windowsMove", 300, "emphasizedDecel", "slide");
		check("fadeSwitch", 800, "default", "");
		check("fadeDim", 800, "default", "");
		check("fadeIn", 300, "emphasizedDecel", "");
		check("layersIn", 270, "emphasizedDecel", "popin 93%");
		check("layersOut", 240, "menu_accel", "popin 94%");
		check("fadeLayersIn", 50, "menu_decel", "");
		check("fadeLayersOut", 270, "stall", "");
		check("border", 1000, "emphasizedDecel", "");

		QCOMPARE(tree.progress(QStringLiteral("workspaces"), 350.0), tree.bezier(QStringLiteral("menu_decel")).at(0.5F));
		QCOMPARE(tree.progress(QStringLiteral("workspaces"), 700.0), 1.F);
	}

	static void caelestia() {
		Loaded loaded;
		loadFile(loaded, QStringLiteral("caelestia_animations.lua"));
		QVERIFY2(loaded.errors.isEmpty(), qPrintable(loaded.errors.join('\n')));
		const auto& tree = loaded.tree;

		const auto check = [&tree](const char* leaf, double ms, const char* curve, const char* style) {
			const auto anim = tree.animation(QString::fromLatin1(leaf));
			QVERIFY2(qAbs(anim.durationMs() - ms) < 0.01, leaf);
			QCOMPARE(anim.curve, QString::fromLatin1(curve));
			QCOMPARE(anim.style, QString::fromLatin1(style));
		};

		check("workspaces", 500, "standard", "");
		check("specialWorkspaceIn", 400, "specialWorkSwitch", "slidefadevert 15%");
		check("specialWorkspaceOut", 400, "specialWorkSwitch", "slidefadevert 15%");
		check("windowsIn", 500, "emphasizedDecel", "");
		check("windowsOut", 300, "emphasizedAccel", "");
		check("windowsMove", 600, "standard", "");
		check("fadeSwitch", 600, "standard", "");
		check("fadeDim", 600, "standard", "");
		check("fadeLayersIn", 500, "standard", "");
		check("layersIn", 500, "emphasizedDecel", "slide");
		check("layersOut", 400, "emphasizedAccel", "slide");
		check("border", 600, "standard", "");
	}
};

QTEST_GUILESS_MAIN(HyprAnimationsTest)
#include "hypr_animations_test.moc"
