#include "park_hook_host.hpp"

#include <algorithm>
#include <atomic>
#include <utility>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <psapi.h>
#include <qcoreapplication.h>
#include <qcryptographichash.h>
#include <qdatetime.h>
#include <qdir.h>
#include <qfile.h>
#include <qfileinfo.h>
#include <qlogging.h>
#include <qloggingcategory.h>

#include "park_hook/game_rules.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logParkHook, "quickshell.windows.parkhook", QtWarningMsg);

constexpr const wchar_t* PARK_PROP = L"qs.parked";
constexpr UINT MSG_APPLY = WM_APP + 1;
constexpr int GAME_SCAN_MS = 3000;
constexpr int GAME_BAR_READ_MS = 60000;

using SetEnabled = void (*)(BOOL, DWORD);
using SetExcluded = void (*)(const wchar_t* const*, int);
using Shutdown = void (*)();

std::atomic<SetEnabled> gSetEnabled = nullptr;   // NOLINT
std::atomic<SetExcluded> gSetExcluded = nullptr; // NOLINT
std::atomic<bool> gStopping = false;              // NOLINT
std::atomic<DWORD> gThreadId = 0;                // NOLINT
std::atomic<bool> gWanted = false;               // NOLINT
std::atomic<bool> gParking = false;              // NOLINT
std::once_flag gThreadOnce;                      // NOLINT
std::thread gHookThread;                          // NOLINT

QString dllCopy() {
	wchar_t exe[MAX_PATH] {};
	GetModuleFileNameW(nullptr, exe, MAX_PATH);
	const auto dir = QFileInfo(QString::fromWCharArray(exe)).absolutePath();
	const auto source = dir + QStringLiteral("/qs-window-park.dll");
	const QFileInfo info(source);
	if (!info.exists()) return {};
	QFile image(source);
	if (!image.open(QIODevice::ReadOnly)) return {};
	const auto stamp = QString::fromLatin1(QCryptographicHash::hash(image.readAll(), QCryptographicHash::Sha256).toHex().left(16));
	QDir folder(dir + QStringLiteral("/park"));
	if (!folder.exists() && !folder.mkpath(QStringLiteral("."))) return {};
	const auto name = QStringLiteral("qs-window-park-%1.dll").arg(stamp);
	for (const auto& old: folder.entryList({QStringLiteral("qs-window-park-*.dll")}, QDir::Files)) {
		if (old != name) folder.remove(old);
	}
	const auto copy = folder.filePath(name);
	if (!QFileInfo::exists(copy) && !QFile::copy(source, copy)) return {};
	return QDir::toNativeSeparators(copy);
}

void hookThread() {
	MSG msg {};
	PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
	gThreadId.store(GetCurrentThreadId());

	const auto path = dllCopy();
	auto* module = path.isEmpty() ? nullptr : LoadLibraryW(reinterpret_cast<LPCWSTR>(path.utf16()));
	auto* proc = module == nullptr ? nullptr
	                               : reinterpret_cast<HOOKPROC>(GetProcAddress(module, "qsParkCallWndProc")); // NOLINT
	auto set = module == nullptr ? nullptr
	                             : reinterpret_cast<SetEnabled>(GetProcAddress(module, "qsParkSetEnabled")); // NOLINT
	auto exclude = module == nullptr
	                 ? nullptr
	                 : reinterpret_cast<SetExcluded>(GetProcAddress(module, "qsParkSetExcluded")); // NOLINT
	auto shutdown = module == nullptr
	                    ? nullptr
	                    : reinterpret_cast<Shutdown>(GetProcAddress(module, "qsParkShutdown")); // NOLINT
	if (proc == nullptr || set == nullptr || exclude == nullptr) {
		qCWarning(logParkHook) << "The window park hook DLL is missing; new windows are parked from the shell only.";
		if (module != nullptr) FreeLibrary(module);
		return;
	}
	set(gParking.load() ? TRUE : FALSE, GetCurrentProcessId());
	gSetExcluded.store(exclude);
	gSetEnabled.store(set);
	gThreadId.store(GetCurrentThreadId());
	QMetaObject::invokeMethod(ParkHook::instance(), [] { ParkHook::instance()->pushExcluded(); }, Qt::QueuedConnection);

	HHOOK hook = nullptr;
	auto apply = [&]() {
		const auto wanted = gWanted.load();
		if (wanted && hook == nullptr) {
			set(gParking.load() ? TRUE : FALSE, GetCurrentProcessId());
			hook = SetWindowsHookExW(WH_CALLWNDPROC, proc, module, 0);
			qCDebug(logParkHook) << "Window park hook" << (hook != nullptr ? "installed" : "failed");
		} else if (!wanted && hook != nullptr) {
			if (shutdown != nullptr) shutdown();
			UnhookWindowsHookEx(hook);
			hook = nullptr;
			qCDebug(logParkHook) << "Window park hook removed";
		}
	};
	apply();
	if (gStopping.load()) PostQuitMessage(0);
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		if (msg.hwnd == nullptr && msg.message == MSG_APPLY) apply();
		else DispatchMessageW(&msg);
	}
	if (shutdown != nullptr) shutdown();
	else set(FALSE, 0);
	if (hook != nullptr) UnhookWindowsHookEx(hook);
	gSetEnabled.store(nullptr);
	gSetExcluded.store(nullptr);
	FreeLibrary(module);
}

} // namespace

