#include "runtime.hpp"

#include <algorithm>
#include <vector>

#include <qbytearray.h>
#include <qcoreapplication.h>
#include <qdatetime.h>
#include <qdir.h>
#include <qfile.h>
#include <qfileinfo.h>
#include <qhash.h>
#include <qlist.h>
#include <qregularexpression.h>
#include <qset.h>
#include <qsysinfo.h>
#include <qurl.h>

#include <winsock2.h>
#include <ws2ipdef.h>
#include <qt_windows.h>

#include <iphlpapi.h>
#include <netioapi.h>
#include <psapi.h>
#include <winternl.h>

#include "hardware.hpp"
#include "profile.hpp"

namespace riceport::runtime {

namespace {

bool isDriveLetter(QChar c) { return c.isLetter() && c.unicode() < 128; }

Settings& settings() {
	static Settings value;
	return value;
}

} // namespace

void configure(const Settings& value) {
	settings() = value;
	if (settings().product.isEmpty()) settings().product = QStringLiteral("Riceport");
	if (settings().initialEnvironment.isEmpty()) settings().initialEnvironment = QProcessEnvironment::systemEnvironment();
}

bool isLinuxShell() {
	const auto& path = settings().shellConfigPath;
	if (path.isEmpty()) return false;
	return !QFileInfo::exists(QFileInfo(path).absolutePath() + QStringLiteral("/defaults/windows/keybinds.json"));
}

QString productRoot() {
	const auto product = settings().product.isEmpty() ? QStringLiteral("Riceport") : settings().product;
	return QDir(QDir::fromNativeSeparators(qEnvironmentVariable("LOCALAPPDATA"))).filePath(product);
}

QProcessEnvironment initialEnvironment() {
	if (settings().initialEnvironment.isEmpty()) settings().initialEnvironment = QProcessEnvironment::systemEnvironment();
	return settings().initialEnvironment;
}

QString linuxRoot() {
	static const QString root = [] {
		auto env = qEnvironmentVariable("RICEPORT_ROOT");
		if (!env.isEmpty()) return QDir::fromNativeSeparators(env);
		return QDir(productRoot()).filePath(QStringLiteral("root"));
	}();
	return root;
}

bool isVirtualPath(const QString& path) { return path.startsWith(QStringLiteral("/proc/")) || isDrmPath(path); }

QString localUrlPath(const QUrl& url) {
	const auto host = url.host();
	if (url.scheme() == QStringLiteral("file") && host.size() == 1 && isDriveLetter(host[0])) {
		return host.toUpper() + u':' + url.path(QUrl::FullyDecoded);
	}
	return url.toLocalFile();
}

QString localPath(const QString& path) {
	if (path.startsWith(QStringLiteral("file://"))) return localPath(localUrlPath(QUrl(path)));
	if (path.isEmpty() || path[0] != '/' || path.startsWith(QStringLiteral("//"))) return path;

	if (path.size() >= 3 && isDriveLetter(path[1]) && path[2] == ':') return path.sliced(1);
	if (path.size() >= 2 && isDriveLetter(path[1]) && (path.size() == 2 || path[2] == '/')) {
		return path[1].toUpper() + QStringLiteral(":/") + path.mid(3);
	}

	if (isVirtualPath(path)) return path;
	if (path == QStringLiteral("/dev/null")) return QStringLiteral("NUL");
	return linuxRoot() + path;
}

namespace {

qulonglong fileTimeValue(const FILETIME& time) {
	return (static_cast<qulonglong>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

QByteArray uptime() {
	auto ms = GetTickCount64();
	FILETIME idle {};
	FILETIME kernel {};
	FILETIME user {};
	double idleSeconds = 0;
	if (GetSystemTimes(&idle, &kernel, &user)) idleSeconds = static_cast<double>(fileTimeValue(idle)) / 1e7;
	return QByteArray::number(static_cast<double>(ms) / 1000.0, 'f', 2) + ' '
	     + QByteArray::number(idleSeconds, 'f', 2) + '\n';
}

QByteArray meminfo() {
	MEMORYSTATUSEX status {.dwLength = sizeof(MEMORYSTATUSEX)};
	GlobalMemoryStatusEx(&status);
	PERFORMANCE_INFORMATION perf {.cb = sizeof(PERFORMANCE_INFORMATION)};
	GetPerformanceInfo(&perf, sizeof(perf));

	auto kb = [](qulonglong bytes) { return QByteArray::number(bytes / 1024); };
	auto line = [](const char* name, const QByteArray& value) {
		auto label = QByteArray(name) + ':';
		return label.leftJustified(16, ' ') + value.rightJustified(8, ' ') + " kB\n";
	};

	auto cached = static_cast<qulonglong>(perf.SystemCache) * perf.PageSize;
	auto swapTotal = status.ullTotalPageFile > status.ullTotalPhys ? status.ullTotalPageFile - status.ullTotalPhys : 0;
	auto swapUsed = (status.ullTotalPageFile - status.ullAvailPageFile) > (status.ullTotalPhys - status.ullAvailPhys)
	                  ? (status.ullTotalPageFile - status.ullAvailPageFile) - (status.ullTotalPhys - status.ullAvailPhys)
	                  : 0;
	auto swapFree = swapTotal > swapUsed ? swapTotal - swapUsed : 0;

	QByteArray out;
	out += line("MemTotal", kb(status.ullTotalPhys));
	out += line("MemFree", kb(status.ullAvailPhys > cached ? status.ullAvailPhys - cached : 0));
	out += line("MemAvailable", kb(status.ullAvailPhys));
	out += line("Buffers", "0");
	out += line("Cached", kb(cached));
	out += line("SwapCached", "0");
	out += line("SwapTotal", kb(swapTotal));
	out += line("SwapFree", kb(swapFree));
	return out;
}

struct ProcessorTimes {
	LARGE_INTEGER idle;
	LARGE_INTEGER kernel;
	LARGE_INTEGER user;
	LARGE_INTEGER dpc;
	LARGE_INTEGER interrupt;
	ULONG interruptCount;
};

QByteArray stat() {
	SYSTEM_INFO info {};
	GetSystemInfo(&info);
	auto count = static_cast<int>(info.dwNumberOfProcessors);
	QList<ProcessorTimes> times(count);

	using Query = LONG(WINAPI*)(int, PVOID, ULONG, PULONG);
	static auto query = reinterpret_cast<Query>( // NOLINT
	    GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")
	);
	constexpr int SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION = 8;
	ULONG length = 0;
	if (query == nullptr
	    || query(SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION, times.data(), static_cast<ULONG>(times.size() * sizeof(ProcessorTimes)), &length) != 0)
	{
		times.fill({});
	}

	auto ticks = [](const LARGE_INTEGER& value) { return static_cast<qulonglong>(value.QuadPart) / 100000; };
	auto cpuLine = [&ticks](const QByteArray& name, const ProcessorTimes& t) {
		auto idle = ticks(t.idle);
		auto kernel = ticks(t.kernel);
		auto system = kernel > idle ? kernel - idle : 0;
		auto irq = ticks(t.interrupt);
		auto softirq = ticks(t.dpc);
		system = system > irq + softirq ? system - irq - softirq : 0;
		return name + ' ' + QByteArray::number(ticks(t.user)) + " 0 " + QByteArray::number(system) + ' '
		     + QByteArray::number(idle) + " 0 " + QByteArray::number(irq) + ' ' + QByteArray::number(softirq)
		     + " 0 0 0\n";
	};

	ProcessorTimes total {};
	for (const auto& t: times) {
		total.idle.QuadPart += t.idle.QuadPart;
		total.kernel.QuadPart += t.kernel.QuadPart;
		total.user.QuadPart += t.user.QuadPart;
		total.dpc.QuadPart += t.dpc.QuadPart;
		total.interrupt.QuadPart += t.interrupt.QuadPart;
	}

	QByteArray out = cpuLine("cpu ", total);
	for (int i = 0; i < count; i++) out += cpuLine("cpu" + QByteArray::number(i), times[i]);
	out += "btime " + QByteArray::number((QDateTime::currentMSecsSinceEpoch() - static_cast<qint64>(GetTickCount64())) / 1000) + '\n';
	return out;
}

QByteArray netdev() {
	QByteArray out = "Inter-|   Receive                                                |  Transmit\n"
	                 " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n";
	MIB_IF_TABLE2* table = nullptr;
	if (GetIfTable2(&table) != NO_ERROR || table == nullptr) return out;

	for (ULONG i = 0; i < table->NumEntries; i++) {
		const auto& row = table->Table[i];
		if (!row.InterfaceAndOperStatusFlags.HardwareInterface && row.Type != IF_TYPE_SOFTWARE_LOOPBACK) continue;
		auto name = row.Type == IF_TYPE_SOFTWARE_LOOPBACK ? QByteArray("lo")
		          : row.Type == IF_TYPE_IEEE80211     ? QByteArray("wlan") + QByteArray::number(row.InterfaceIndex)
		                                               : QByteArray("eth") + QByteArray::number(row.InterfaceIndex);
		auto num = [](qulonglong v, int w) { return QByteArray::number(v).rightJustified(w, ' '); };
		out += name.rightJustified(6, ' ') + ':' + num(row.InOctets, 8) + ' ' + num(row.InUcastPkts + row.InNUcastPkts, 7) + ' '
		     + num(row.InErrors, 4) + ' ' + num(row.InDiscards, 4) + "    0     0          0 " + num(row.InNUcastPkts, 9) + ' '
		     + num(row.OutOctets, 8) + ' ' + num(row.OutUcastPkts + row.OutNUcastPkts, 7) + ' ' + num(row.OutErrors, 4) + ' '
		     + num(row.OutDiscards, 4) + "    0     0       0          0\n";
	}
	FreeMibTable(table);
	return out;
}

QByteArray loadavg() {
	static qulonglong lastIdle = 0;
	static qulonglong lastTotal = 0;
	FILETIME idle {};
	FILETIME kernel {};
	FILETIME user {};
	double load = 0;
	SYSTEM_INFO info {};
	GetSystemInfo(&info);
	if (GetSystemTimes(&idle, &kernel, &user)) {
		auto i = fileTimeValue(idle);
		auto t = fileTimeValue(kernel) + fileTimeValue(user);
		if (lastTotal != 0 && t > lastTotal) {
			load = (1.0 - static_cast<double>(i - lastIdle) / static_cast<double>(t - lastTotal)) * info.dwNumberOfProcessors;
		}
		lastIdle = i;
		lastTotal = t;
	}
	auto v = QByteArray::number(load, 'f', 2);
	return v + ' ' + v + ' ' + v + " 1/1 1\n";
}

} // namespace

namespace {

QString nativeRoot(const QString& sub) { return QDir::toNativeSeparators(linuxRoot() + sub); }

QString windowsUser() { return qEnvironmentVariable("USERNAME"); }

// SHELL is the user's login shell, as on Linux: the one /etc/passwd names (chsh), bash when none.
QString loginShell() {
	QFile passwd(linuxRoot() + QStringLiteral("/etc/passwd"));
	if (passwd.open(QIODevice::ReadOnly | QIODevice::Text)) {
		const auto user = windowsUser();
		while (!passwd.atEnd()) {
			const auto fields = QString::fromUtf8(passwd.readLine()).trimmed().split(QLatin1Char(':'));
			if (fields.size() < 7 || fields.first().compare(user, Qt::CaseInsensitive) != 0) continue;
			const auto& shell = fields.at(6);
			if (shell.startsWith(QLatin1Char('/')) && QFileInfo::exists(linuxRoot() + shell + QStringLiteral(".exe")))
				return shell;
			break;
		}
	}
	return QStringLiteral("/usr/bin/bash");
}

QHash<QString, QString> linuxVariables() {
	static const QHash<QString, QString> variables = [] {
		auto home = QDir::homePath();
		auto appData = productRoot();
		auto runtime = linuxRoot() + QStringLiteral("/run/user/1000");
		QDir().mkpath(runtime);
		QDir().mkpath(linuxRoot() + QStringLiteral("/tmp"));
		const auto hostName = QSysInfo::machineHostName().toUtf8();
		if (!hostName.isEmpty()) {
			const QDir etc(linuxRoot() + QStringLiteral("/etc"));
			QFile hostname(etc.filePath(QStringLiteral("hostname")));
			if (etc.exists() && hostname.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
				hostname.write(hostName + '\n');
			}
		}
		QHash<QString, QString> result {
		    {QStringLiteral("RICEPORT_ROOT"), linuxRoot()},
		    {QStringLiteral("HOME"), home},
		    {QStringLiteral("USER"), windowsUser()},
		    {QStringLiteral("LOGNAME"), windowsUser()},
		    {QStringLiteral("SHELL"), loginShell()},
		    {QStringLiteral("XDG_CONFIG_HOME"), QDir::fromNativeSeparators(appData)},
		    {QStringLiteral("XDG_STATE_HOME"), QDir::fromNativeSeparators(QDir(productRoot()).filePath(QStringLiteral("State")))},
		    {QStringLiteral("XDG_CACHE_HOME"), QDir::fromNativeSeparators(QDir(productRoot()).filePath(QStringLiteral("cache")))},
		    {QStringLiteral("XDG_DATA_HOME"), QDir::fromNativeSeparators(productRoot() + QStringLiteral("/share"))},
		    {QStringLiteral("XDG_RUNTIME_DIR"), QDir::fromNativeSeparators(runtime)},
		    {QStringLiteral("XDG_CURRENT_DESKTOP"), QStringLiteral("Hyprland")},
		    {QStringLiteral("XDG_SESSION_DESKTOP"), QStringLiteral("Hyprland")},
		    {QStringLiteral("XDG_SESSION_TYPE"), QStringLiteral("wayland")},
		    {QStringLiteral("WAYLAND_DISPLAY"), QStringLiteral("wayland-1")},
		    {QStringLiteral("HYPRLAND_INSTANCE_SIGNATURE"), QStringLiteral("riceport")},
		    {QStringLiteral("GSETTINGS_SCHEMA_DIR"), nativeRoot(QStringLiteral("/ucrt64/share/glib-2.0/schemas"))},
		};
		const auto venv = QStringLiteral("/riceport/python-venv");
		if (QFileInfo::exists(linuxRoot() + venv + QStringLiteral("/bin/activate"))) {
			result.insert(QStringLiteral("ILLOGICAL_IMPULSE_VIRTUAL_ENV"), venv);
		}
		const auto profile = linuxProfilePaths(linuxRoot(), productRoot(), settings().shellConfigPath);
		for (auto it = profile.cbegin(); it != profile.cend(); ++it) result.insert(it.key(), it.value());
		return result;
	}();
	return variables;
}

QStringList linuxPathDirectories() {
	return {
	    nativeRoot(QStringLiteral("/riceport/bin")),
	    nativeRoot(QStringLiteral("/usr/local/bin")),
	    nativeRoot(QStringLiteral("/usr/bin")),
	    nativeRoot(QStringLiteral("/ucrt64/bin")),
	    QDir::toNativeSeparators(QCoreApplication::applicationDirPath()),
	};
}

} // namespace

QProcessEnvironment linuxEnvironment(const QProcessEnvironment& base) {
	auto env = base;
	const auto variables = linuxVariables();
	for (auto it = variables.begin(); it != variables.end(); ++it) {
		if (!env.contains(it.key())) env.insert(it.key(), it.value());
	}
	auto path = env.value(QStringLiteral("PATH"));
	env.insert(QStringLiteral("PATH"), linuxPathDirectories().join(';') + (path.isEmpty() ? QString() : ';' + path));
	return env;
}

QString environmentValue(const QString& name) { return linuxVariables().value(name); }

void preferNativeBackends(QProcessEnvironment& env) {
	struct Backend {
		const char* variable;
		const char* native;
		char separator;
	};
	static constexpr Backend backends[] = {
	    {"GDK_BACKEND", "win32", ','},
	    {"QT_QPA_PLATFORM", "windows", ';'},
	    {"SDL_VIDEODRIVER", "windows", ','},
	    {"CLUTTER_BACKEND", "win32", ','},
	};
	for (const auto& backend: backends) {
		const auto name = QString::fromLatin1(backend.variable);
		const auto value = env.value(name).trimmed();
		if (value.isEmpty() || value == QStringLiteral("*")) continue;
		const auto native = QString::fromLatin1(backend.native);
		const auto choices = value.split(QChar::fromLatin1(backend.separator), Qt::SkipEmptyParts);
		if (std::ranges::any_of(choices, [&native](const QString& choice) { return choice.trimmed().startsWith(native); })) continue;
		env.insert(name, value + QChar::fromLatin1(backend.separator) + native);
	}
}

namespace {

QString findProgram(const QString& name, const QProcessEnvironment& env) {
	if (name.contains('/') || name.contains('\\')) return {};
	auto extensions = env.value(QStringLiteral("PATHEXT"), QStringLiteral(".COM;.EXE;.BAT;.CMD")).split(';', Qt::SkipEmptyParts);
	for (const auto& dir: env.value(QStringLiteral("PATH")).split(';', Qt::SkipEmptyParts)) {
		QDir directory(dir);
		if (name.contains('.') && QFileInfo(directory.filePath(name)).isFile()) return directory.filePath(name);
		for (const auto& ext: extensions) {
			auto candidate = directory.filePath(name + ext.toLower());
			if (QFileInfo(candidate).isFile()) return candidate;
		}
	}
	return {};
}

bool isNativeProgram(const QString& path) {
	auto suffix = QFileInfo(path).suffix().toLower();
	return suffix == QStringLiteral("exe") || suffix == QStringLiteral("com") || suffix == QStringLiteral("bat")
	    || suffix == QStringLiteral("cmd");
}

bool isMsysProgram(const QString& program) {
	const auto bin = QDir::cleanPath(linuxRoot() + QStringLiteral("/usr/bin")) + u'/';
	return QDir::cleanPath(QFileInfo(program).absoluteFilePath()).startsWith(bin, Qt::CaseInsensitive);
}

QString nativePathArgument(const QString& argument) {
	if (argument.size() < 3 || argument[0] != '/' || argument[1] == '/' || argument.indexOf(u'/', 2) < 0 || isVirtualPath(argument)) return argument;
	const auto local = localPath(argument);
	if (local == argument || local == QStringLiteral("NUL")) return argument;
	const QFileInfo info(local);
	if (!info.exists() && !info.dir().exists()) return argument;
	return QDir::toNativeSeparators(local);
}

void translateArguments(const QString& program, QStringList& arguments) {
	if (!isNativeProgram(program) || isMsysProgram(program)) return;
	for (auto& argument: arguments) {
		const auto equals = argument.indexOf(u'=');
		if (argument.startsWith(u'-') && equals > 0 && equals + 1 < argument.size() && argument[equals + 1] == '/') {
			argument = argument.left(equals + 1) + nativePathArgument(argument.mid(equals + 1));
		} else {
			argument = nativePathArgument(argument);
		}
	}
}

} // namespace

void resolveCommand(QString& program, QStringList& arguments, const QProcessEnvironment& env) {
	for (auto& argument: arguments) {
		if (argument.size() >= 4 && argument[0] == '/' && isDriveLetter(argument[1])
		    && argument[2] == ':' && argument[3] == '/') argument.remove(0, 1);
	}
	if (auto found = findProgram(program, env); !found.isEmpty()) {
		program = found;
		translateArguments(program, arguments);
		return;
	}

	program = localPath(program);
	if (isNativeProgram(program)) translateArguments(program, arguments);
	if (isNativeProgram(program) || !QFileInfo(program).isFile()) return;

	QFile script(program);
	if (!script.open(QFile::ReadOnly)) return;
	auto line = QString::fromUtf8(script.readLine(256)).trimmed();
	QStringList interpreter = {QStringLiteral("bash")};
	if (line.startsWith(QStringLiteral("#!"))) {
		auto parts = line.sliced(2).trimmed().split(' ', Qt::SkipEmptyParts);
		if (!parts.isEmpty() && parts.first().endsWith(QStringLiteral("/env"))) parts.removeFirst();
		if (!parts.isEmpty() && parts.first().startsWith(QStringLiteral("-"))) parts.removeFirst();
		if (!parts.isEmpty()) {
			parts.first() = QFileInfo(parts.first()).fileName();
			interpreter = parts;
		}
	}

	auto resolved = findProgram(interpreter.first(), env);
	if (resolved.isEmpty()) return;
	arguments = interpreter.sliced(1) + QStringList {program} + arguments;
	program = resolved;
}

namespace {

QString msysArgument(const QString& argument) {
	auto escaped = argument;
	escaped.replace(QStringLiteral("\\"), QStringLiteral("\\\\"));
	escaped.replace(QStringLiteral("\""), QStringLiteral("\\\""));
	return u'"' + escaped + u'"';
}

} // namespace

void prepareCommand(QProcess& process, QString& program, QStringList& arguments) {
	auto env = process.processEnvironment();
	resolveCommand(program, arguments, env);
	const auto resolved = QDir::cleanPath(QFileInfo(program).absoluteFilePath());
	const auto inside = [&resolved](const QString& dir) {
		return resolved.startsWith(QDir::cleanPath(dir) + u'/', Qt::CaseInsensitive);
	};
	if (inside(linuxRoot() + QStringLiteral("/usr"))) {
		QStringList quoted;
		for (const auto& argument: arguments) quoted.append(msysArgument(argument));
		process.setNativeArguments(quoted.join(u' '));
		arguments.clear();
	}
	if (!QFileInfo(program).isAbsolute() || inside(linuxRoot()) || inside(QCoreApplication::applicationDirPath())) return;
	const auto initial = initialEnvironment();
	for (const auto& name: {QStringLiteral("HOME"), QStringLiteral("XDG_CONFIG_HOME"), QStringLiteral("XDG_STATE_HOME"),
	                        QStringLiteral("XDG_CACHE_HOME"), QStringLiteral("XDG_DATA_HOME")})
	{
		if (env.value(name) != environmentValue(name)) continue;
		if (initial.contains(name)) env.insert(name, initial.value(name));
		else env.remove(name);
	}
	process.setProcessEnvironment(env);
}

bool readVirtualFile(const QString& path, QByteArray& data) {
	if (isDrmPath(path)) return readDrmFile(path, data);
	if (path == QStringLiteral("/proc/cpuinfo")) data = cpuInfo();
	else if (path == QStringLiteral("/proc/uptime")) data = uptime();
	else if (path == QStringLiteral("/proc/meminfo")) data = meminfo();
	else if (path == QStringLiteral("/proc/stat")) data = stat();
	else if (path == QStringLiteral("/proc/net/dev")) data = netdev();
	else if (path == QStringLiteral("/proc/loadavg")) data = loadavg();
	else return false;
	return true;
}

namespace {

HANDLE sessionJob() {
	static auto* job = [] {
		auto* handle = CreateJobObjectW(nullptr, nullptr);
		if (handle == nullptr) return handle;
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits {};
		limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		SetInformationJobObject(handle, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
		return handle;
	}();
	return job;
}

QString quoteArgument(const QString& argument) {
	if (!argument.isEmpty() && !argument.contains(QRegularExpression(QStringLiteral(R"([\s"])")))) return argument;
	QString quoted = QStringLiteral("\"");
	qsizetype backslashes = 0;
	for (const auto c: argument) {
		if (c == '\\') {
			++backslashes;
			continue;
		}
		if (c == '"') quoted += QString(backslashes * 2 + 1, '\\');
		else quoted += QString(backslashes, '\\');
		backslashes = 0;
		quoted += c;
	}
	quoted += QString(backslashes * 2, '\\');
	quoted += '"';
	return quoted;
}

} // namespace

namespace {

// Bash only to start one program costs a whole process more, some 20 ms between the key and what it does. Names that
// bash would not take for a plain program of ours are left to it.
bool plainCommand(const QString& command, const QProcessEnvironment& env, QString& program, QStringList& arguments) {
	static const QRegularExpression plain(QStringLiteral("^[A-Za-z0-9_@%+:,. -]+$"));
	static const QSet<QString> builtins {
	    QStringLiteral("."),       QStringLiteral(":"),        QStringLiteral("alias"),   QStringLiteral("bg"),
	    QStringLiteral("bind"),    QStringLiteral("break"),    QStringLiteral("builtin"), QStringLiteral("caller"),
	    QStringLiteral("case"),    QStringLiteral("cd"),       QStringLiteral("command"), QStringLiteral("compgen"),
	    QStringLiteral("complete"), QStringLiteral("compopt"), QStringLiteral("continue"), QStringLiteral("coproc"),
	    QStringLiteral("declare"), QStringLiteral("dirs"),     QStringLiteral("disown"),  QStringLiteral("echo"),
	    QStringLiteral("enable"),  QStringLiteral("eval"),     QStringLiteral("exec"),    QStringLiteral("exit"),
	    QStringLiteral("export"),  QStringLiteral("false"),    QStringLiteral("fc"),      QStringLiteral("fg"),
	    QStringLiteral("for"),     QStringLiteral("function"), QStringLiteral("getopts"), QStringLiteral("hash"),
	    QStringLiteral("help"),    QStringLiteral("history"),  QStringLiteral("if"),      QStringLiteral("jobs"),
	    QStringLiteral("kill"),    QStringLiteral("let"),      QStringLiteral("local"),   QStringLiteral("logout"),
	    QStringLiteral("mapfile"), QStringLiteral("popd"),     QStringLiteral("printf"),  QStringLiteral("pushd"),
	    QStringLiteral("pwd"),     QStringLiteral("read"),     QStringLiteral("readarray"), QStringLiteral("readonly"),
	    QStringLiteral("return"),  QStringLiteral("select"),   QStringLiteral("set"),     QStringLiteral("shift"),
	    QStringLiteral("shopt"),   QStringLiteral("source"),   QStringLiteral("suspend"), QStringLiteral("test"),
	    QStringLiteral("time"),    QStringLiteral("times"),    QStringLiteral("trap"),    QStringLiteral("true"),
	    QStringLiteral("type"),    QStringLiteral("typeset"),  QStringLiteral("ulimit"),  QStringLiteral("umask"),
	    QStringLiteral("unalias"), QStringLiteral("unset"),    QStringLiteral("until"),   QStringLiteral("wait"),
	    QStringLiteral("while"),
	};
	if (!plain.match(command).hasMatch() || env.contains(QStringLiteral("BASH_ENV"))) return false;
	// A dot may put folders of its own before ours.
	const auto ours = linuxPathDirectories();
	if (!env.value(QStringLiteral("PATH")).startsWith(ours.join(u';'), Qt::CaseInsensitive)) return false;
	auto words = command.split(u' ', Qt::SkipEmptyParts);
	if (words.size() > 1 && words.first() == QStringLiteral("exec")) words.removeFirst();
	if (words.isEmpty() || words.first().startsWith(u'-') || builtins.contains(words.first())) return false;

	const auto name = words.takeFirst();
	for (const auto& dir: ours) {
		const QDir directory(dir);
		// A script, which bash finds before a program of the same name.
		if (QFileInfo(directory.filePath(name)).isFile()) return false;
		const auto candidate = directory.filePath(name + QStringLiteral(".exe"));
		if (!QFileInfo(candidate).isFile()) continue;
		program = candidate;
		arguments = words;
		return true;
	}
	return false;
}

} // namespace

void prepareShellCommand(QProcess& process, const QString& command, const QHash<QString, QString>& environment) {
	auto env = linuxEnvironment(initialEnvironment());
	for (auto it = environment.cbegin(); it != environment.cend(); ++it) env.insert(it.key(), it.value());
	preferNativeBackends(env);
	process.setProcessEnvironment(env);
	QString program = QStringLiteral("bash");
	QStringList arguments {QStringLiteral("-c"), command};
	plainCommand(command, env, program, arguments);
	prepareCommand(process, program, arguments);
	process.setProgram(program);
	process.setArguments(arguments);
	process.setWorkingDirectory(env.value(QStringLiteral("HOME")));
	process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
		args->flags &= ~static_cast<DWORD>(CREATE_NEW_CONSOLE);
		args->flags |= CREATE_NO_WINDOW;
	});
}

bool spawn(const QProcess& process, bool session) {
	auto commandLine = quoteArgument(QDir::toNativeSeparators(process.program()));
	for (const auto& argument: process.arguments()) commandLine += ' ' + quoteArgument(argument);
	if (!process.nativeArguments().isEmpty()) commandLine += ' ' + process.nativeArguments();
	std::wstring environment;
	for (const auto& entry: process.processEnvironment().toStringList()) environment += entry.toStdWString() + L'\0';
	environment += L'\0';
	auto command = commandLine.toStdWString();
	const auto directory = QDir::toNativeSeparators(process.workingDirectory()).toStdWString();

	SECURITY_ATTRIBUTES inheritable {sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
	const auto openNul = [&inheritable] {
		return CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
		                   OPEN_EXISTING, 0, nullptr);
	};
	HANDLE standard[3] = {openNul(), openNul(), openNul()};
	const auto haveNul = std::ranges::none_of(standard, [](HANDLE h) { return h == INVALID_HANDLE_VALUE; });
	std::vector<char> attributeBuffer;
	LPPROC_THREAD_ATTRIBUTE_LIST attributes = nullptr;
	if (haveNul) {
		SIZE_T size = 0;
		InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
		attributeBuffer.resize(size);
		attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
		if (!InitializeProcThreadAttributeList(attributes, 1, 0, &size)) {
			attributes = nullptr;
		} else if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, standard, sizeof(standard),
		                                      nullptr, nullptr))
		{
			DeleteProcThreadAttributeList(attributes);
			attributes = nullptr;
		}
	}

	STARTUPINFOEXW startup {};
	startup.StartupInfo.cb = attributes ? sizeof(startup) : sizeof(STARTUPINFOW);
	if (attributes) {
		startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		startup.StartupInfo.hStdInput = standard[0];
		startup.StartupInfo.hStdOutput = standard[1];
		startup.StartupInfo.hStdError = standard[2];
		startup.lpAttributeList = attributes;
	}
	PROCESS_INFORMATION info {};
	auto flags = CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP;
	if (attributes) flags |= EXTENDED_STARTUPINFO_PRESENT;
	const auto created = CreateProcessW(nullptr, command.data(), nullptr, nullptr, attributes ? TRUE : FALSE, flags,
	                                    environment.data(), directory.empty() ? nullptr : directory.c_str(),
	                                    &startup.StartupInfo, &info);
	if (attributes) DeleteProcThreadAttributeList(attributes);
	for (auto* handle: standard) {
		if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
	}
	if (!created) return false;
	if (auto* job = session ? sessionJob() : nullptr) AssignProcessToJobObject(job, info.hProcess);
	ResumeThread(info.hThread);
	CloseHandle(info.hThread);
	CloseHandle(info.hProcess);
	return true;
}

int run(const QString& command, const QHash<QString, QString>& environment, int timeoutMs) {
	QProcess process;
	prepareShellCommand(process, command, environment);
	process.setStandardInputFile(QProcess::nullDevice());
	process.start();
	if (!process.waitForFinished(timeoutMs)) {
		process.kill();
		return -1;
	}
	return process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1;
}

} // namespace riceport::runtime
