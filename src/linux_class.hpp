#pragma once

#include <qstring.h>
#include <qstringlist.h>

namespace qs::windows {

[[nodiscard]] QString linuxClassFor(const QString& exePath, const QString& appId);
[[nodiscard]] QStringList linuxClassStandIns(const QString& linuxClass);

}
