#include <string>

#include <qdir.h>
#include <qfile.h>
#include <qprocess.h>
#include <qscopeguard.h>
#include <qtemporarydir.h>
#include <qtest.h>
#include <qt_windows.h>

#include "file_engine.hpp"
#include "profile.hpp"
#include "runtime.hpp"

namespace runtime = riceport::runtime;

namespace {

bool removeTreeKeepingLinkTargets(const std::wstring& path) {
	const auto attributes = GetFileAttributesW(path.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES) return true;
	if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) return DeleteFileW(path.c_str()) != FALSE;
	if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return RemoveDirectoryW(path.c_str()) != FALSE;
	WIN32_FIND_DATAW entry;
	auto* find = FindFirstFileW((path + L"\\*").c_str(), &entry);
	if (find != INVALID_HANDLE_VALUE) {
		do {
			const std::wstring name(entry.cFileName);
			if (name != L"." && name != L"..") removeTreeKeepingLinkTargets(path + L"\\" + name);
		} while (FindNextFileW(find, &entry));
		FindClose(find);
	}
	return RemoveDirectoryW(path.c_str()) != FALSE;
}

bool removeTemporaryTree(QTemporaryDir& dir) {
	const auto path = QDir::cleanPath(QFileInfo(dir.path()).absoluteFilePath());
	const auto temp = QDir::cleanPath(QFileInfo(QDir::tempPath()).absoluteFilePath());
	if (!path.startsWith(temp + u'/', Qt::CaseInsensitive)) return false;
	return removeTreeKeepingLinkTargets(QDir::toNativeSeparators(path).toStdWString());
}

} // namespace

class RuntimeTest: public QObject {
	Q_OBJECT;

