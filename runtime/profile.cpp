#include "profile.hpp"

#include <algorithm>
#include <cstddef>

#include <qbytearray.h>
#include <qdir.h>
#include <qfile.h>
#include <qfileinfo.h>
#include <qstandardpaths.h>
#include <qt_windows.h>
#include <winioctl.h>

namespace riceport::runtime {

namespace {

QString openedDirectoryPath(const std::wstring& path) {
	auto* handle = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE) return {};
	const auto size = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
	std::wstring resolved(size, L'\0');
	const auto length = size == 0 ? 0
	                              : GetFinalPathNameByHandleW(handle, resolved.data(), size, FILE_NAME_NORMALIZED);
	CloseHandle(handle);
	return length != 0 && length < size ? QString::fromWCharArray(resolved.data(), length) : QString();
}

bool junction(const QString& path, const QString& target) {
	const auto name = QDir::toNativeSeparators(path).toStdWString();
	const auto printed = QDir::toNativeSeparators(QFileInfo(target).absoluteFilePath()).toStdWString();
	if (printed.size() < 3 || printed[1] != L':') return false;
	const auto matchesTarget = [&] {
		const auto existing = openedDirectoryPath(name);
		return !existing.isEmpty() && existing.compare(openedDirectoryPath(printed), Qt::CaseInsensitive) == 0;
	};
	if (GetFileAttributesW(name.c_str()) != INVALID_FILE_ATTRIBUTES) return matchesTarget();
	if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
	const auto substitute = L"\\??\\" + printed;
	const auto substituteBytes = substitute.size() * sizeof(wchar_t);
	const auto printedBytes = printed.size() * sizeof(wchar_t);
	const auto printOffset = substituteBytes + sizeof(wchar_t);
	const auto size = printOffset + printedBytes + sizeof(wchar_t);
	if (size > MAXIMUM_REPARSE_DATA_BUFFER_SIZE - 16) return false;

	struct MountPoint {
		DWORD tag;
		WORD length;
		WORD reserved;
		WORD substituteOffset;
		WORD substituteLength;
		WORD printOffset;
		WORD printLength;
		wchar_t names[(MAXIMUM_REPARSE_DATA_BUFFER_SIZE - 16) / sizeof(wchar_t)];
	};
	MountPoint data {};
	data.tag = IO_REPARSE_TAG_MOUNT_POINT;
	data.length = static_cast<WORD>(8 + size);
	data.substituteLength = static_cast<WORD>(substituteBytes);
	data.printOffset = static_cast<WORD>(printOffset);
	data.printLength = static_cast<WORD>(printedBytes);
	std::copy(substitute.begin(), substitute.end(), data.names);
	std::copy(printed.begin(), printed.end(), data.names + substitute.size() + 1);

	if (!CreateDirectoryW(name.c_str(), nullptr)) {
		return matchesTarget();
	}
	auto* handle = CreateFileW(name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
	                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	bool created = false;
	if (handle != INVALID_HANDLE_VALUE) {
		DWORD returned = 0;
		created = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, &data,
		                          static_cast<DWORD>(offsetof(MountPoint, names) + size),
		                          nullptr, 0, &returned, nullptr) != FALSE;
		CloseHandle(handle);
	}
	if (!created) RemoveDirectoryW(name.c_str());
	return created;
}

void writeDefault(const QString& path, const QByteArray& data) {
	QFile file(path);
	if (file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) file.write(data);
}

bool isReparsePoint(const QString& path) {
	const auto attributes = GetFileAttributesW(QDir::toNativeSeparators(path).toStdWString().c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool copyTree(const QString& from, const QString& to) {
	const QDir source(from);
	if (!source.exists()) return false;
	QDir().mkpath(to);
	for (const auto& entry: source.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot | QDir::System)) {
		const auto target = QDir(to).filePath(entry.fileName());
		if (isReparsePoint(entry.filePath())) continue;
		if (entry.isDir()) copyTree(entry.filePath(), target);
		else if (!QFileInfo::exists(target)) QFile::copy(entry.filePath(), target);
	}
	return true;
}

void adoptFolder(const QString& path, const QString& legacy) {
	const auto native = QDir::toNativeSeparators(path).toStdWString();
	const auto attributes = GetFileAttributesW(native.c_str());
	if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
		if (!RemoveDirectoryW(native.c_str())) return;
		QDir().mkpath(path);
		copyTree(legacy, path);
		return;
	}
	QDir().mkpath(path);
}

void linkAppFolder(const QString& path, const QString& target, const QString& installed) {
	if (installed.isEmpty() || !QFileInfo(installed).isDir() || !QDir().mkpath(target)) return;
	const QFileInfo existing(path);
	if (existing.exists() && !isReparsePoint(path)) {
		if (!existing.isDir()) return;
		copyTree(path, target);
		auto aside = path + QStringLiteral(".riceport-old");
		for (auto n = 2; QFileInfo::exists(aside); ++n) aside = path + QStringLiteral(".riceport-old-%1").arg(n);
		if (!QDir().rename(path, aside)) return;
	}
	junction(path, target);
}

void linkAppThemes(const QString& config, const QString& state, const QString& data) {
	const auto roaming = QDir::fromNativeSeparators(qEnvironmentVariable("APPDATA"));
	const auto local = QDir::fromNativeSeparators(qEnvironmentVariable("LOCALAPPDATA"));
	const auto profile = QDir::fromNativeSeparators(qEnvironmentVariable("USERPROFILE"));
	if (roaming.isEmpty() || local.isEmpty() || profile.isEmpty()) return;

	for (const auto* client: {"Equicord", "Vencord", "BetterDiscord", "equibop", "vesktop", "legcord"}) {
		const auto name = QString::fromLatin1(client);
		linkAppFolder(config + u'/' + name + QStringLiteral("/themes"), roaming + u'/' + name + QStringLiteral("/themes"),
		              roaming + u'/' + name);
	}
	for (const auto* editor: {"Code", "VSCodium", "Code - OSS", "Code - Insiders", "Cursor", "Antigravity", "Windsurf"}) {
		const auto name = QString::fromLatin1(editor);
		linkAppFolder(config + u'/' + name + QStringLiteral("/User"), roaming + u'/' + name + QStringLiteral("/User"),
		              roaming + u'/' + name + QStringLiteral("/User"));
	}
	linkAppFolder(config + QStringLiteral("/spicetify/Themes/caelestia"),
	              roaming + QStringLiteral("/spicetify/Themes/caelestia"), roaming + QStringLiteral("/spicetify"));
	linkAppFolder(config + QStringLiteral("/zed/themes"), roaming + QStringLiteral("/Zed/themes"),
	              roaming + QStringLiteral("/Zed"));
	linkAppFolder(data + QStringLiteral("/warp-terminal/themes"), local + QStringLiteral("/warp/Warp/data/themes"),
	              local + QStringLiteral("/warp/Warp"));
	linkAppFolder(config + QStringLiteral("/cava"), profile + QStringLiteral("/.config/cava"),
	              profile + QStringLiteral("/.config/cava"));
	for (const auto* editor: {"Code", "VSCodium"}) {
		linkAppFolder(profile + QStringLiteral("/.local/state/caelestia"), state + QStringLiteral("/caelestia"),
		              roaming + u'/' + QString::fromLatin1(editor) + QStringLiteral("/User"));
	}
}

QString userDirsFile(const QHash<QString, QString>& dirs) {
	QString text;
	for (auto it = dirs.cbegin(); it != dirs.cend(); ++it) {
		text += QStringLiteral("XDG_%1_DIR=\"$HOME/%2\"\n").arg(it.key(), it.value());
	}
	return text;
}

}

