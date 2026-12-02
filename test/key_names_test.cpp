#include <qtest.h>

#include "key_names.hpp"

using namespace qs::windows::hotkeys;

class KeyNamesTest: public QObject {
	Q_OBJECT;

private slots:
	void end4Combos_data() {
		QTest::addColumn<QString>("keys");
		QTest::addColumn<int>("mods");
		QTest::addColumn<int>("vk");
		QTest::addColumn<int>("lone");
		QTest::addColumn<int>("side");
		QTest::newRow("super tab") << "SUPER + Tab" << int(ModSuper) << int(VK_TAB) << 0 << 0;
		QTest::newRow("super shift s") << "SUPER + SHIFT + S" << int(ModSuper | ModShift) << int('S') << 0 << 0;
		QTest::newRow("ctrl super t") << "CTRL+SUPER+T" << int(ModCtrl | ModSuper) << int('T') << 0 << 0;
		QTest::newRow("print") << "Print" << 0 << int(VK_SNAPSHOT) << 0 << 0;
		QTest::newRow("super 1") << "SUPER + 1" << int(ModSuper) << int('1') << 0 << 0;
		QTest::newRow("volume") << "XF86AudioRaiseVolume" << 0 << int(VK_VOLUME_UP) << 0 << 0;
		QTest::newRow("lone left super") << "SUPER_L" << 0 << 0 << int(ModSuper) << int(VK_LWIN);
		QTest::newRow("lone right super") << "SUPER_R" << 0 << 0 << int(ModSuper) << int(VK_RWIN);
		QTest::newRow("super plus left super") << "SUPER + SUPER_L" << 0 << 0 << int(ModSuper) << int(VK_LWIN);
	}

	void end4Combos() {
		QFETCH(QString, keys);
		QFETCH(int, mods);
		QFETCH(int, vk);
		QFETCH(int, lone);
		QFETCH(int, side);
		KeyCombo combo;
		QString error;
		QVERIFY2(parseKeys(keys, combo, error), qPrintable(error));
		QCOMPARE(int(combo.mods), mods);
		QCOMPARE(int(combo.vk), vk);
		QCOMPARE(int(combo.lone), lone);
		QCOMPARE(int(combo.side), side);
	}

	void rejectedCombos_data() {
		QTest::addColumn<QString>("keys");
		QTest::newRow("ctrl alt delete") << "CTRL + ALT + Delete";
		QTest::newRow("two keys") << "SUPER + A + B";
		QTest::newRow("modifiers only") << "SUPER + SHIFT";
		QTest::newRow("unknown") << "SUPER + mouse_down";
		QTest::newRow("empty part") << "SUPER + ";
	}

	void rejectedCombos() {
		QFETCH(QString, keys);
		KeyCombo combo;
		QString error;
		QVERIFY(!parseKeys(keys, combo, error));
		QVERIFY(!error.isEmpty());
	}
};

QTEST_GUILESS_MAIN(KeyNamesTest)
#include "key_names_test.moc"
