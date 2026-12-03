#include <qjsonobject.h>
#include <qtest.h>

#include "hypr_binds.hpp"

using qs::windows::LuaBind;
using qs::windows::hypr::bindObject;

class HyprBindsTest: public QObject {
	Q_OBJECT;

private slots:
	void modifiersBecomeHyprlandMask() {
		LuaBind bind;
		bind.keys = "CTRL + SUPER + SHIFT + T";
		bind.description = "Window: Toggle";
		bind.dispatcher = "hl.dsp.window.float";
		const auto object = bindObject(bind);
		QCOMPARE(object.value("modmask").toInt(), (1 << 2) | (1 << 6) | (1 << 0));
		QCOMPARE(object.value("key").toString(), QString("T"));
		QCOMPARE(object.value("dispatcher").toString(), QString("window.float"));
		QVERIFY(object.value("has_description").toBool());
	}

	void loneModifierIsTheKey() {
		LuaBind bind;
		bind.keys = "SUPER + SUPER_L";
		bind.release = true;
		const auto object = bindObject(bind);
		QCOMPARE(object.value("modmask").toInt(), 1 << 6);
		QCOMPARE(object.value("key").toString(), QString("SUPER_L"));
		QVERIFY(object.value("release").toBool());
	}

	void keycodesFillKeycode() {
		LuaBind bind;
		bind.keys = "SUPER + code:10";
		const auto object = bindObject(bind);
		QCOMPARE(object.value("key").toString(), QString());
		QCOMPARE(object.value("keycode").toInt(), 10);
	}

	void luaFunctionsUseTheirHandler() {
		LuaBind bind;
		bind.keys = "SUPER + ALT + F1";
		bind.handler = "function: 0x1234";
		bind.submap = "virtual-machine";
		bind.universal = true;
		const auto object = bindObject(bind);
		QCOMPARE(object.value("dispatcher").toString(), QString("function: 0x1234"));
		QCOMPARE(object.value("submap").toString(), QString("virtual-machine"));
		QVERIFY(object.value("submap_universal").toBool());
	}
};

QTEST_GUILESS_MAIN(HyprBindsTest)
#include "hypr_binds_test.moc"
