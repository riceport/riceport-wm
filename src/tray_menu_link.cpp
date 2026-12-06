#include "tray_menu_link.hpp"

#include <qcryptographichash.h>
#include <qdir.h>
#include <qfile.h>
#include <qfileinfo.h>
#include <qlogging.h>
#include <qloggingcategory.h>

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

Link& link() {
	static Link instance;
	return instance;
}

bool load() {
	auto& state = link();
	if (state.module != nullptr) return true;
	const auto path = parkHookCopyPath();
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
}

void setTrace(bool enabled) {
	if (load() && link().setTrace != nullptr) link().setTrace(enabled ? TRUE : FALSE);
}

void want(DWORD pid) {
	if (load()) link().want(pid);
}

void wantFamily(DWORD pid, const DWORD* family, int count) {
	if (!load()) return;
	if (link().wantFamily != nullptr) link().wantFamily(pid, family, count);
	else link().want(pid);
}

void forget(DWORD pid) {
	if (load() && link().forget != nullptr) link().forget(pid);
}

void releaseOwnMenu() {
	if (load() && link().release != nullptr) link().release();
}

UINT ownCloseMessage() {
	static const UINT message = RegisterWindowMessageW(L"RiceportTrayMenuOwnClose");
	return message;
}

bool active(LONG seq, Report* report) {
	if (!load()) return false;
	HWND owner = nullptr;
	DWORD thread = 0;
	if (link().active(seq, &owner, &thread) == FALSE) return false;
	if (report != nullptr) *report = Report {.owner = owner, .thread = thread};
	return true;
}

void answer(LONG seq, HMENU menu, int pos, UINT id) {
	if (load()) link().answer(seq, menu, pos, id);
}

} // namespace traymenu

} // namespace qs::windows
