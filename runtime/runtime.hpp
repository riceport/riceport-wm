#pragma once

#include <qbytearray.h>
#include <qhash.h>
#include <qprocess.h>
#include <qstring.h>
#include <qstringlist.h>
#include <qurl.h>

namespace riceport::runtime {

struct Settings {
	QString product;
	QString shellConfigPath;
	QProcessEnvironment initialEnvironment;
};

void configure(const Settings& settings);

[[nodiscard]] bool isLinuxShell();
[[nodiscard]] QString productRoot();
[[nodiscard]] QString linuxRoot();
[[nodiscard]] QString localPath(const QString& path);
[[nodiscard]] QString localUrlPath(const QUrl& url);
[[nodiscard]] bool isVirtualPath(const QString& path);
[[nodiscard]] bool readVirtualFile(const QString& path, QByteArray& data);

[[nodiscard]] QProcessEnvironment initialEnvironment();
[[nodiscard]] QProcessEnvironment linuxEnvironment(const QProcessEnvironment& base);
[[nodiscard]] QString environmentValue(const QString& name);
void preferNativeBackends(QProcessEnvironment& env);

void resolveCommand(QString& program, QStringList& arguments, const QProcessEnvironment& env);
void prepareCommand(QProcess& process, QString& program, QStringList& arguments);
void prepareShellCommand(QProcess& process, const QString& command, const QHash<QString, QString>& environment);
bool spawn(const QProcess& process, bool session);
int run(const QString& command, const QHash<QString, QString>& environment, int timeoutMs = 30000);

} // namespace riceport::runtime
