#include "tray_menu_link.hpp"

#include <array>

#include <shlobj.h>

#include <qcryptographichash.h>
#include <qdir.h>
#include <qfile.h>
#include <qfileinfo.h>
#include <qlogging.h>
#include <qloggingcategory.h>

#include "elevated_helper/client.hpp"
#include "park_hook/park32_bridge.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logTrayMenuLink, "quickshell.windows.traymenu", QtWarningMsg);

using SetSinkFn = void (*)(HWND);
using SetTraceFn = void (*)(BOOL);
using WantFn = void (*)(DWORD);
using WantFamilyFn = void (*)(DWORD, const DWORD*, int);
using ReleaseFn = void (*)();
using ForgetFn = void (*)(DWORD);
using ActiveFn = BOOL (*)(LONG, HWND*, DWORD*);
using AnswerFn = void (*)(LONG, HMENU, int, UINT);

struct Link {
	HMODULE module = nullptr;
	QString path;
	SetSinkFn setSink = nullptr;
	SetTraceFn setTrace = nullptr;
	WantFn want = nullptr;
	WantFamilyFn wantFamily = nullptr;
	ReleaseFn release = nullptr;
	ForgetFn forget = nullptr;
	ActiveFn active = nullptr;
	AnswerFn answer = nullptr;
	HWND sink = nullptr;
};

constexpr LONG ELEVATED_SEQ = 0x40000000;
constexpr const wchar_t* ELEVATED_SINK_CLASS = L"RiceportTrayMenuElevatedSink";

Link& link() {
	static Link instance;
	return instance;
}

Link& elevatedLink() {
	static Link instance;
	return instance;
}

QString elevatedParkPath() {
	PWSTR folder = nullptr;
	if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &folder))) return {};
	const auto path = QString::fromWCharArray(folder) + QStringLiteral("\\Riceport\\qs-window-park.dll");
	CoTaskMemFree(folder);
	return path;
}

bool loadFrom(Link& state, const QString& path);

bool load() {
	auto& state = link();
	if (state.module != nullptr) return true;
	return loadFrom(state, parkHookCopyPath());
}

