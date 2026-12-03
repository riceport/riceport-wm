#include "file_engine.hpp"

#include <cstring>
#include <memory>
#include <optional>

#include <private/qabstractfileengine_p.h>
#include <private/qfsfileengine_p.h>
#include <qbytearray.h>
#include <qdatetime.h>
#include <qstring.h>

#include "hardware.hpp"
#include "runtime.hpp"

namespace riceport::runtime {

namespace {

class VirtualDirectoryIterator: public QAbstractFileEngineIterator {
public:
	VirtualDirectoryIterator(const QString& path, QDirListing::IteratorFlags flags, const QStringList& filters)
	    : QAbstractFileEngineIterator(path, flags, filters), entries(drmEntries(path)) {}

	bool advance() override { return ++index < entries.size(); }
	QString currentFileName() const override { return entries.value(index); }

private:
	QStringList entries;
	qsizetype index = -1;
};

class VirtualFileEngine: public QAbstractFileEngine {
public:
	explicit VirtualFileEngine(QString path): path(std::move(path)) {}

	bool open(QIODevice::OpenMode mode, std::optional<QFile::Permissions>) override {
		if (mode & (QIODevice::WriteOnly | QIODevice::Append)) {
			this->setError(QFile::OpenError, QStringLiteral("virtual Linux files are read-only"));
			return false;
		}
		this->data.clear();
		this->offset = 0;
		if (!readVirtualFile(this->path, this->data)) {
			this->setError(QFile::OpenError, QStringLiteral("no such virtual file"));
			return false;
		}
		return true;
	}

	bool close() override { return true; }

	qint64 size() const override {
		if (!this->data.isEmpty()) return this->data.size();
		QByteArray snapshot;
		return readVirtualFile(this->path, snapshot) ? snapshot.size() : 0;
	}

	qint64 pos() const override { return this->offset; }

	bool seek(qint64 pos) override {
		if (pos < 0 || pos > this->data.size()) return false;
		this->offset = pos;
		return true;
	}

	bool isSequential() const override { return false; }

	qint64 read(char* out, qint64 maxlen) override {
		const auto count = qMin(maxlen, static_cast<qint64>(this->data.size()) - this->offset);
		if (count <= 0) return 0;
		memcpy(out, this->data.constData() + this->offset, static_cast<size_t>(count));
		this->offset += count;
		return count;
	}

	FileFlags fileFlags(FileFlags) const override {
		const auto permissions = ReadOwnerPerm | ReadUserPerm | ReadGroupPerm | ReadOtherPerm;
		if (isDrmPath(this->path)) {
			if (!drmPathExists(this->path)) return {};
			return ExistsFlag | (drmDirectory(this->path) ? DirectoryType : FileType) | permissions;
		}
		QByteArray snapshot;
		if (!readVirtualFile(this->path, snapshot)) return {};
		return ExistsFlag | FileType | permissions;
	}

	IteratorUniquePtr beginEntryList(const QString& path, QDirListing::IteratorFlags flags,
	                                const QStringList& names) override {
		if (!drmDirectory(path)) return {};
		return std::make_unique<VirtualDirectoryIterator>(path, flags, names);
	}

	QString fileName(FileName file) const override {
		if (file == BaseName) return this->path.section(u'/', -1);
		if (file == PathName || file == AbsolutePathName) return this->path.section(u'/', 0, -2);
		return this->path;
	}

	QDateTime fileTime(QFile::FileTime) const override { return QDateTime::currentDateTime(); }

	void setFileName(const QString& file) override { this->path = file; }

private:
	QString path;
	QByteArray data;
	qint64 offset = 0;
};

class MappedFileEngine: public QFSFileEngine {
public:
	explicit MappedFileEngine(const QString& path): QFSFileEngine(localPath(path)) {}

	bool mkdir(const QString& name, bool parents, std::optional<QFile::Permissions> permissions) const override {
		return QFSFileEngine::mkdir(localPath(name), parents, permissions);
	}

	bool rmdir(const QString& name, bool parents) const override { return QFSFileEngine::rmdir(localPath(name), parents); }
	bool rename(const QString& name) override { return QFSFileEngine::rename(localPath(name)); }
	bool renameOverwrite(const QString& name) override { return QFSFileEngine::renameOverwrite(localPath(name)); }
	bool copy(const QString& name) override { return QFSFileEngine::copy(localPath(name)); }
	bool link(const QString& name) override { return QFSFileEngine::link(localPath(name)); }
	void setFileName(const QString& file) override { QFSFileEngine::setFileName(localPath(file)); }

	IteratorUniquePtr beginEntryList(const QString& path, QDirListing::IteratorFlags filters, const QStringList& names) override {
		return QFSFileEngine::beginEntryList(localPath(path), filters, names);
	}
};

class LinuxPathHandler: public QAbstractFileEngineHandler {
public:
	std::unique_ptr<QAbstractFileEngine> create(const QString& fileName) const override {
		if (fileName.size() < 2 || fileName[0] != u'/' || fileName[1] == u'/') return nullptr;
		if (isVirtualPath(fileName)) return std::make_unique<VirtualFileEngine>(fileName);
		const auto mapped = localPath(fileName);
		if (mapped == fileName) return nullptr;
		return std::make_unique<MappedFileEngine>(fileName);
	}
};

} // namespace

void installFileEngine() {
	static LinuxPathHandler handler;
	Q_UNUSED(handler);
}

} // namespace riceport::runtime