ParkHook* ParkHook::instance() {
	static auto* hook = new ParkHook();
	return hook;
}

ParkHook::ParkHook(QObject* parent): QObject(parent) {
	QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &ParkHook::shutdown);
	this->gameTimer.setInterval(GAME_SCAN_MS);
	QObject::connect(&this->gameTimer, &QTimer::timeout, this, &ParkHook::scanGames);
	this->gameBarTimer.setInterval(GAME_BAR_READ_MS);
	QObject::connect(&this->gameBarTimer, &QTimer::timeout, this, &ParkHook::readGameBar);
	this->readGameBar();
	this->scanGames();
	this->gameTimer.start();
	this->gameBarTimer.start();
	this->apply();
}

void ParkHook::setAllowed(bool allowed) {
	if (allowed == this->allowed) return;
	this->allowed = allowed;
	this->apply();
}

void ParkHook::setExcluded(const QStringList& excluded) {
	if (excluded == this->excluded) return;
	this->excluded = excluded;
	this->seen.clear();
	this->pushExcluded();
	this->scanGames();
}

void ParkHook::setParking(bool parking) {
	gParking.store(parking);
	if (auto set = gSetEnabled.load()) set(parking ? TRUE : FALSE, GetCurrentProcessId());
}

void ParkHook::shutdown() {
	if (gStopping.exchange(true)) return;
	this->gameTimer.stop();
	this->gameBarTimer.stop();
	gWanted.store(false);
	gParking.store(false);
	if (auto set = gSetEnabled.load()) set(FALSE, 0);
	if (!gHookThread.joinable()) return;
	while (gThreadId.load() == 0) Sleep(1);
	PostThreadMessageW(gThreadId.load(), WM_QUIT, 0, 0);
	gHookThread.join();
}

void ParkHook::pushExcluded() {
	auto exclude = gSetExcluded.load();
	if (exclude == nullptr) return;
	std::vector<std::wstring> names;
	for (const auto& name: this->excluded) {
		const auto trimmed = name.trimmed();
		if (!trimmed.isEmpty()) names.push_back(trimmed.toStdWString());
	}
	std::vector<const wchar_t*> pointers;
	pointers.reserve(names.size());
	for (const auto& name: names) pointers.push_back(name.c_str());
	exclude(pointers.data(), static_cast<int>(pointers.size()));
}

