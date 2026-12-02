#include <qdir.h>
#include <qfile.h>
#include <qprocess.h>
#include <qtemporarydir.h>
#include <qtest.h>

#include "runtime.hpp"

namespace runtime = riceport::runtime;

class RuntimeTest: public QObject {
	Q_OBJECT;

	QTemporaryDir root;
	QTemporaryDir local;

private slots:
	void initTestCase() {
		QVERIFY(this->root.isValid());
		QVERIFY(this->local.isValid());
		qputenv("RICEPORT_ROOT", QDir::toNativeSeparators(this->root.path()).toUtf8());
		qputenv("LOCALAPPDATA", QDir::toNativeSeparators(this->local.path()).toUtf8());
		qputenv("USERNAME", "tester");
		auto initial = QProcessEnvironment::systemEnvironment();
		initial.remove(QStringLiteral("HOME"));
		runtime::configure({.product = QStringLiteral("RiceportTest"), .shellConfigPath = {}, .initialEnvironment = initial});
		QDir().mkpath(this->root.filePath(QStringLiteral("usr/bin")));
	}

	void productAndRoot() {
		QCOMPARE(runtime::productRoot(), QDir(this->local.path()).filePath(QStringLiteral("RiceportTest")));
		QCOMPARE(runtime::linuxRoot(), QDir::fromNativeSeparators(this->root.path()));
	}

	void localPathMapsLinuxPaths_data() {
		QTest::addColumn<QString>("input");
		QTest::addColumn<QString>("expected");
		const auto r = QDir::fromNativeSeparators(this->root.path());
		QTest::newRow("home") << "/home/tester/x" << r + "/home/tester/x";
		QTest::newRow("etc") << "/etc/os-release" << r + "/etc/os-release";
		QTest::newRow("drive-mount") << "/c/Users/x" << "C:/Users/x";
		QTest::newRow("drive-url-style") << "/C:/Users/x" << "C:/Users/x";
		QTest::newRow("file-url") << "file:///home/tester/a b" << r + "/home/tester/a b";
		QTest::newRow("dev-null") << "/dev/null" << "NUL";
		QTest::newRow("proc-stays-virtual") << "/proc/meminfo" << "/proc/meminfo";
		QTest::newRow("windows-path") << "C:/Windows" << "C:/Windows";
		QTest::newRow("unc") << "//server/share" << "//server/share";
		QTest::newRow("relative") << "a/b" << "a/b";
	}

	void localPathMapsLinuxPaths() {
		QFETCH(QString, input);
		QFETCH(QString, expected);
		QCOMPARE(runtime::localPath(input), expected);
	}

	void virtualProcFiles() {
		for (const auto* name: {"/proc/uptime", "/proc/meminfo", "/proc/stat", "/proc/net/dev", "/proc/loadavg"}) {
			QByteArray data;
			QVERIFY2(runtime::readVirtualFile(QString::fromLatin1(name), data), name);
			QVERIFY2(!data.isEmpty(), name);
		}
		QByteArray data;
		QVERIFY(!runtime::readVirtualFile(QStringLiteral("/proc/nothing"), data));
		QByteArray meminfo;
		QVERIFY(runtime::readVirtualFile(QStringLiteral("/proc/meminfo"), meminfo));
		QVERIFY(meminfo.startsWith("MemTotal:"));
	}

	void environmentIsALinuxSession() {
		const auto env = runtime::linuxEnvironment(runtime::initialEnvironment());
		QCOMPARE(env.value(QStringLiteral("XDG_CURRENT_DESKTOP")), QStringLiteral("Hyprland"));
		QCOMPARE(env.value(QStringLiteral("HYPRLAND_INSTANCE_SIGNATURE")), QStringLiteral("riceport"));
		QCOMPARE(QDir::fromNativeSeparators(env.value(QStringLiteral("HOME"))), QDir::fromNativeSeparators(this->root.path()) + "/home/tester");
		QVERIFY(env.value(QStringLiteral("PATH")).startsWith(QDir::toNativeSeparators(this->root.filePath(QStringLiteral("riceport/bin")))));
		QCOMPARE(runtime::environmentValue(QStringLiteral("HOME")), env.value(QStringLiteral("HOME")));
		QVERIFY(QFileInfo(this->root.filePath(QStringLiteral("home/tester/.config"))).isDir());
	}

	void callerVariablesWin() {
		auto base = runtime::initialEnvironment();
		base.insert(QStringLiteral("XDG_CURRENT_DESKTOP"), QStringLiteral("Mine"));
		QCOMPARE(runtime::linuxEnvironment(base).value(QStringLiteral("XDG_CURRENT_DESKTOP")), QStringLiteral("Mine"));
	}

	void shebangScriptsRunThroughTheirInterpreter() {
		const auto bin = this->root.filePath(QStringLiteral("usr/bin"));
		QFile fake(QDir(bin).filePath(QStringLiteral("python3.exe")));
		QVERIFY(fake.open(QIODevice::WriteOnly));
		fake.close();
		QFile script(this->root.filePath(QStringLiteral("tool.py")));
		QVERIFY(script.open(QIODevice::WriteOnly));
		script.write("#!/usr/bin/env python3\nprint(1)\n");
		script.close();

		auto env = runtime::linuxEnvironment(runtime::initialEnvironment());
		QString program = QStringLiteral("/tool.py");
		QStringList arguments {QStringLiteral("--flag"), QStringLiteral("/C:/x")};
		runtime::resolveCommand(program, arguments, env);
		QCOMPARE(QDir::fromNativeSeparators(program).toLower(), QDir(bin).filePath(QStringLiteral("python3.exe")).toLower());
		QCOMPARE(arguments.size(), 3);
		QCOMPARE(arguments[0], QDir::fromNativeSeparators(this->root.path()) + "/tool.py");
		QCOMPARE(arguments[1], QStringLiteral("--flag"));
		QCOMPARE(arguments[2], QStringLiteral("C:/x"));
	}

	void nativeProgramsGetTheWindowsHome() {
		QProcess process;
		process.setProcessEnvironment(runtime::linuxEnvironment(runtime::initialEnvironment()));
		QString program = QDir::fromNativeSeparators(qEnvironmentVariable("SystemRoot")) + "/System32/cmd.exe";
		QStringList arguments;
		runtime::prepareCommand(process, program, arguments);
		QVERIFY(!process.processEnvironment().contains(QStringLiteral("HOME")));
		QCOMPARE(process.processEnvironment().value(QStringLiteral("XDG_CURRENT_DESKTOP")), QStringLiteral("Hyprland"));
	}

	void linuxProgramsKeepTheLinuxHome() {
		QProcess process;
		process.setProcessEnvironment(runtime::linuxEnvironment(runtime::initialEnvironment()));
		QString program = this->root.filePath(QStringLiteral("usr/bin/python3.exe"));
		QStringList arguments;
		runtime::prepareCommand(process, program, arguments);
		QCOMPARE(process.processEnvironment().value(QStringLiteral("HOME")), runtime::environmentValue(QStringLiteral("HOME")));
	}
};

QTEST_GUILESS_MAIN(RuntimeTest)
#include "runtime_test.moc"
