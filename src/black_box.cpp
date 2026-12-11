#include "black_box.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

#include <qcoreapplication.h>
#include <qdatetime.h>
#include <qdir.h>
#include <qfile.h>
#include <qfileinfo.h>
#include <qloggingcategory.h>
#include <qstringlist.h>

#include <windows.h>
#include <dwmapi.h>

namespace qs::windows::blackbox {

namespace {

constexpr qint64 FILE_LIMIT = 8 * 1024 * 1024;
constexpr int FILES_KEPT = 8;
constexpr qint64 FAULT_WINDOW_MS = 60 * 1000;
constexpr std::size_t LINES_KEPT = 60000;
constexpr auto WRITE_EVERY = std::chrono::milliseconds(250);
constexpr int FAULT_HOTKEY = 1;

struct Line {
	qint64 at = 0;
	QByteArray text;
};

struct Box {
	std::mutex lock;
	std::condition_variable wake;
	// The last minute, and how many of its lines are still to be written.
	std::deque<Line> lines;
	std::size_t unwritten = 0;
	QString folder;
	QFile file;
	std::function<QHash<QString, QByteArray>()> describe;
	QtMessageHandler previous = nullptr;
	QLoggingCategory::CategoryFilter filter = nullptr;
	bool diagnosing = false;
};

Box& box() {
	static auto* shared = new Box();
	return *shared;
}

QString logsFolder() { return qEnvironmentVariable("LOCALAPPDATA") + QStringLiteral("/Riceport/logs"); }

bool records(const char* category) {
	if (category == nullptr) return false;
	// These log every key, every mouse move or every finger.
	for (const auto* skipped: {"quickshell.windows.hotkeys", "quickshell.windows.mousehook", "quickshell.windows.touchpad"})
		if (std::strcmp(category, skipped) == 0) return false;
	return std::strncmp(category, "quickshell.windows.", 19) == 0 || std::strncmp(category, "quickshell.hyprland.", 20) == 0
	    || std::strncmp(category, "riceport.", 9) == 0;
}

void filterCategory(QLoggingCategory* category) {
	if (box().filter != nullptr) box().filter(category);
	if (!records(category->categoryName())) return;
	category->setEnabled(QtDebugMsg, true);
	category->setEnabled(QtInfoMsg, true);
}

void openFile(Box& shared) {
	QDir folder(shared.folder);
	auto old = folder.entryList({QStringLiteral("caja-*.log")}, QDir::Files, QDir::Name);
	while (old.size() >= FILES_KEPT) folder.remove(old.takeFirst());
	shared.file.setFileName(shared.folder + QStringLiteral("/caja-") + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz"))
	                        + QStringLiteral(".log"));
	(void)shared.file.open(QIODevice::WriteOnly | QIODevice::Append);
}

// With the lock held.
QByteArray takeUnwritten(Box& shared) {
	QByteArray text;
	for (auto i = shared.lines.size() - shared.unwritten; i < shared.lines.size(); ++i) text += shared.lines[i].text;
	shared.unwritten = 0;
	return text;
}

void write() {
	auto& shared = box();
	for (;;) {
		QByteArray text;
		{
			auto guard = std::unique_lock(shared.lock);
			shared.wake.wait_for(guard, WRITE_EVERY);
			const auto limit = QDateTime::currentMSecsSinceEpoch() - FAULT_WINDOW_MS;
			text = takeUnwritten(shared);
			while (!shared.lines.empty() && (shared.lines.front().at < limit || shared.lines.size() > LINES_KEPT))
				shared.lines.pop_front();
		}
		if (text.isEmpty()) continue;
		if (!shared.file.isOpen() || shared.file.size() > FILE_LIMIT) {
			shared.file.close();
			openFile(shared);
		}
		shared.file.write(text);
		shared.file.flush();
	}
}

void record(QtMsgType type, const QMessageLogContext& context, const QString& message) {
	auto& shared = box();
	// What was printed before goes on being printed: everything but the debug lines we turned on.
	if (shared.previous != nullptr && (type != QtDebugMsg || shared.diagnosing)) shared.previous(type, context, message);
	const auto now = QDateTime::currentDateTime();
	auto category = QByteArray(context.category != nullptr ? context.category : "default");
	for (const auto* prefix: {"quickshell.windows.", "quickshell.hyprland.", "riceport.wm."})
		if (category.startsWith(prefix)) {
			category.remove(0, static_cast<qsizetype>(std::strlen(prefix)));
			break;
		}
	const auto* level = type == QtDebugMsg ? "" : type == QtInfoMsg ? "" : type == QtWarningMsg ? " AVISO" : " ERROR";
	Line line {.at = now.toMSecsSinceEpoch(),
	           .text = now.toString(QStringLiteral("HH:mm:ss.zzz ")).toLatin1() + category + level + ": " + message.toUtf8() + '\n'};
	auto guard = std::lock_guard(shared.lock);
	shared.lines.push_back(std::move(line));
	++shared.unwritten;
}

struct Listing {
	QByteArray text;
	int order = 0;
};

BOOL CALLBACK listWindow(HWND window, LPARAM data) {
	auto& listing = *reinterpret_cast<Listing*>(data); // NOLINT
	if (!IsWindowVisible(window)) return TRUE;
	RECT raw {};
	GetWindowRect(window, &raw);
	if (raw.right <= raw.left || raw.bottom <= raw.top) return TRUE;
	RECT shown = raw;
	DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &shown, sizeof(shown));
	DWORD cloaked = 0;
	DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
	DWORD pid = 0;
	GetWindowThreadProcessId(window, &pid);
	wchar_t name[128] {};
	GetClassNameW(window, name, 128);
	wchar_t title[160] {};
	InternalGetWindowText(window, title, 160);
	BYTE alpha = 255;
	DWORD flags = 0;
	const auto style = GetWindowLongPtrW(window, GWL_STYLE);
	const auto ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
	if ((ex & WS_EX_LAYERED) != 0 && (!GetLayeredWindowAttributes(window, nullptr, &alpha, &flags) || (flags & LWA_ALPHA) == 0)) alpha = 255;
	QStringList marks;
	if ((ex & WS_EX_TOPMOST) != 0) marks << QStringLiteral("encima");
	if (cloaked != 0) marks << QStringLiteral("oculta(%1)").arg(cloaked);
	if (IsIconic(window)) marks << QStringLiteral("minimizada");
	if (IsHungAppWindow(window)) marks << QStringLiteral("COLGADA");
	if (alpha != 255) marks << QStringLiteral("alfa=%1").arg(alpha);
	EnumPropsExW(window, [](HWND, LPWSTR prop, HANDLE value, ULONG_PTR into) -> BOOL {
		if (!IS_INTRESOURCE(prop) && wcsncmp(prop, L"qs.", 3) == 0)
			*reinterpret_cast<QStringList*>(into) << QString::fromWCharArray(prop) + u'=' + QString::number(reinterpret_cast<quintptr>(value), 16); // NOLINT
		return TRUE;
	}, reinterpret_cast<ULONG_PTR>(&marks)); // NOLINT
	listing.text += QStringLiteral("%1 %2 pid %3 [%4,%5 %6x%7] real [%8,%9 %10x%11] estilo %12/%13 %14 «%15» %16\n")
	                    .arg(listing.order++, 3)
	                    .arg(reinterpret_cast<quintptr>(window), 0, 16) // NOLINT
	                    .arg(pid)
	                    .arg(shown.left).arg(shown.top).arg(shown.right - shown.left).arg(shown.bottom - shown.top)
	                    .arg(raw.left).arg(raw.top).arg(raw.right - raw.left).arg(raw.bottom - raw.top)
	                    .arg(static_cast<quint32>(style), 0, 16).arg(static_cast<quint32>(ex), 0, 16)
	                    .arg(QString::fromWCharArray(name), QString::fromWCharArray(title), marks.join(u' '))
	                    .toUtf8();
	return TRUE;
}

QByteArray tailOf(const QString& name, qint64 bytes) {
	QFile file(logsFolder() + u'/' + name);
	if (!file.open(QIODevice::ReadOnly)) return {};
	if (file.size() > bytes) file.seek(file.size() - bytes);
	return file.readAll();
}

void save(const QString& path, const QByteArray& text) {
	QFile file(path);
	if (file.open(QIODevice::WriteOnly)) file.write(text);
}

// Ctrl+Alt+F12, ours and not a dot's: it has to work in every one of them, and with their config broken.
void listen() {
	if (!RegisterHotKey(nullptr, FAULT_HOTKEY, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_F12)) {
		qWarning() << "Ctrl+Alt+F12 is taken: file faults with hyprctl fallo";
		return;
	}
	MSG msg {};
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		if (msg.message != WM_HOTKEY) continue;
		QMetaObject::invokeMethod(QCoreApplication::instance(), [] {
			MessageBeep(fileFault(QStringLiteral("atajo")).isEmpty() ? MB_ICONHAND : MB_OK);
		}, Qt::QueuedConnection);
	}
}

} // namespace

