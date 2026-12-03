#pragma once

#include <qbytearray.h>
#include <qjsonarray.h>
#include <qjsonobject.h>
#include <qlist.h>

#include "lua_config.hpp"

namespace qs::windows::hypr {

[[nodiscard]] QJsonObject bindObject(const LuaBind& bind);
[[nodiscard]] QJsonArray bindsArray(const QList<LuaBind>& binds);
[[nodiscard]] QByteArray bindsText(const QList<LuaBind>& binds);

} // namespace qs::windows::hypr
