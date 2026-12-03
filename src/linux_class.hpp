#pragma once

#include <qstring.h>

namespace qs::windows {

[[nodiscard]] QString linuxClassFor(const QString& exePath, const QString& appId);

}
