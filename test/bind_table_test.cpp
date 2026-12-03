#include <qtest.h>

#include "bind_table.hpp"
#include "key_names.hpp"

using qs::windows::BindAction;
using qs::windows::BindPhase;
using qs::windows::BindSpec;
using qs::windows::BindTable;
using qs::windows::hotkeys::HookTrigger;

namespace {

BindSpec lua(const QString& keys, int function, bool release = false, bool repeat = false) {
	return {.keys = keys, .function = function, .release = release, .repeat = repeat};
}

BindSpec global(const QString& keys, const QString& name, bool release = false) {
	return {.keys = keys, .global = name, .release = release};
}

BindAction invoke(int function) { return {.kind = BindAction::Invoke, .function = function}; }
BindAction pressed(const QString& name) { return {.kind = BindAction::GlobalPress, .global = name}; }
BindAction released(const QString& name) { return {.kind = BindAction::GlobalRelease, .global = name}; }

}

class BindTableTest: public QObject {
	Q_OBJECT;

private slots:
	void sameKeysShareOneTrigger() {
		BindTable table;
		QCOMPARE(table.load({lua("SUPER + Q", 1), lua("SUPER + Q", 2), lua("SUPER + W", 3)}, {}), 0);
		QCOMPARE(table.triggers().size(), 2);
		QCOMPARE(table.fire(0, BindPhase::Press), (QList<BindAction> {invoke(1), invoke(2)}));
	}

	void pressBindsRunOnPressOnly() {
		BindTable table;
		table.load({lua("SUPER + Q", 1)}, {});
		QCOMPARE(table.fire(0, BindPhase::Press), QList<BindAction> {invoke(1)});
		QVERIFY(table.fire(0, BindPhase::Repeat).isEmpty());
		QVERIFY(table.fire(0, BindPhase::Release).isEmpty());
	}

	void repeatingBindsRunWhileHeld() {
		BindTable table;
		table.load({lua("SUPER + Minus", 1, false, true)}, {});
		QVERIFY(table.triggers().first().repeat);
		QCOMPARE(table.fire(0, BindPhase::Repeat), QList<BindAction> {invoke(1)});
	}

	void releaseBindsRunOnRelease() {
		BindTable table;
		table.load({lua("SUPER + Q", 1, true)}, {});
		QVERIFY(table.fire(0, BindPhase::Press).isEmpty());
		QCOMPARE(table.fire(0, BindPhase::Release), QList<BindAction> {invoke(1)});
	}

	void loneSuperOnReleaseIsATap() {
		BindTable table;
		table.load({lua("SUPER + SUPER_L", 1, true)}, {});
		QCOMPARE(table.triggers().first().kind, HookTrigger::Tap);
		QCOMPARE(table.fire(0, BindPhase::Tap), QList<BindAction> {invoke(1)});
	}

	void loneSuperOnPressIsAHold() {
		BindTable table;
		table.load({global("SUPER + SUPER_L", "quickshell:workspaceNumber")}, {});
		QCOMPARE(table.triggers().first().kind, HookTrigger::Hold);
		QCOMPARE(table.fire(0, BindPhase::Press), QList<BindAction> {pressed("quickshell:workspaceNumber")});
		QCOMPARE(table.fire(0, BindPhase::Release), QList<BindAction> {released("quickshell:workspaceNumber")});
	}

	void releaseGlobalsPressAndReleaseTogether() {
		BindTable table;
		table.load({global("SUPER + V", "quickshell:clipboard", true)}, {});
		QVERIFY(table.fire(0, BindPhase::Press).isEmpty());
		QCOMPARE(table.fire(0, BindPhase::Release), (QList<BindAction> {pressed("quickshell:clipboard"), released("quickshell:clipboard")}));
	}

	void onlyTheActiveSubmapListens() {
		auto vm = lua("SUPER + ALT + F1", 1);
		vm.submap = "virtual-machine";
		vm.universal = true;
		auto inside = lua("SUPER + Q", 2);
		inside.submap = "virtual-machine";
		const QList<BindSpec> specs {lua("SUPER + W", 3), vm, inside};

		BindTable table;
		table.load(specs, {});
		QCOMPARE(table.binds().size(), 2);
		QCOMPARE(table.binds().at(0).function, 3);
		QCOMPARE(table.binds().at(1).function, 1);

		table.load(specs, "virtual-machine");
		QCOMPARE(table.binds().size(), 2);
		QCOMPARE(table.binds().at(0).function, 1);
		QCOMPARE(table.binds().at(1).function, 2);
	}

	void mouseBindsGetTheirOwnTriggers() {
		BindTable table;
		QCOMPARE(table.load({lua("SUPER + mouse_down", 1), lua("SUPER + mouse_up", 2), lua("SUPER + Q", 3)}, {}), 0);
		QCOMPARE(table.triggers().size(), 3);
		QCOMPARE(int(table.triggers().at(0).mouse), int(qs::windows::hotkeys::WheelDown));
		QCOMPARE(int(table.triggers().at(1).mouse), int(qs::windows::hotkeys::WheelUp));
		QCOMPARE(int(table.triggers().at(2).mouse), 0);
		QCOMPARE(table.fire(1, BindPhase::Press), QList<BindAction> {invoke(2)});
	}

	void unknownKeysAreCounted() {
		BindTable table;
		QCOMPARE(table.load({lua("XF86MonBrightnessUp", 1), lua("SUPER + Q", 2)}, {}), 1);
		QCOMPARE(table.binds().size(), 1);
	}
};

QTEST_GUILESS_MAIN(BindTableTest)
#include "bind_table_test.moc"