LRESULT CALLBACK elevatedSinkProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	auto* sink = link().sink;
	if (sink != nullptr && msg == traymenu::reportMessage()) {
		PostMessageW(sink, msg, wParam | ELEVATED_SEQ, lParam);
		return 0;
	}
	if (sink != nullptr && msg == traymenu::ownMenuMessage()) {
		PostMessageW(sink, msg, wParam, lParam);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool loadElevated() {
	auto& state = elevatedLink();
	if (state.module != nullptr) return true;
	static auto tried = false;
	if (tried) return false;
	tried = true;
	if (!loadFrom(state, elevatedParkPath())) return false;
	auto* instance = GetModuleHandleW(nullptr);
	WNDCLASSEXW windowClass {};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.lpfnWndProc = &elevatedSinkProc;
	windowClass.hInstance = instance;
	windowClass.lpszClassName = ELEVATED_SINK_CLASS;
	RegisterClassExW(&windowClass);
	state.sink = CreateWindowExW(0, ELEVATED_SINK_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
	if (state.sink != nullptr) state.setSink(state.sink);
	return true;
}

constexpr LONG BRIDGE_SEQ = 0x20000000;
constexpr const wchar_t* BRIDGE_SINK_CLASS = L"RiceportTrayMenuPark32Sink";
constexpr DWORD BRIDGE_START_MS = 2000;

struct Bridge {
	HWND window = nullptr;
	HWND sink = nullptr;
	bool trace = false;
};

Bridge& bridge() {
	static Bridge instance;
	return instance;
}

QString bridgeHostPath() {
	return QFileInfo(parkHookSourcePath()).absolutePath() + QStringLiteral("/")
	     + QString::fromWCharArray(park32::HOST_NAME);
}

bool is32Bit(HWND owner) {
	DWORD pid = 0;
	GetWindowThreadProcessId(owner, &pid);
	if (pid == 0) return false;
	auto* process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (process == nullptr) return false;
	BOOL wow = FALSE;
	const auto ok = IsWow64Process(process, &wow) != FALSE;
	CloseHandle(process);
	return ok && wow != FALSE;
}

LRESULT bridgeCall(const park32::Request& request) {
	auto& state = bridge();
	if (state.window == nullptr || IsWindow(state.window) == FALSE) return 0;
	COPYDATASTRUCT data {
	    .dwData = park32::COPYDATA_TAG,
	    .cbData = sizeof(request),
	    .lpData = const_cast<park32::Request*>(&request), // NOLINT
	};
	DWORD_PTR result = 0;
	if (SendMessageTimeoutW(state.window, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG, 500, &result) == 0) {
		return 0;
	}
	return static_cast<LRESULT>(result);
}

bool bridgeRunning() { return bridge().window != nullptr && IsWindow(bridge().window) != FALSE; }

LRESULT CALLBACK bridgeSinkProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	auto* sink = link().sink;
	if (sink != nullptr && msg == traymenu::reportMessage()) {
		PostMessageW(sink, msg, wParam | BRIDGE_SEQ, lParam);
		return 0;
	}
	if (sink != nullptr && msg == traymenu::ownMenuMessage()) {
		PostMessageW(sink, msg, wParam, lParam);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void configureBridge() {
	auto& state = bridge();
	if (state.sink == nullptr) {
		auto* instance = GetModuleHandleW(nullptr);
		WNDCLASSEXW windowClass {};
		windowClass.cbSize = sizeof(windowClass);
		windowClass.lpfnWndProc = &bridgeSinkProc;
		windowClass.hInstance = instance;
		windowClass.lpszClassName = BRIDGE_SINK_CLASS;
		RegisterClassExW(&windowClass);
		state.sink = CreateWindowExW(0, BRIDGE_SINK_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
	}
	park32::Request sink;
	sink.op = park32::Op::SetSink;
	sink.a = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(state.sink)); // NOLINT
	bridgeCall(sink);
	park32::Request trace;
	trace.op = park32::Op::SetTrace;
	trace.a = state.trace ? 1 : 0;
	bridgeCall(trace);
}

HWND findBridge() { return FindWindowExW(HWND_MESSAGE, nullptr, park32::WINDOW_CLASS, nullptr); }

bool startBridge() {
	auto& state = bridge();
	if (bridgeRunning()) return true;
	state.window = findBridge();
	if (state.window == nullptr) {
		const auto host = QDir::toNativeSeparators(bridgeHostPath());
		if (!QFileInfo::exists(host)) return false;
		auto command = QStringLiteral("\"%1\" --shell %2").arg(host).arg(GetCurrentProcessId()).toStdWString();
		STARTUPINFOW startup {};
		startup.cb = sizeof(startup);
		PROCESS_INFORMATION process {};
		if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) == FALSE) {
			qCWarning(logTrayMenuLink) << "Can't start" << host << "for 32-bit tray menus:" << GetLastError();
			return false;
		}
		CloseHandle(process.hThread);
		const auto started = GetTickCount();
		while (state.window == nullptr && GetTickCount() - started < BRIDGE_START_MS) {
			if (WaitForSingleObject(process.hProcess, 20) == WAIT_OBJECT_0) break;
			state.window = findBridge();
		}
		CloseHandle(process.hProcess);
		if (state.window == nullptr) {
			qCWarning(logTrayMenuLink) << host << "did not come up for 32-bit tray menus";
			return false;
		}
		qCDebug(logTrayMenuLink) << "32-bit tray menus go through" << host;
	}
	configureBridge();
	return true;
}

void bridgeWant(DWORD pid, const DWORD* family, int count) {
	if (!bridgeRunning()) return;
	park32::Request request;
	request.op = park32::Op::WantFamily;
	request.a = pid;
	request.count = count < park32::MAX_FAMILY ? count : park32::MAX_FAMILY;
	for (int i = 0; i < request.count; i++) request.family[i] = family[i];
	bridgeCall(request);
}

void bridgeSimple(park32::Op op, std::int64_t a = 0) {
	if (!bridgeRunning()) return;
	park32::Request request;
	request.op = op;
	request.a = a;
	bridgeCall(request);
}

template <typename Fn>
void each(Fn fn) {
	if (load()) fn(link());
	if (loadElevated()) fn(elevatedLink());
}

bool loadFrom(Link& state, const QString& path) {
	if (path.isEmpty() || !QFileInfo::exists(path)) return false;

	auto* module = LoadLibraryW(reinterpret_cast<LPCWSTR>(path.utf16())); // NOLINT
	if (module == nullptr) {
		qCWarning(logTrayMenuLink) << "Can't load" << path << "for tray menus:" << GetLastError();
		return false;
	}

	auto setSink = reinterpret_cast<SetSinkFn>(GetProcAddress(module, "qsTrayMenuSetSink")); // NOLINT
	auto setTrace = reinterpret_cast<SetTraceFn>(GetProcAddress(module, "qsTrayMenuSetTrace")); // NOLINT
	auto want = reinterpret_cast<WantFn>(GetProcAddress(module, "qsTrayMenuWant"));          // NOLINT
	auto active = reinterpret_cast<ActiveFn>(GetProcAddress(module, "qsTrayMenuActive"));    // NOLINT
	auto answer = reinterpret_cast<AnswerFn>(GetProcAddress(module, "qsTrayMenuAnswer"));    // NOLINT
	if (setSink == nullptr || want == nullptr || active == nullptr || answer == nullptr) {
		qCInfo(logTrayMenuLink) << path << "has no tray menu support";
		FreeLibrary(module);
		return false;
	}

	state = Link {
	    .module = module,
	    .path = path,
	    .setSink = setSink,
	    .setTrace = setTrace,
	    .want = want,
	    .wantFamily = reinterpret_cast<WantFamilyFn>(GetProcAddress(module, "qsTrayMenuWantFamily")), // NOLINT
	    .release = reinterpret_cast<ReleaseFn>(GetProcAddress(module, "qsTrayMenuOwnRelease")),       // NOLINT
	    .forget = reinterpret_cast<ForgetFn>(GetProcAddress(module, "qsTrayMenuForget")),             // NOLINT
	    .active = active,
	    .answer = answer,
	    .sink = state.sink,
	};
	if (state.sink != nullptr) state.setSink(state.sink);
	qCDebug(logTrayMenuLink) << "Tray menus go through" << path;
	return true;
}

} // namespace

