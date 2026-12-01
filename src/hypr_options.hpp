#pragma once

#include <qbytearray.h>
#include <qstring.h>

namespace qs::windows::hypr {

[[nodiscard]] QByteArray getOption(const QString& name, bool json);
[[nodiscard]] QByteArray keyword(const QString& name, const QString& value);
[[nodiscard]] QByteArray reloadOptions();

} // namespace qs::windows::hypr