void start() {
	auto& shared = box();
	if (qEnvironmentVariable("RICEPORT_BLACK_BOX") == QStringLiteral("0")) return;
	shared.folder = logsFolder() + QStringLiteral("/caja");
	if (!QDir().mkpath(shared.folder)) return;
	shared.diagnosing = qEnvironmentVariableIsSet("QT_LOGGING_RULES");
	openFile(shared);
	shared.previous = qInstallMessageHandler(&record);
	shared.filter = QLoggingCategory::installFilter(&filterCategory);
	std::thread(&write).detach();
	std::thread(&listen).detach();
	qInfo() << "Black box open" << shared.file.fileName();
}

void flushNow() {
	auto& shared = box();
	if (!shared.lock.try_lock()) return;
	const auto text = takeUnwritten(shared);
	shared.lock.unlock();
	if (text.isEmpty() || !shared.file.isOpen()) return;
	shared.file.write(text);
	shared.file.flush();
}

QString fileFault(const QString& note) {
	auto& shared = box();
	const auto now = QDateTime::currentDateTime();
	const auto folder = logsFolder() + QStringLiteral("/fallos/") + now.toString(QStringLiteral("yyyyMMdd-HHmmss"));
	if (!QDir().mkpath(folder)) return {};
	Listing listing;
	EnumWindows(&listWindow, reinterpret_cast<LPARAM>(&listing)); // NOLINT
	QByteArray minute;
	{
		auto guard = std::lock_guard(shared.lock);
		for (const auto& line: shared.lines) minute += line.text;
	}
	wchar_t exe[MAX_PATH] {};
	GetModuleFileNameW(nullptr, exe, MAX_PATH);
	const auto built = QFileInfo(QString::fromWCharArray(exe)).lastModified();
	save(folder + QStringLiteral("/LEEME.txt"),
	     (QStringLiteral("Fallo señalado a las ") + now.toString(QStringLiteral("HH:mm:ss.zzz")) + QStringLiteral("\nNota: ") + note
	      + QStringLiteral("\nGestor compilado: ") + built.toString(Qt::ISODate) + u'\n').toUtf8());
	save(folder + QStringLiteral("/registro.log"), minute);
	save(folder + QStringLiteral("/ventanas.txt"), listing.text);
	save(folder + QStringLiteral("/escritorios.log"), tailOf(QStringLiteral("slide-frames.log"), 6000));
	save(folder + QStringLiteral("/cierres.log"), tailOf(QStringLiteral("close-wait.log"), 4000));
	save(folder + QStringLiteral("/bandeja.log"), tailOf(QStringLiteral("traymenu-dll.log"), 64 * 1024));
	// What the shell was doing: its panels move without the window manager ever knowing.
	const auto shells = QDir(logsFolder() + QStringLiteral("/by-id")).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time);
	if (!shells.isEmpty())
		save(folder + QStringLiteral("/shell.log"), tailOf(QStringLiteral("by-id/") + shells.first() + QStringLiteral("/log.log"), 1024 * 1024));
	if (shared.describe) {
		const auto more = shared.describe();
		for (auto it = more.cbegin(); it != more.cend(); ++it) save(folder + u'/' + it.key(), it.value());
	}
	qInfo() << "Fault filed in" << folder << "note" << note;
	return folder;
}

void describeWith(std::function<QHash<QString, QByteArray>()> describe) { box().describe = std::move(describe); }

} // namespace qs::windows::blackbox