QString parkHookSourcePath() {
	wchar_t exe[MAX_PATH] {};
	GetModuleFileNameW(nullptr, exe, MAX_PATH);
	const auto dir = QFileInfo(QString::fromWCharArray(exe)).absolutePath();
	return dir + QStringLiteral("/qs-window-park.dll");
}

QString parkHookCopyPath() {
	const auto source = parkHookSourcePath();
	QFile image(source);
	if (!image.open(QIODevice::ReadOnly)) return {};
	const auto stamp =
	    QString::fromLatin1(QCryptographicHash::hash(image.readAll(), QCryptographicHash::Sha256).toHex().left(16));
	const auto dir = QFileInfo(source).absolutePath();
	return QDir::toNativeSeparators(dir + QStringLiteral("/park/qs-window-park-%1.dll").arg(stamp));
}

namespace traymenu {

bool available() { return load(); }

UINT reportMessage() {
	static const UINT message = RegisterWindowMessageW(L"RiceportTrayMenuReport");
	return message;
}

UINT ownMenuMessage() {
	static const UINT message = RegisterWindowMessageW(L"RiceportTrayMenuOwnWindow");
	return message;
}

void setSink(HWND sink) {
	link().sink = sink;
	if (load()) link().setSink(sink);
	loadElevated();
}

void setTrace(bool enabled) {
	bridge().trace = enabled;
	bridgeSimple(park32::Op::SetTrace, enabled ? 1 : 0);
	each([enabled](Link& state) {
		if (state.setTrace != nullptr) state.setTrace(enabled ? TRUE : FALSE);
	});
}

void want(DWORD pid) {
	bridgeWant(pid, &pid, 1);
	each([pid](Link& state) { state.want(pid); });
}

void wantFamily(DWORD pid, const DWORD* family, int count) {
	bridgeWant(pid, family, count);
	each([&](Link& state) {
		if (state.wantFamily != nullptr) state.wantFamily(pid, family, count);
		else state.want(pid);
	});
}

void forget(DWORD pid) {
	bridgeSimple(park32::Op::Forget, pid);
	each([pid](Link& state) {
		if (state.forget != nullptr) state.forget(pid);
	});
}

void releaseOwnMenu() {
	bridgeSimple(park32::Op::Release);
	each([](Link& state) {
		if (state.release != nullptr) state.release();
	});
}

UINT ownCloseMessage() {
	static const UINT message = RegisterWindowMessageW(L"RiceportTrayMenuOwnClose");
	return message;
}

bool active(LONG seq, Report* report) {
	if ((seq & BRIDGE_SEQ) != 0) {
		park32::Request request;
		request.op = park32::Op::Active;
		request.a = seq & ~BRIDGE_SEQ;
		auto* owner = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(bridgeCall(request))); // NOLINT
		if (owner == nullptr) return false;
		if (report != nullptr) *report = Report {.owner = owner, .thread = GetWindowThreadProcessId(owner, nullptr)};
		return true;
	}
	const auto elevated = (seq & ELEVATED_SEQ) != 0;
	if (elevated ? !loadElevated() : !load()) return false;
	auto& state = elevated ? elevatedLink() : link();
	HWND owner = nullptr;
	DWORD thread = 0;
	if (state.active(seq & ~ELEVATED_SEQ, &owner, &thread) == FALSE) return false;
	if (report != nullptr) *report = Report {.owner = owner, .thread = thread};
	return true;
}

