#include "linux_class.hpp"

#include <qfileinfo.h>
#include <qhash.h>

namespace qs::windows {

QString linuxClassFor(const QString& exePath, const QString& appId) {
	static const QHash<QString, QString> linuxNames = {
	    {QStringLiteral("spotify"), QStringLiteral("Spotify")},
	    {QStringLiteral("code"), QStringLiteral("Code")},
	    {QStringLiteral("whatsapp.root"), QStringLiteral("whatsapp")},
	};
	if (exePath.isEmpty()) return appId;
	const auto name = QFileInfo(exePath).completeBaseName().toLower();
	if (name.isEmpty()) return appId;
	return linuxNames.value(name, name);
}

}
