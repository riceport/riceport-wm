#include <qcbormap.h>
#include <qcoreapplication.h>
#include <qcborvalue.h>
#include <qlocalsocket.h>
#include <qlist.h>
#include <qsignalspy.h>
#include <qtest.h>
#include <qthread.h>
#include <quuid.h>
#include <windows.h>

#include "state_channel.hpp"

namespace state = riceport::state;

namespace {

QString uniqueName() { return QStringLiteral("riceport-state-test-") + QUuid::createUuid().toString(QUuid::WithoutBraces); }

QCborMap message(const char* type, qint64 value = 0) {
	return {{QStringLiteral("t"), QString::fromLatin1(type)}, {QStringLiteral("v"), value}};
}

}

class StateChannelTest: public QObject {
	Q_OBJECT;

private slots:
	void framesSurviveSplitsAndJoins() {
		const auto a = state::FrameReader::encode(message("a", 1));
		const auto b = state::FrameReader::encode(message("b", 2));
		const auto stream = a + b;
		state::FrameReader reader;
		QList<QCborMap> out;
		for (const auto byte: stream) {
			reader.append(QByteArray(1, byte));
			QCborMap next;
			while (reader.next(next)) out.append(next);
		}
		QCOMPARE(out.size(), 2);
		QCOMPARE(out[0], message("a", 1));
		QCOMPARE(out[1], message("b", 2));
	}

	void messagesTravelBothWays() {
		const auto name = uniqueName();
		QList<QCborMap> atServer;
		QList<QCborMap> atClient;
		state::Server server([&](const QCborMap& m) { atServer.append(m); }, {});
		QVERIFY(server.listen(name));
		QObject::connect(&server, &state::Server::clientConnected, &server, [&]() { server.send(message("hello")); });

		state::Client client(name, [&](const QCborMap& m) { atClient.append(m); });
		QTRY_VERIFY(client.isConnected());
		for (qint64 i = 0; i < 500; ++i) client.send(message("cmd", i));
		QTRY_COMPARE(atServer.size(), 500);
		QCOMPARE(atServer.last(), message("cmd", 499));
		QTRY_COMPARE(atClient.size(), 1);
		QCOMPARE(atClient.first(), message("hello"));
		QCOMPARE(server.clientProcessId(), static_cast<quint32>(QCoreApplication::applicationPid()));
	}