void ParkHook::readGameBar() {
	QSet<QString> paths;
	HKEY children = nullptr;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, L"System\\GameConfigStore\\Children", 0, KEY_READ, &children)
	    == ERROR_SUCCESS)
	{
		wchar_t name[128] {};
		for (DWORD index = 0;; index++) {
			DWORD nameSize = static_cast<DWORD>(std::size(name));
			if (RegEnumKeyExW(children, index, name, &nameSize, nullptr, nullptr, nullptr, nullptr)
			    != ERROR_SUCCESS)
				break;
			wchar_t matched[MAX_PATH * 2] {};
			DWORD size = sizeof(matched) - sizeof(wchar_t);
			if (RegGetValueW(children, name, L"MatchedExeFullPath", RRF_RT_REG_SZ, nullptr, matched, &size)
			    == ERROR_SUCCESS)
				paths.insert(QString::fromWCharArray(matched).toLower());
		}
		RegCloseKey(children);
	}
	if (paths != this->gameBar) {
		this->gameBar = paths;
		this->seen.clear();
	}
}

bool ParkHook::isGame(const QString& path) const {
	const auto native = path.toStdWString();
	if (games::inGameLibrary(native.c_str())) return true;
	if (this->gameBar.contains(path.toLower())) return true;
	const auto name = QString::fromWCharArray(games::fileName(native.c_str()));
	return std::ranges::any_of(this->excluded, [&name](const QString& excluded) {
		return excluded.trimmed().compare(name, Qt::CaseInsensitive) == 0;
	});
}

void ParkHook::scanGames() {
	std::vector<DWORD> pids(4096);
	DWORD bytes = 0;
	if (!EnumProcesses(pids.data(), static_cast<DWORD>(pids.size() * sizeof(DWORD)), &bytes)) return;
	pids.resize(bytes / sizeof(DWORD));

	QHash<DWORD, bool> current;
	QString game;
	for (auto pid: pids) {
		if (pid == 0) continue;
		auto found = this->seen.constFind(pid);
		auto isGame = false;
		if (found != this->seen.cend()) {
			isGame = found.value();
		} else {
			auto* process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
			if (process != nullptr) {
				wchar_t path[MAX_PATH * 2] {};
				DWORD size = static_cast<DWORD>(std::size(path));
				if (QueryFullProcessImageNameW(process, 0, path, &size)) {
					isGame = this->isGame(QString::fromWCharArray(path, static_cast<qsizetype>(size)));
					if (isGame) game = QString::fromWCharArray(path, static_cast<qsizetype>(size));
				}
				CloseHandle(process);
			}
		}
		current.insert(pid, isGame);
	}
	this->seen = current;

	const auto running = std::ranges::any_of(current, [](bool isGame) { return isGame; });
	if (running == this->gameRunning) return;
	this->gameRunning = running;
	if (running) qCDebug(logParkHook) << "A game is running" << game << "; removing the window park hook";
	else qCDebug(logParkHook) << "No game running any more";
	this->apply();
}

void ParkHook::apply() {
	const auto wanted = this->allowed && !this->gameRunning;
	gWanted.store(wanted);
	this->installed = wanted;
	if (wanted && !gStopping.load()) {
		std::call_once(gThreadOnce, []() { gHookThread = std::thread(&hookThread); });
	}
	if (auto thread = gThreadId.load()) PostThreadMessageW(thread, MSG_APPLY, 0, 0);
	this->pushExcluded();
}

bool parkHookActive() { return gWanted.load() && gSetEnabled.load() != nullptr; }

bool parkedByHook(HWND hwnd) { return GetPropW(hwnd, PARK_PROP) != nullptr; }

RECT hookWanted(HWND hwnd) {
	RECT rect {};
	GetWindowRect(hwnd, &rect);
	auto width = rect.right - rect.left;
	auto height = rect.bottom - rect.top;
	if (GetPropW(hwnd, L"qs.pset") == nullptr) return rect;
	rect.left = static_cast<LONG>(reinterpret_cast<INT_PTR>(GetPropW(hwnd, L"qs.px"))); // NOLINT
	rect.top = static_cast<LONG>(reinterpret_cast<INT_PTR>(GetPropW(hwnd, L"qs.py")));  // NOLINT
	rect.right = rect.left + width;
	rect.bottom = rect.top + height;
	return rect;
}

void unmarkHook(HWND hwnd) {
	RemovePropW(hwnd, PARK_PROP);
	RemovePropW(hwnd, L"qs.px");
	RemovePropW(hwnd, L"qs.py");
	RemovePropW(hwnd, L"qs.pset");
}

} // namespace qs::windows
