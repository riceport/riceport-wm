#pragma once

#include <cstdint>

#include <qchar.h>
#include <qstring.h>
#include <windows.h>

#include "keyboard_hook.hpp"

namespace qs::windows::hotkeys {

[[nodiscard]] HKL activeKeyboardLayout();
[[nodiscard]] QChar punctuationChar(const QString& name);
[[nodiscard]] uint8_t physicalVkForName(const QString& name, HKL layout);
[[nodiscard]] bool dependsOnLayout(const QString& keys);
[[nodiscard]] uint8_t layoutVkForChar(QChar ch, HKL layout, bool& needsShift);
[[nodiscard]] uint8_t modifierFromName(const QString& name);
[[nodiscard]] uint8_t modifierSideFromName(const QString& name);
[[nodiscard]] UINT hotkeyModifiers(uint8_t mods);
[[nodiscard]] bool parseMouseKeys(const QString& text, KeyCombo& combo);
[[nodiscard]] uint8_t keyNameToVk(const QString& name);
[[nodiscard]] bool parseKeys(const QString& text, KeyCombo& combo, QString& error);

} // namespace qs::windows::hotkeys