	void commandsWaitUntilTheManagerExists() {
		const auto name = uniqueName();
		QList<QCborMap> atServer;
		state::Client client(name, {});
		client.send(message("early", 1));
		client.send(message("early", 2));
		QVERIFY(!client.isConnected());
		QCOMPARE(client.query(message("q")), QByteArray("window manager not connected"));

		state::Server server([&](const QCborMap& m) { atServer.append(m); }, {});
		QVERIFY(server.listen(name));
		QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 5000);
		QTRY_COMPARE(atServer.size(), 2);
		QCOMPARE(atServer[0], message("early", 1));
		QCOMPARE(atServer[1], message("early", 2));
	}

	void queriesAreAnsweredAndKeepOrder() {
		const auto name = uniqueName();
		QThread thread;
		auto* server = new state::Server(
		    {},
		    [](const QCborMap& m) { return QByteArray("answer ") + QByteArray::number(m.value(QStringLiteral("v")).toInteger()); }
		);
		server->moveToThread(&thread);
		QObject::connect(&thread, &QThread::finished, server, &QObject::deleteLater);
		QObject::connect(server, &state::Server::clientConnected, server, [server]() {
			server->send(message("before", 1));
			server->send(message("before", 2));
		});
		thread.start();
		bool listening = false;
		QMetaObject::invokeMethod(server, [&]() { listening = server->listen(name); }, Qt::BlockingQueuedConnection);
		QVERIFY(listening);

		QList<QCborMap> atClient;
		state::Client client(name, [&](const QCborMap& m) { atClient.append(m); });
		QTRY_VERIFY(client.isConnected());
		QThread::msleep(100);
		QCOMPARE(client.query(message("q", 7)), QByteArray("answer 7"));
		QCOMPARE(client.query(message("q", 8)), QByteArray("answer 8"));
		QTRY_COMPARE(atClient.size(), 2);
		QCOMPARE(atClient[0], message("before", 1));
		QCOMPARE(atClient[1], message("before", 2));

		thread.quit();
		thread.wait();
	}

	void queriesKeepAnsweringWindowsWhileWaiting() {
		const auto name = uniqueName();
		auto* probe = CreateWindowExW(0, L"STATIC", L"probe", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
		QVERIFY(probe != nullptr);
		QThread thread;
		auto* server = new state::Server({}, [probe](const QCborMap&) {
			wchar_t title[16] {};
			SendMessageW(probe, WM_GETTEXT, 16, reinterpret_cast<LPARAM>(title));
			return QString::fromWCharArray(title).toUtf8();
		});
		server->moveToThread(&thread);
		QObject::connect(&thread, &QThread::finished, server, &QObject::deleteLater);
		thread.start();
		bool listening = false;
		QMetaObject::invokeMethod(server, [&]() { listening = server->listen(name); }, Qt::BlockingQueuedConnection);
		QVERIFY(listening);

		state::Client client(name, {});
		QTRY_VERIFY(client.isConnected());
		QCOMPARE(client.query(message("title"), 3000), QByteArray("probe"));

		thread.quit();
		thread.wait();
		DestroyWindow(probe);
	}

	void clientReconnectsAfterTheManagerRestarts() {
		const auto name = uniqueName();
		int connections = 0;
		state::Client client(name, {});
		QSignalSpy disconnected(&client, &state::Client::disconnected);
		{
			state::Server first({}, {});
			QObject::connect(&first, &state::Server::clientConnected, &first, [&]() { ++connections; });
			QVERIFY(first.listen(name));
			QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 5000);
		}
		QTRY_VERIFY(disconnected.count() >= 1);
		QList<QCborMap> atServer;
		state::Server second([&](const QCborMap& m) { atServer.append(m); }, {});
		QObject::connect(&second, &state::Server::clientConnected, &second, [&]() { ++connections; });
		QVERIFY(second.listen(name));
		QTRY_VERIFY_WITH_TIMEOUT(client.isConnected(), 5000);
		client.send(message("after"));
		QTRY_COMPARE(atServer.size(), 1);
		QCOMPARE(connections, 2);
	}

	void newestShellReplacesTheOldOne() {
		const auto name = uniqueName();
		state::Server server({}, {});
		QSignalSpy connected(&server, &state::Server::clientConnected);
		QVERIFY(server.listen(name));
		QList<QCborMap> atOld;
		QList<QCborMap> atNew;
		state::Client old(name, [&](const QCborMap& m) { atOld.append(m); });
		QTRY_COMPARE(connected.count(), 1);
		state::Client fresh(name, [&](const QCborMap& m) { atNew.append(m); });
		QTRY_COMPARE(connected.count(), 2);
		server.send(message("only-new"));
		QTRY_COMPARE(atNew.size(), 1);
		QCOMPARE(atOld.size(), 0);
	}

	void hyprlandSocketPathsBecomePipes() {
		const auto path = QStringLiteral("C:\\riceport-test\\run\\hypr\\") + QUuid::createUuid().toString(QUuid::WithoutBraces)
		                + QStringLiteral("/.socket.sock");
		const auto pipe = (QStringLiteral("\\\\.\\pipe\\") + path).toStdWString();
		auto* server = CreateNamedPipeW(pipe.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE, 1, 4096, 4096, 0, nullptr);
		QVERIFY(server != INVALID_HANDLE_VALUE);
		QLocalSocket socket;
		socket.connectToServer(path);
		QVERIFY(socket.waitForConnected(2000));
		socket.disconnectFromServer();
		CloseHandle(server);
	}

	void pipeNameFollowsTheHyprlandSockets() {
		QVERIFY(state::pipeName().startsWith(QStringLiteral("\\\\.\\pipe\\riceport-wm.")));
		QVERIFY(state::pipeName().endsWith(QStringLiteral(".state")));
	}
};

QTEST_GUILESS_MAIN(StateChannelTest)
#include "state_channel_test.moc"
