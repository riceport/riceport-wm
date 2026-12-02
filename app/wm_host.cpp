#include "wm_host.hpp"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <functional>
#include <thread>
#include <utility>

#include <qcbormap.h>
#include <qcoreapplication.h>
#include <qguiapplication.h>
#include <qlogging.h>
#include <qprocess.h>
#include <qstring.h>

#include "runtime.hpp"
#include "shell_bridge.hpp"
#include "state_channel.hpp"
#include "state_link.hpp"
#include "supervisor.hpp"
#include "util.hpp"

namespace riceport::wm {

namespace {

using Send = std::function<void(const QCborMap&)>;

class HostBridge final: public qs::windows::ShellBridge {
public:
	explicit HostBridge(Send send): send(std::move(send)) {}

	void noteWindowExe(const QString& appId, const QString& exePath) override {
		this->send({{QStringLiteral("t"), QStringLiteral("windowExe")}, {QStringLiteral("app"), appId}, {QStringLiteral("exe"), exePath}});
	}

	bool isShellWindow(HWND hwnd) override {
		DWORD pid = 0;
		GetWindowThreadProcessId(hwnd, &pid);
		return pid != 0 && pid == this->shellPid.load();
	}

	void triggerGlobal(const QString& name) override {
		this->send({{QStringLiteral("t"), QStringLiteral("global")}, {QStringLiteral("name"), name}});
	}

	void exec(const QString& commandLine) override {
		this->send({{QStringLiteral("t"), QStringLiteral("exec")}, {QStringLiteral("line"), commandLine}});
	}

	void screenZoom(const QString& action) override {
		this->send({{QStringLiteral("t"), QStringLiteral("screenZoom")}, {QStringLiteral("action"), action}});
	}

	void submap(const QString& name) override {
		this->send({{QStringLiteral("t"), QStringLiteral("submap")}, {QStringLiteral("name"), name}});
	}

	void publishEvent(const QByteArray& name, const QByteArray& data) override {
		this->send({{QStringLiteral("t"), QStringLiteral("event")}, {QStringLiteral("name"), name}, {QStringLiteral("data"), data}});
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
};

std::atomic<bool> crashing = false; // NOLINT

[[noreturn]] void restoreAndExit() {
	if (!crashing.exchange(true)) qs::windows::runCrashRestorers();
	TerminateProcess(GetCurrentProcess(), 1);
	for (;;) Sleep(INFINITE);
}

LONG WINAPI crashFilter(EXCEPTION_POINTERS*) { restoreAndExit(); }

void installCrashHandler() {
	SetUnhandledExceptionFilter(&crashFilter);
	std::set_terminate([] { restoreAndExit(); });
	std::signal(SIGABRT, [](int) { restoreAndExit(); });
	_set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
		restoreAndExit();
	});
}

} // namespace

int runWindowManager(const std::wstring& shellCommandLine) {
	int argc = 1;
	char name[] = "riceport-wm";
	char* argv[] = {name, nullptr};
	installCrashHandler();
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
	auto* bridge = new HostBridge(toShell);
	qs::windows::ShellBridge::install(bridge);

	QObject::connect(server, &state::Server::clientConnected, &app, [server, bridge, link, toShell]() {
		const auto pid = static_cast<DWORD>(server->clientProcessId());
		bridge->shellPid.store(pid);
		qs::windows::setShellProcess(pid);
		link->attach(toShell);
	});
	if (!server->listen(state::pipeName())) return 4;
	link->attach(toShell);

	if (!shellCommandLine.empty()) {
		std::thread([shellCommandLine]() {
			superviseShell(shellCommandLine);
			QMetaObject::invokeMethod(QCoreApplication::instance(), &QCoreApplication::quit, Qt::QueuedConnection);
		}).detach();
	}
	return QGuiApplication::exec();
}

} // namespace riceport::wm
