#pragma once

#include <qbytearray.h>
#include <qstring.h>
#include <qvariant.h>

namespace qs::windows::hypr {

[[nodiscard]] QByteArray getOption(const QString& name, bool json);
[[nodiscard]] QByteArray keyword(const QString& name, const QString& value);
[[nodiscard]] QByteArray reloadOptions();
[[nodiscard]] QVariant optionValue(const QString& name);

} // namespace qs::windows::hypr