void answer(LONG seq, HMENU menu, int pos, UINT id) {
	if ((seq & BRIDGE_SEQ) != 0) {
		park32::Request request;
		request.op = park32::Op::Answer;
		request.a = seq & ~BRIDGE_SEQ;
		request.b = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(menu)); // NOLINT
		request.c = pos;
		request.d = id;
		bridgeCall(request);
		return;
	}
	const auto elevated = (seq & ELEVATED_SEQ) != 0;
	if (elevated ? !loadElevated() : !load()) return;
	(elevated ? elevatedLink() : link()).answer(seq & ~ELEVATED_SEQ, menu, pos, id);
}

void prepareFor(HWND owner) {
	if (owner != nullptr && is32Bit(owner)) {
		park32::Request request;
		request.op = park32::Op::Hook;
		request.a = GetWindowThreadProcessId(owner, nullptr);
		const auto result = startBridge() ? bridgeCall(request) : 0;
		if (result <= 0) {
			qCInfo(logTrayMenuLink) << "The 32-bit bridge could not load the park DLL for tray window" << owner
			                        << "thread" << request.a << "error" << -result;
		}
		return;
	}
	if (!reachable(owner)) return;
	if (!elevated::hookTrayMenu(owner)) {
		qCInfo(logTrayMenuLink) << "The elevated helper could not load the park DLL for tray window" << owner << GetLastError();
	}
}

bool reachable(HWND owner) {
	if (owner == nullptr) return false;
	if (is32Bit(owner)) return QFileInfo::exists(bridgeHostPath());
	return elevated::needsHelper(owner) && loadElevated();
}

} // namespace traymenu

} // namespace qs::windows
