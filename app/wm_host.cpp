#include "wm_host.hpp"

#include <atomic>
#include <cwchar>
#include <csignal>
#include <deque>
#include <cstdlib>
#include <exception>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <thread>
#include <utility>

#include <qcbormap.h>
#include <qcoreapplication.h>
#include <qdir.h>
#include <qguiapplication.h>
#include <qlogging.h>
#include <qprocess.h>
#include <qstring.h>
#include <qtimer.h>
#include <qwineventnotifier.h>

#include "black_box.hpp"
#include "hub.hpp"
#include "hypr_model.hpp"
#include "lua_config.hpp"
#include "runtime.hpp"
#include "shell_bridge.hpp"
#include "state_channel.hpp"
#include "state_link.hpp"
#include "supervisor.hpp"
#include "util.hpp"

#include <dbghelp.h>
#include <tlhelp32.h>

namespace riceport::wm {

namespace {

using Send = std::function<void(const QCborMap&)>;
using Broadcast = std::function<void(const QByteArray&, const QByteArray&)>;

constexpr auto LOCAL_ANSWER_TIMEOUT = std::chrono::seconds(2);

class HostBridge final: public qs::windows::ShellBridge {
public:
	HostBridge(Send send, Broadcast broadcast): send(std::move(send)), broadcast(std::move(broadcast)) {}

	void noteWindowExe(const QString& appId, const QString& exePath) override {
		this->send({{QStringLiteral("t"), QStringLiteral("windowExe")}, {QStringLiteral("app"), appId}, {QStringLiteral("exe"), exePath}});
	}

	void noteWindowClass(const QString& linuxClass, const QString& appId, const QString& exePath) override {
		this->send({{QStringLiteral("t"), QStringLiteral("windowClass")}, {QStringLiteral("class"), linuxClass}, {QStringLiteral("app"), appId}, {QStringLiteral("exe"), exePath}});
	}

	bool isShellWindow(HWND hwnd) override {
		DWORD pid = 0;
		GetWindowThreadProcessId(hwnd, &pid);
		return pid != 0 && pid != GetCurrentProcessId() && qs::windows::isRiceportProcess(pid);
	}

	void triggerGlobal(const QString& name) override {
		this->send({{QStringLiteral("t"), QStringLiteral("global")}, {QStringLiteral("name"), name}});
	}

	void globalKey(const QString& name, bool pressed) override {
		this->send({{QStringLiteral("t"), QStringLiteral("global")}, {QStringLiteral("name"), name}, {QStringLiteral("pressed"), pressed}});
	}

	void exec(const QString& commandLine) override {
		this->spawn(commandLine, qs::windows::LuaConfig::instance()->environment(), false);
	}

	void screenZoom(const QString& action) override {
		this->send({{QStringLiteral("t"), QStringLiteral("screenZoom")}, {QStringLiteral("action"), action}});
	}

	void submap(const QString& name) override {
		this->send({{QStringLiteral("t"), QStringLiteral("submap")}, {QStringLiteral("name"), name}});
	}

	void publishEvent(const QByteArray& name, const QByteArray& data) override {
		this->broadcast(name, data);
	}

	void spawn(const QString& command, const QHash<QString, QString>& environment, bool session) override {
		QProcess process;
		runtime::prepareShellCommand(process, command, environment);
		if (!runtime::spawn(process, session)) qWarning() << "Could not start" << command;
	}

	int run(const QString& command, const QHash<QString, QString>& environment) override {
		return runtime::run(command, environment);
	}

	QString environmentValue(const QString& name) override { return runtime::environmentValue(name); }

	std::atomic<DWORD> shellPid = 0;

private:
	Send send;
	Broadcast broadcast;
};

class SessionSentinel final: public QObject {
public:
	explicit SessionSentinel(HostBridge* bridge, QObject* parent): QObject(parent), bridge(bridge) {
		this->finder.setInterval(500);
		QObject::connect(&this->finder, &QTimer::timeout, this, &SessionSentinel::find);
		this->start();
	}

	~SessionSentinel() override {
		this->notifier.reset();
		if (this->process != nullptr) CloseHandle(this->process);
	}

private:
	void start() {
		const auto now = GetTickCount64();
		while (!this->starts.empty() && now - this->starts.front() > 60000) this->starts.pop_front();
		if (this->starts.size() >= 5) {
			qWarning() << "The Hyprland session sentinel keeps ending; not starting it again";
			return;
		}
		this->starts.push_back(now);
		this->bridge->spawn(QStringLiteral("exec Hyprland"), qs::windows::LuaConfig::instance()->environment(), true);
		this->attempts = 0;
		this->finder.start();
	}