QHash<QString, QString> linuxProfilePaths(const QString& root, const QString& product, const QString& configPath) {
	QHash<QString, QString> paths;
	const auto user = qEnvironmentVariable("USERNAME", QStringLiteral("user"));
	const QDir home(root + QStringLiteral("/home/") + user);
	const auto created = !home.exists();
	if (!QDir().mkpath(home.path())) return paths;
	if (created) copyTree(root + QStringLiteral("/etc/skel"), home.path());

	const QHash<QString, QString> userDirs {
	    {QStringLiteral("DESKTOP"), QStringLiteral("Desktop")},
	    {QStringLiteral("DOCUMENTS"), QStringLiteral("Documents")},
	    {QStringLiteral("DOWNLOAD"), QStringLiteral("Downloads")},
	    {QStringLiteral("MUSIC"), QStringLiteral("Music")},
	    {QStringLiteral("PICTURES"), QStringLiteral("Pictures")},
	    {QStringLiteral("VIDEOS"), QStringLiteral("Videos")},
	};
	const QHash<QString, QStandardPaths::StandardLocation> windowsDirs {
	    {QStringLiteral("DESKTOP"), QStandardPaths::DesktopLocation},
	    {QStringLiteral("DOCUMENTS"), QStandardPaths::DocumentsLocation},
	    {QStringLiteral("DOWNLOAD"), QStandardPaths::DownloadLocation},
	    {QStringLiteral("MUSIC"), QStandardPaths::MusicLocation},
	    {QStringLiteral("PICTURES"), QStandardPaths::PicturesLocation},
	    {QStringLiteral("VIDEOS"), QStandardPaths::MoviesLocation},
	};
	const auto userFolders = qEnvironmentVariable("RICEPORT_USER_FOLDERS");
	for (auto it = userDirs.cbegin(); it != userDirs.cend(); ++it) {
		const auto target = userFolders.isEmpty() ? QStandardPaths::writableLocation(windowsDirs.value(it.key()))
		                                          : QDir(userFolders).filePath(it.value());
		if (!target.isEmpty() && QFileInfo(target).isDir()) junction(home.filePath(it.value()), target);
	}

	const auto config = home.filePath(QStringLiteral(".config"));
	const auto state = home.filePath(QStringLiteral(".local/state"));
	const auto cache = home.filePath(QStringLiteral(".cache"));
	const auto data = home.filePath(QStringLiteral(".local/share"));
	for (const auto& dir: {config, state, cache, data}) QDir().mkpath(dir);
	writeDefault(QDir(config).filePath(QStringLiteral("user-dirs.dirs")), userDirsFile(userDirs).toUtf8());

	adoptFolder(state + QStringLiteral("/quickshell"), QDir(product).filePath(QStringLiteral("State")));
	adoptFolder(cache + QStringLiteral("/quickshell"), QDir(product).filePath(QStringLiteral("cache")));
	adoptFolder(config + QStringLiteral("/illogical-impulse"), QDir(product).filePath(QStringLiteral("illogical-impulse")));
	linkAppThemes(QDir::fromNativeSeparators(config), QDir::fromNativeSeparators(state), QDir::fromNativeSeparators(data));

	if (!configPath.isEmpty()) {
		const QFileInfo shell(QFileInfo(configPath).absolutePath());
		const auto shells = QDir(config).filePath(QStringLiteral("quickshell"));
		const auto inside = QDir::cleanPath(shell.absoluteFilePath()).startsWith(QDir::cleanPath(shells) + u'/', Qt::CaseInsensitive);
		if (!inside) junction(QDir(shells).filePath(shell.fileName()), shell.absoluteFilePath());
	}

	paths.insert(QStringLiteral("HOME"), QDir::fromNativeSeparators(home.path()));
	paths.insert(QStringLiteral("XDG_CONFIG_HOME"), QDir::fromNativeSeparators(config));
	paths.insert(QStringLiteral("XDG_STATE_HOME"), QDir::fromNativeSeparators(state));
	paths.insert(QStringLiteral("XDG_CACHE_HOME"), QDir::fromNativeSeparators(cache));
	paths.insert(QStringLiteral("XDG_DATA_HOME"), QDir::fromNativeSeparators(data));
	return paths;
}

} // namespace riceport::runtime
