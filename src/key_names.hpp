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

enum MouseInput : uint16_t {
	MouseNone = 0,
	WheelUp = 1,
	WheelDown = 2,
	WheelLeft = 3,
	WheelRight = 4,
	MouseLeft = 272,
	MouseRight = 273,
	MouseMiddle = 274,
	MouseBack = 275,
	MouseForward = 276,
};

[[nodiscard]] uint8_t keycodeToVk(int keycode);
[[nodiscard]] uint16_t mouseInputFromName(const QString& name);
[[nodiscard]] bool parseMouseBind(const QString& text, uint8_t& mods, uint16_t& input);

} // namespace qs::windows::hotkeys