	QTemporaryDir root;
	QTemporaryDir local;

private slots:
	void initTestCase() {
		QVERIFY(this->root.isValid());
		QVERIFY(this->local.isValid());
		this->root.setAutoRemove(false);
		this->local.setAutoRemove(false);
		const QDir folders(this->local.filePath(QStringLiteral("user-folders")));
		for (const auto* name: {"Desktop", "Documents", "Downloads", "Music", "Pictures", "Videos"}) {
			QVERIFY(folders.mkpath(QString::fromLatin1(name)));
		}
		qputenv("RICEPORT_USER_FOLDERS", QDir::toNativeSeparators(folders.path()).toUtf8());
		qputenv("RICEPORT_ROOT", QDir::toNativeSeparators(this->root.path()).toUtf8());
		qputenv("LOCALAPPDATA", QDir::toNativeSeparators(this->local.path()).toUtf8());
		QVERIFY(QDir(this->local.path()).mkpath(QStringLiteral("Roaming/vesktop")));
		QVERIFY(QDir(this->local.path()).mkpath(QStringLiteral("Profile")));
		qputenv("APPDATA", QDir::toNativeSeparators(this->local.filePath(QStringLiteral("Roaming"))).toUtf8());
		qputenv("USERPROFILE", QDir::toNativeSeparators(this->local.filePath(QStringLiteral("Profile"))).toUtf8());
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

	void userFoldersLinkOnlyInsideTheTest() {
		const auto local = QDir::cleanPath(QFileInfo(this->local.path()).absoluteFilePath());
		for (const auto* name: {"Desktop", "Documents", "Downloads", "Music", "Pictures", "Videos"}) {
			const QFileInfo link(this->root.filePath(QStringLiteral("home/tester/") + QString::fromLatin1(name)));
			QVERIFY2(link.isJunction(), name);
			QVERIFY2(QDir::cleanPath(QDir::fromNativeSeparators(link.junctionTarget())).startsWith(local + u'/', Qt::CaseInsensitive), name);
		}
	}

	void treeRemovalLeavesLinkTargets() {
		QTemporaryDir outside;
		QTemporaryDir tree;
		outside.setAutoRemove(false);
		tree.setAutoRemove(false);
		auto cleanup = qScopeGuard([&] { removeTemporaryTree(tree); removeTemporaryTree(outside); });
		QFile kept(outside.filePath(QStringLiteral("kept.txt")));
		QVERIFY(kept.open(QIODevice::WriteOnly));
		kept.write("x");
		kept.close();
		const auto link = tree.filePath(QStringLiteral("deep/link"));
		QVERIFY(QDir().mkpath(tree.filePath(QStringLiteral("deep"))));
		QProcess mklink;
		mklink.start(QStringLiteral("cmd.exe"), {QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"),
		                                         QDir::toNativeSeparators(link), QDir::toNativeSeparators(outside.path())});
		QVERIFY(mklink.waitForFinished(10000));
		QVERIFY(QFileInfo(link).isJunction());
		QVERIFY(removeTemporaryTree(tree));
		QVERIFY(!QFileInfo::exists(tree.path()));
		QVERIFY(QFileInfo::exists(outside.filePath(QStringLiteral("kept.txt"))));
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

	void driveHostUrls() {
		QCOMPARE(runtime::localUrlPath(QUrl(QStringLiteral("file://c/Users/x y/a.svg"))), QStringLiteral("C:/Users/x y/a.svg"));
		QCOMPARE(runtime::localPath(QStringLiteral("file://c/Users/x")), QStringLiteral("C:/Users/x"));
		QCOMPARE(runtime::localUrlPath(QUrl(QStringLiteral("file:///C:/Users/x"))), QStringLiteral("C:/Users/x"));
		QCOMPARE(runtime::localUrlPath(QUrl(QStringLiteral("file://server/share/x"))), QStringLiteral("//server/share/x"));
	}

	void linuxPathsOpenThroughQt() {
		runtime::installFileEngine();

		QFile meminfo(QStringLiteral("/proc/meminfo"));
		QVERIFY(meminfo.exists());
		QVERIFY(meminfo.open(QIODevice::ReadOnly));
		QVERIFY(meminfo.readLine().startsWith("MemTotal:"));
		QVERIFY(!QFile(QStringLiteral("/proc/nothing")).exists());
		QFile readOnly(QStringLiteral("/proc/meminfo"));
		QVERIFY(!readOnly.open(QIODevice::WriteOnly));

		QVERIFY(QDir(QStringLiteral("/home/tester/.config")).mkpath(QStringLiteral("probe/deep")));
		QVERIFY(QFileInfo(this->root.filePath(QStringLiteral("home/tester/.config/probe/deep"))).isDir());
		QVERIFY(QDir(QStringLiteral("/home/tester/.config/probe")).rmdir(QStringLiteral("deep")));
		QVERIFY(!QFileInfo::exists(QStringLiteral("C:/home")));
		QVERIFY(QFileInfo(this->root.filePath(QStringLiteral("home/tester/.config/probe"))).isDir());
		QFile file(QStringLiteral("/home/tester/.config/probe/a.txt"));
		QVERIFY(file.open(QIODevice::WriteOnly));
		file.write("linux");
		file.close();
		QFile back(this->root.filePath(QStringLiteral("home/tester/.config/probe/a.txt")));
		QVERIFY(back.open(QIODevice::ReadOnly));
		QCOMPARE(back.readAll(), QByteArray("linux"));
		QVERIFY(QDir(QStringLiteral("/home/tester/.config/probe")).entryList(QDir::Files).contains(QStringLiteral("a.txt")));

		QVERIFY(QFileInfo(QStringLiteral("C:/Windows")).isDir());
	}

	void junctionedFoldersBecomeRealCopies() {
		QTemporaryDir rootDir;
		QTemporaryDir productDir;
		rootDir.setAutoRemove(false);
		productDir.setAutoRemove(false);
		auto cleanup = qScopeGuard([&] { removeTemporaryTree(rootDir); removeTemporaryTree(productDir); });
		const QDir product(productDir.path());
		QVERIFY(product.mkpath(QStringLiteral("State/user")));
		QFile legacy(product.filePath(QStringLiteral("State/user/todo.json")));
		QVERIFY(legacy.open(QIODevice::WriteOnly));
		legacy.write("[]");
		legacy.close();

		const QDir home(rootDir.filePath(QStringLiteral("home/tester")));
		QVERIFY(home.mkpath(QStringLiteral(".local/state")));
		const auto link = home.filePath(QStringLiteral(".local/state/quickshell"));
		QProcess mklink;
		mklink.start(QStringLiteral("cmd.exe"), {QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"),
		                                         QDir::toNativeSeparators(link), QDir::toNativeSeparators(product.filePath(QStringLiteral("State")))});
		QVERIFY(mklink.waitForFinished(10000));
		QVERIFY(QFileInfo(link).isJunction());

		const auto paths = runtime::linuxProfilePaths(rootDir.path(), productDir.path(), {});
		QCOMPARE(QDir::fromNativeSeparators(paths.value(QStringLiteral("XDG_STATE_HOME"))), home.filePath(QStringLiteral(".local/state")));
		QVERIFY(!QFileInfo(link).isJunction());
		QVERIFY(QFileInfo(link).isDir());
		QVERIFY(QFileInfo::exists(link + QStringLiteral("/user/todo.json")));
		QVERIFY(QFileInfo::exists(product.filePath(QStringLiteral("State/user/todo.json"))));
	}

	void installedAppsGetTheirThemeFoldersLinked() {
		QTemporaryDir rootDir;
		QTemporaryDir productDir;
		rootDir.setAutoRemove(false);
		productDir.setAutoRemove(false);
		auto cleanup = qScopeGuard([&] { removeTemporaryTree(rootDir); removeTemporaryTree(productDir); });
		const QDir home(rootDir.filePath(QStringLiteral("home/tester")));
		QVERIFY(home.mkpath(QStringLiteral(".config/vesktop/themes")));
		QFile old(home.filePath(QStringLiteral(".config/vesktop/themes/caelestia.theme.css")));
		QVERIFY(old.open(QIODevice::WriteOnly));
		old.write("linux");
		old.close();

		runtime::linuxProfilePaths(rootDir.path(), productDir.path(), {});
		const auto link = home.filePath(QStringLiteral(".config/vesktop/themes"));
		const auto windows = this->local.filePath(QStringLiteral("Roaming/vesktop/themes"));
		QVERIFY(QFileInfo(link).isJunction());
		QVERIFY(QFileInfo::exists(windows + QStringLiteral("/caelestia.theme.css")));
		QVERIFY(QFileInfo::exists(link + QStringLiteral(".riceport-old/caelestia.theme.css")));
		QVERIFY(!QFileInfo::exists(home.filePath(QStringLiteral(".config/Code"))));
		QVERIFY(!QFileInfo::exists(this->local.filePath(QStringLiteral("Roaming/Zed"))));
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

	void msysProgramsGetTheirArgumentsQuoted() {
		QProcess process;
		process.setProcessEnvironment(runtime::linuxEnvironment(runtime::initialEnvironment()));
		QString program = this->root.filePath(QStringLiteral("usr/bin/curl.exe"));
		QStringList arguments {QStringLiteral("-w"), QStringLiteral("a\\n%{x}"), QStringLiteral("say \"hi\""), QString()};
		runtime::prepareCommand(process, program, arguments);
		QVERIFY(arguments.isEmpty());
		QCOMPARE(process.nativeArguments(), QStringLiteral("\"-w\" \"a\\\\n%{x}\" \"say \\\"hi\\\"\" \"\""));
	}

	void cleanupTestCase() {
		QVERIFY(removeTemporaryTree(this->root));
		QVERIFY(removeTemporaryTree(this->local));
	}
};

QTEST_GUILESS_MAIN(RuntimeTest)
#include "runtime_test.moc"
