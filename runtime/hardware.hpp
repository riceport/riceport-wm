#pragma once

#include <qbytearray.h>
#include <qstring.h>
#include <qstringlist.h>

namespace riceport::runtime {

QByteArray cpuInfo();
bool isDrmPath(const QString& path);
bool drmPathExists(const QString& path);
bool drmDirectory(const QString& path);
QStringList drmEntries(const QString& path);
bool readDrmFile(const QString& path, QByteArray& data);

}
