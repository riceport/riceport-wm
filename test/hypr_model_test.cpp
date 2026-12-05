#include "output_names.hpp"
#include <algorithm>

#include <qguiapplication.h>
#include <qjsonarray.h>
#include <qjsondocument.h>
#include <qjsonobject.h>
#include <qscreen.h>
#include <qtest.h>

#include "hypr_model.hpp"
#include "shell_bridge.hpp"
#include "virtual_desktops.hpp"

using qs::windows::HyprModel;

namespace {

class SilentBridge final: public qs::windows::ShellBridge {
public:
	void noteWindowExe(const QString&, const QString&) override {}
	bool isShellWindow(HWND) override { return false; }
	void triggerGlobal(const QString&) override {}
	void exec(const QString&) override {}
	void screenZoom(const QString&) override {}
	void submap(const QString&) override {}
	void publishEvent(const QByteArray&, const QByteArray&) override {}
	void spawn(const QString&, const QHash<QString, QString>&, bool) override {}
	int run(const QString&, const QHash<QString, QString>&) override { return 0; }
	QString environmentValue(const QString&) override { return {}; }
};

}

class HyprModelTest: public QObject {
	Q_OBJECT;

private slots:
	void initTestCase() { qs::windows::ShellBridge::install(new SilentBridge()); }

	void requestsAreSplitLikeHyprctl() {
		auto single = HyprModel::split(QStringLiteral("j/clients"));
		QCOMPARE(single.size(), 1);
		QCOMPARE(single[0].text, QStringLiteral("clients"));
		QVERIFY(single[0].json);

		auto plain = HyprModel::split(QStringLiteral("dispatch exec foo/bar"));
		QCOMPARE(plain.size(), 1);
		QCOMPARE(plain[0].text, QStringLiteral("dispatch exec foo/bar"));
		QVERIFY(!plain[0].json);

		auto batch = HyprModel::split(QStringLiteral("[[BATCH]]j/monitors;keyword a b\\;c; j/layers"));
		QCOMPARE(batch.size(), 3);
		QCOMPARE(batch[0].text, QStringLiteral("monitors"));
		QVERIFY(batch[0].json);
		QCOMPARE(batch[1].text, QStringLiteral("keyword a b;c"));
		QVERIFY(!batch[1].json);
		QCOMPARE(batch[2].text, QStringLiteral("layers"));
	}

	void monitorsMatchQtScreens() {
		HyprModel model({});
		const auto monitors = QJsonDocument::fromJson(*model.answer({.text = QStringLiteral("monitors"), .json = true})).array();
		const auto screens = QGuiApplication::screens();
		QCOMPARE(monitors.size(), screens.size());
		for (qsizetype i = 0; i < screens.size(); ++i) {
			const auto monitor = monitors[i].toObject();
			QCOMPARE(monitor.value("name").toString(), riceport::outputs::name(screens[i]));
			QCOMPARE(monitor.value("id").toInt(), i);
			QCOMPARE(monitor.value("reserved").toArray().size(), 4);
		}
		auto focused = 0;
		for (const auto& monitor: monitors) focused += monitor.toObject().value("focused").toBool() ? 1 : 0;
		QCOMPARE(focused, 1);
	}

	void activeWorkspaceIsTheShownDesktop() {
		HyprModel model({});
		const auto shown = qs::windows::VirtualDesktops::instance()->shownIndex();
		const auto active = QJsonDocument::fromJson(*model.answer({.text = QStringLiteral("activeworkspace"), .json = true})).object();
		QCOMPARE(active.value("id").toInt(), static_cast<int>(shown + 1));
		const auto workspaces = QJsonDocument::fromJson(*model.answer({.text = QStringLiteral("workspaces"), .json = true})).array();
		auto found = false;
		auto last = 0;
		for (const auto& entry: workspaces) {
			const auto id = entry.toObject().value("id").toInt();
			QVERIFY(id > last);
			last = id;
			found = found || id == shown + 1;
		}
		QVERIFY(found);
	}

	void clientsAreAValidHyprlandList() {
		HyprModel model({});
		const auto clients = QJsonDocument::fromJson(*model.answer({.text = QStringLiteral("clients"), .json = true}));
		QVERIFY(clients.isArray());
		QList<int> history;
		for (const auto& entry: clients.array()) {
			const auto client = entry.toObject();
			QVERIFY(client.value("address").toString().startsWith("0x"));
			QCOMPARE(client.value("at").toArray().size(), 2);
			QCOMPARE(client.value("size").toArray().size(), 2);
			QVERIFY(client.value("workspace").toObject().contains("id"));
			history.append(client.value("focusHistoryID").toInt());
		}
		std::ranges::sort(history);
		for (qsizetype i = 0; i < history.size(); ++i) QCOMPARE(history[i], i);
	}

	void devicesListTheMainKeyboardWithItsLayouts() {
		HyprModel model({});
		const auto devices = QJsonDocument::fromJson(*model.answer({.text = QStringLiteral("devices"), .json = true})).object();
		const auto keyboards = devices.value("keyboards").toArray();
		QCOMPARE(keyboards.size(), 1);
		const auto keyboard = keyboards[0].toObject();
		QVERIFY(keyboard.value("main").toBool());
		QVERIFY(!keyboard.value("layout").toString().isEmpty());
		QVERIFY(!keyboard.value("active_keymap").toString().isEmpty());
		const auto codes = keyboard.value("layout").toString().split(u',');
		QVERIFY(keyboard.value("active_layout_index").toInt() < codes.size());
	}

	void shellRequestsAreLeftForTheShell() {
		HyprModel model({});
		QVERIFY(!model.answer({.text = QStringLiteral("layers"), .json = true}).has_value());
		QVERIFY(!model.answer({.text = QStringLiteral("hyprsunset temperature")}).has_value());
		QVERIFY(!model.answer({.text = QStringLiteral("globalshortcuts"), .json = true}).has_value());
		QCOMPARE(*model.answer({.text = QStringLiteral("binds"), .json = true}), QByteArray("[]"));
	}
};

QTEST_MAIN(HyprModelTest)
#include "hypr_model_test.moc"