	void find() {
		if (++this->attempts > 20) {
			this->finder.stop();
			qWarning() << "The Hyprland session sentinel did not start";
			return;
		}
		DWORD session = 0;
		ProcessIdToSessionId(GetCurrentProcessId(), &session);
		DWORD found = 0;
		auto* snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		if (snapshot == INVALID_HANDLE_VALUE) return;
		PROCESSENTRY32W entry {sizeof(entry)};
		for (auto more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
			DWORD processSession = 0;
			if (_wcsicmp(entry.szExeFile, L"Hyprland.exe") == 0 && ProcessIdToSessionId(entry.th32ProcessID, &processSession)
			    && processSession == session)
				found = entry.th32ProcessID;
		}
		CloseHandle(snapshot);
		if (found == 0) return;
		this->finder.stop();
		this->process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, found);
		if (this->process == nullptr) return;
		this->notifier = std::make_unique<QWinEventNotifier>(this->process);
		QObject::connect(this->notifier.get(), &QWinEventNotifier::activated, this, &SessionSentinel::ended);
	}

	void ended() {
		this->notifier.reset();
		DWORD code = 0;
		GetExitCodeProcess(this->process, &code);
		CloseHandle(this->process);
		this->process = nullptr;
		if (code == 128 + SIGINT || code == 128 + 9 || code == 128 + SIGTERM) {
			qWarning() << "Hyprland was stopped (exit code" << code << "): signing out of Windows";
			ExitWindowsEx(EWX_LOGOFF, SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED);
			return;
		}
		this->start();
	}

	HostBridge* bridge;
	QTimer finder;
	int attempts = 0;
	HANDLE process = nullptr;
	std::unique_ptr<QWinEventNotifier> notifier;
	std::deque<ULONGLONG> starts;
};

std::atomic<bool> crashing = false; // NOLINT

[[noreturn]] void restoreAndExit() {
	if (!crashing.exchange(true)) qs::windows::runCrashRestorers();
	TerminateProcess(GetCurrentProcess(), 1);
	for (;;) Sleep(INFINITE);
}

void writeCrashDump(EXCEPTION_POINTERS* info) {
	wchar_t base[MAX_PATH] {};
	if (GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH) == 0) return;
	wchar_t path[MAX_PATH * 2] {};
	std::swprintf(path, std::size(path), L"%ls\\Riceport\\logs\\riceport-wm-%llu.dmp", base, GetTickCount64());
	auto* file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) return;
	MINIDUMP_EXCEPTION_INFORMATION exception {.ThreadId = GetCurrentThreadId(), .ExceptionPointers = info, .ClientPointers = FALSE};
	MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file,
	                  static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo),
	                  info != nullptr ? &exception : nullptr, nullptr, nullptr);
	CloseHandle(file);
}

LONG WINAPI crashFilter(EXCEPTION_POINTERS* info) {
	writeCrashDump(info);
	qs::windows::blackbox::flushNow();
	restoreAndExit();
}

void installCrashHandler() {
	SetUnhandledExceptionFilter(&crashFilter);
	std::set_terminate([] { restoreAndExit(); });
	std::signal(SIGABRT, [](int) { restoreAndExit(); });
	_set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
		restoreAndExit();
	});
}

void serveHyprlandSockets(Hub& hub) {
	const auto signature = runtime::environmentValue(QStringLiteral("HYPRLAND_INSTANCE_SIGNATURE"));
	const auto runtimeDir = runtime::environmentValue(QStringLiteral("XDG_RUNTIME_DIR"));
	if (signature.isEmpty() || runtimeDir.isEmpty()) return;
	const auto directory = runtimeDir + QStringLiteral("/hypr/") + signature;
	QDir().mkpath(directory);
	const auto pipe = [&directory](const char* socket) {
		return (QStringLiteral("\\\\.\\pipe\\") + directory + QString::fromLatin1(socket)).toStdWString();
	};
	hub.serveAlso(pipe("/.socket.sock"), pipe("/.socket2.sock"));
}

