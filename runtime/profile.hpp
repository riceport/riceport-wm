#pragma once

#include <qhash.h>
#include <qstring.h>

namespace riceport::runtime {

QHash<QString, QString> linuxProfilePaths(const QString& root, const QString& product, const QString& configPath);

}