// A compositor leaves its Wayland socket in XDG_RUNTIME_DIR for as long as the session lives, and session
// scripts (Serpantinum's serpantinumd) test it with [ -S ] to know the session is still there. MSYS reads a
// system file holding Cygwin's AF_LOCAL marker as a socket.
void announceWaylandSocket(QCoreApplication& app) {
	const auto display = runtime::environmentValue(QStringLiteral("WAYLAND_DISPLAY"));
	const auto runtimeDir = runtime::environmentValue(QStringLiteral("XDG_RUNTIME_DIR"));
	if (display.isEmpty() || runtimeDir.isEmpty()) return;
	const auto path = QDir::toNativeSeparators(runtimeDir + u'/' + display).toStdWString();
	SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
	const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_SYSTEM, nullptr);
	if (file == INVALID_HANDLE_VALUE) return;
	const char marker[] = "!<socket >0 s 00000000-00000000-00000000-00000000";
	DWORD written = 0;
	WriteFile(file, marker, sizeof(marker) - 1, &written, nullptr);
	CloseHandle(file);
	QObject::connect(&app, &QCoreApplication::aboutToQuit, [path] {
		SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
		DeleteFileW(path.c_str());
	});
}

std::string answerHyprland(qs::windows::HyprModel* model, const std::string& text, const Hub::Forward& forward) {
	std::string result;
	for (const auto& command: qs::windows::HyprModel::split(QString::fromStdString(text))) {
		auto promise = std::make_shared<std::promise<std::optional<QByteArray>>>();
		auto future = promise->get_future();
		QMetaObject::invokeMethod(model, [model, command, promise] { promise->set_value(model->answer(command)); }, Qt::QueuedConnection);
		std::string reply;
		if (future.wait_for(LOCAL_ANSWER_TIMEOUT) != std::future_status::ready) {
			reply = "window manager did not answer";
		} else if (auto local = future.get()) {
			reply = local->toStdString();
		} else {
			reply = forward((command.json ? "j/" : "") + command.text.toStdString());
		}
		if (!result.empty()) result += "\n\n";
		result += reply;
	}
	return result;
}

} // namespace

int runWindowManager(Hub& hub, const std::wstring& shellCommandLine, bool session) {
	int argc = 1;
	char name[] = "riceport-wm";
	char* argv[] = {name, nullptr};
	installCrashHandler();
	qs::windows::blackbox::start();
	QGuiApplication app(argc, argv);
	QGuiApplication::setQuitOnLastWindowClosed(false);

	runtime::configure({
	    .product = QStringLiteral(RICEPORT_PRODUCT_NAME),
	    .shellConfigPath = {},
	    .initialEnvironment = QProcessEnvironment::systemEnvironment(),
	});

	auto* link = qs::windows::StateLink::instance();
	auto* server = new state::Server(
	    [link](const QCborMap& command) { link->handle(command); },
	    [link](const QCborMap& request) { return link->query(request); },
	    &app
	);
	const auto toShell = [server](const QCborMap& message) { server->send(message); };
	const auto toSubscribers = [&hub](const QByteArray& name, const QByteArray& data) {
		auto line = name + ">>" + data;
		line.replace('\n', ' ');
		hub.broadcast(line.toStdString());
	};
	auto* bridge = new HostBridge(toShell, toSubscribers);
	qs::windows::ShellBridge::install(bridge);

	QObject::connect(server, &state::Server::clientConnected, &app, [server, bridge, link, toShell]() {
		const auto pid = static_cast<DWORD>(server->clientProcessId());
		bridge->shellPid.store(pid);
		qs::windows::setShellProcess(pid);
		link->attach(toShell);
	});
	if (!server->listen(state::pipeName())) return 4;
	link->attach(toShell);

	auto* model = new qs::windows::HyprModel(toSubscribers, &app);
	hub.setLocal([model](const std::string& text, const Hub::Forward& forward) {
		return answerHyprland(model, text, forward);
	});
	serveHyprlandSockets(hub);
	if (session) {
		announceWaylandSocket(app);
		qs::windows::LuaConfig::instance()->setStartsShell(true);
		link->loadHyprlandConfig();
		// What GNOME's thumbnailer is on Linux: keeps the pictures' thumbnails ready for the dots.
		bridge->spawn(QStringLiteral("exec riceport-thumbnailer"), qs::windows::LuaConfig::instance()->environment(), true);
		new SessionSentinel(bridge, &app);
	}

	if (!shellCommandLine.empty()) {
		std::thread([shellCommandLine]() {
			superviseShell(shellCommandLine);
			QMetaObject::invokeMethod(QCoreApplication::instance(), &QCoreApplication::quit, Qt::QueuedConnection);
		}).detach();
	}
	return QGuiApplication::exec();
}

} // namespace riceport::wm
