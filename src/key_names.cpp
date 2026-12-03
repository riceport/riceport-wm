#include "key_names.hpp"
#include <algorithm>

#include <qchar.h>
#include <qhash.h>
#include <qstring.h>
#include <qstringlist.h>

namespace qs::windows::hotkeys {

HKL activeKeyboardLayout() {
	auto* foreground = GetForegroundWindow();
	auto thread = foreground == nullptr ? 0 : GetWindowThreadProcessId(foreground, nullptr);
	return GetKeyboardLayout(thread);
}

QChar punctuationChar(const QString& name) {
	static const QHash<QString, QChar> chars = {
	    {"slash", '/'},       {"period", '.'},         {"comma", ','},
	    {"minus", '-'},       {"equal", '='},          {"plus", '+'},
	    {"bracketleft", '['}, {"bracketright", ']'},   {"semicolon", ';'},
	    {"apostrophe", '\''}, {"grave", '`'},          {"backslash", '\\'},
	};

	return chars.value(name.toLower());
}

uint8_t physicalVkForName(const QString& name, HKL layout) {
	static const QHash<QString, UINT> scans = {
	    {"slash", 0x35},       {"period", 0x34},       {"comma", 0x33},     {"minus", 0x0C},
	    {"equal", 0x0D},       {"plus", 0x0D},         {"bracketleft", 0x1A}, {"bracketright", 0x1B},
	    {"semicolon", 0x27},   {"apostrophe", 0x28},   {"grave", 0x29},     {"backslash", 0x2B},
	};
	auto scan = scans.value(name.toLower(), 0);
	if (scan == 0) return 0;
	return static_cast<uint8_t>(MapVirtualKeyExW(scan, MAPVK_VSC_TO_VK, layout));
}

bool dependsOnLayout(const QString& keys) {
	return std::ranges::any_of(keys.split('+'), [](const QString& part) {
		return !punctuationChar(part.trimmed()).isNull();
	});
}

uint8_t layoutVkForChar(QChar ch, HKL layout, bool& needsShift) {
	needsShift = false;

	for (UINT vk = 1; vk < 0xFF; vk++) {
		if (vk >= VK_NUMPAD0 && vk <= VK_DIVIDE) continue;
		if ((MapVirtualKeyExW(vk, MAPVK_VK_TO_CHAR, layout) & 0x7FFF) == ch.unicode()) {
			return static_cast<uint8_t>(vk);
		}
	}

	auto scan = VkKeyScanExW(ch.unicode(), layout);
	if (scan == -1 || LOBYTE(scan) == 0 || (HIBYTE(scan) & 6) != 0) return 0;

	needsShift = (HIBYTE(scan) & 1) != 0;
	return LOBYTE(scan);
}

uint8_t modifierFromName(const QString& name) {
	static const QHash<QString, uint8_t> modifiers = {
	    {"ctrl", ModCtrl},      {"control", ModCtrl},   {"ctl", ModCtrl},      {"alt", ModAlt},
	    {"shift", ModShift},    {"super", ModSuper},    {"win", ModSuper},     {"windows", ModSuper},
	    {"meta", ModSuper},     {"mod4", ModSuper},     {"logo", ModSuper},    {"super_l", ModSuper},
	    {"super_r", ModSuper},  {"lwin", ModSuper},     {"rwin", ModSuper},    {"control_l", ModCtrl},
	    {"control_r", ModCtrl}, {"alt_l", ModAlt},      {"alt_r", ModAlt},     {"shift_l", ModShift},
	    {"shift_r", ModShift},
	};

	return modifiers.value(name.toLower(), 0);
}

uint8_t modifierSideFromName(const QString& name) {
	static const QHash<QString, uint8_t> sides = {
	    {"super_l", VK_LWIN},       {"lwin", VK_LWIN},       {"super_r", VK_RWIN},   {"rwin", VK_RWIN},
	    {"control_l", VK_LCONTROL}, {"control_r", VK_RCONTROL}, {"alt_l", VK_LMENU}, {"alt_r", VK_RMENU},
	    {"shift_l", VK_LSHIFT},     {"shift_r", VK_RSHIFT},
	};

	return sides.value(name.toLower(), 0);
}

UINT hotkeyModifiers(uint8_t mods) {
	UINT result = 0;
	if (mods & ModCtrl) result |= MOD_CONTROL;
	if (mods & ModAlt) result |= MOD_ALT;
	if (mods & ModShift) result |= MOD_SHIFT;
	if (mods & ModSuper) result |= MOD_WIN;
	return result;
}

bool parseMouseKeys(const QString& text, KeyCombo& combo) {
	combo = KeyCombo();
	auto buttons = 0;

	for (const auto& part: text.split('+')) {
		auto token = part.trimmed();

		if (auto bit = modifierFromName(token); bit != 0) {
			combo.mods |= bit;
		} else if (token.startsWith("mouse", Qt::CaseInsensitive)) {
			buttons++;
		} else {
			return false;
		}
	}

	return buttons == 1;
}

uint8_t keycodeToVk(int keycode) {
	static const QHash<int, uint8_t> keypad = {
	    {79, VK_NUMPAD7}, {80, VK_NUMPAD8}, {81, VK_NUMPAD9}, {82, VK_SUBTRACT}, {83, VK_NUMPAD4},
	    {84, VK_NUMPAD5}, {85, VK_NUMPAD6}, {86, VK_ADD},     {87, VK_NUMPAD1}, {88, VK_NUMPAD2},
	    {89, VK_NUMPAD3}, {90, VK_NUMPAD0}, {91, VK_DECIMAL}, {63, VK_MULTIPLY}, {106, VK_DIVIDE},
	    {104, VK_RETURN},
	};
	if (auto found = keypad.find(keycode); found != keypad.end()) return found.value();
	if (keycode <= 8 || keycode > 0x7F + 8) return 0;
	return static_cast<uint8_t>(MapVirtualKeyExW(static_cast<UINT>(keycode - 8), MAPVK_VSC_TO_VK_EX, activeKeyboardLayout()));
}

uint16_t mouseInputFromName(const QString& name) {
	auto key = name.trimmed().toLower();
	if (key == "mouse_up") return WheelUp;
	if (key == "mouse_down") return WheelDown;
	if (key == "mouse_left") return WheelLeft;
	if (key == "mouse_right") return WheelRight;
	if (!key.startsWith("mouse:")) return MouseNone;
	auto ok = false;
	const auto code = key.mid(6).toInt(&ok);
	if (!ok || code < MouseLeft || code > MouseForward) return MouseNone;
	return static_cast<uint16_t>(code);
}

bool parseMouseBind(const QString& text, uint8_t& mods, uint16_t& input) {
	mods = 0;
	input = MouseNone;
	for (const auto& part: text.split('+')) {
		const auto token = part.trimmed();
		if (auto bit = modifierFromName(token); bit != 0) {
			mods |= bit;
			continue;
		}
		const auto found = mouseInputFromName(token);
		if (found == MouseNone || input != MouseNone) return false;
		input = found;
	}
	return input != MouseNone;
}

uint8_t keyNameToVk(const QString& name) {
	auto key = name.toLower();
	if (key.startsWith("code:")) {
		auto ok = false;
		const auto keycode = key.mid(5).toInt(&ok);
		return ok ? keycodeToVk(keycode) : 0;
	}
	if (key.startsWith("xf86")) key = key.mid(4);

	if (key.length() == 1) {
		auto c = key.at(0).unicode();
		if (c >= 'a' && c <= 'z') return static_cast<uint8_t>(c - 'a' + 'A');
		if (c >= '0' && c <= '9') return static_cast<uint8_t>(c);
	}

	if (key.length() >= 2 && key.at(0) == 'f') {
		auto ok = false;
		auto n = key.mid(1).toInt(&ok);
		if (ok && n >= 1 && n <= 24) return static_cast<uint8_t>(VK_F1 + n - 1);
	}

	for (const auto* prefix: {"kp_", "numpad"}) {
		if (key.startsWith(prefix)) {
			auto ok = false;
			auto n = key.mid(static_cast<qsizetype>(qstrlen(prefix))).toInt(&ok);
			if (ok && n >= 0 && n <= 9) return static_cast<uint8_t>(VK_NUMPAD0 + n);
		}
	}

	if (key.startsWith("vk:")) key = key.mid(3);
	if (key.startsWith("0x")) {
		auto ok = false;
		auto vk = key.mid(2).toUInt(&ok, 16);
		if (ok && vk > 0 && vk < 0xFF) return static_cast<uint8_t>(vk);
	}

	static const QHash<QString, uint8_t> keys = {
	    {"return", VK_RETURN},
	    {"enter", VK_RETURN},
	    {"space", VK_SPACE},
	    {"tab", VK_TAB},
	    {"escape", VK_ESCAPE},
	    {"esc", VK_ESCAPE},
	    {"backspace", VK_BACK},
	    {"delete", VK_DELETE},
	    {"del", VK_DELETE},
	    {"insert", VK_INSERT},
	    {"ins", VK_INSERT},
	    {"home", VK_HOME},
	    {"end", VK_END},
	    {"pageup", VK_PRIOR},
	    {"page_up", VK_PRIOR},
	    {"prior", VK_PRIOR},
	    {"pagedown", VK_NEXT},
	    {"page_down", VK_NEXT},
	    {"next", VK_NEXT},
	    {"left", VK_LEFT},
	    {"right", VK_RIGHT},
	    {"up", VK_UP},
	    {"down", VK_DOWN},
	    {"print", VK_SNAPSHOT},
	    {"printscreen", VK_SNAPSHOT},
	    {"sysrq", VK_SNAPSHOT},
	    {"pause", VK_PAUSE},
	    {"scrolllock", VK_SCROLL},
	    {"scroll_lock", VK_SCROLL},
	    {"capslock", VK_CAPITAL},
	    {"caps_lock", VK_CAPITAL},
	    {"menu", VK_APPS},
	    {"apps", VK_APPS},
	    {"slash", VK_OEM_2},
	    {"period", VK_OEM_PERIOD},
	    {"comma", VK_OEM_COMMA},
	    {"minus", VK_OEM_MINUS},
	    {"equal", VK_OEM_PLUS},
	    {"plus", VK_OEM_PLUS},
	    {"bracketleft", VK_OEM_4},
	    {"bracketright", VK_OEM_6},
	    {"semicolon", VK_OEM_1},
	    {"apostrophe", VK_OEM_7},
	    {"grave", VK_OEM_3},
	    {"backslash", VK_OEM_5},
	    {"kp_add", VK_ADD},
	    {"kp_subtract", VK_SUBTRACT},
	    {"kp_multiply", VK_MULTIPLY},
	    {"kp_divide", VK_DIVIDE},
	    {"kp_decimal", VK_DECIMAL},
	    {"volumeup", VK_VOLUME_UP},
	    {"audioraisevolume", VK_VOLUME_UP},
	    {"volumedown", VK_VOLUME_DOWN},
	    {"audiolowervolume", VK_VOLUME_DOWN},
	    {"volumemute", VK_VOLUME_MUTE},
	    {"audiomute", VK_VOLUME_MUTE},
	    {"medianext", VK_MEDIA_NEXT_TRACK},
	    {"audionext", VK_MEDIA_NEXT_TRACK},
	    {"mediaprev", VK_MEDIA_PREV_TRACK},
	    {"audioprev", VK_MEDIA_PREV_TRACK},
	    {"mediaplaypause", VK_MEDIA_PLAY_PAUSE},
	    {"audioplay", VK_MEDIA_PLAY_PAUSE},
	    {"audiopause", VK_MEDIA_PLAY_PAUSE},
	    {"mediastop", VK_MEDIA_STOP},
	    {"audiostop", VK_MEDIA_STOP},
	    {"mail", VK_LAUNCH_MAIL},
	    {"calculator", VK_LAUNCH_APP2},
	};

	return keys.value(key, 0);
}

bool parseKeys(const QString& text, KeyCombo& combo, QString& error) {
	combo = KeyCombo();
	uint8_t mods = 0;
	uint8_t modCount = 0;
	uint8_t lastSide = 0;

	for (const auto& part: text.split('+')) {
		auto token = part.trimmed();
		lastSide = 0;

		if (token.isEmpty()) {
			error = "empty key name (write \"Plus\" or \"Equal\" for the + key)";
			return false;
		}

		if (auto bit = modifierFromName(token); bit != 0) {
			if ((mods & bit) == 0) modCount++;
			mods |= bit;
			lastSide = modifierSideFromName(token);
			continue;
		}

		auto vk = keyNameToVk(token);

		if (auto ch = punctuationChar(token); !ch.isNull()) {
			auto needsShift = false;

			if (auto layoutVk = layoutVkForChar(ch, activeKeyboardLayout(), needsShift); layoutVk != 0) {
				vk = layoutVk;

				if (needsShift && (mods & ModShift) == 0) {
					mods |= ModShift;
					modCount++;
				}
			} else if (auto physical = physicalVkForName(token, activeKeyboardLayout()); physical != 0) {
				vk = physical;
			}
		}

		if (vk == 0) {
			error = QString("unknown key \"%1\"").arg(token);
			return false;
		}

		if (combo.vk != 0) {
			error = "more than one non-modifier key";
			return false;
		}

		combo.vk = vk;
	}

	if (combo.vk == 0) {
		if (modCount != 1) {
			error = "a combo of modifiers alone can't be bound, only a single modifier";
			return false;
		}

		combo.lone = mods;
		combo.side = lastSide;
		return true;
	}

	combo.mods = mods;

	if (combo.vk == VK_DELETE && (mods & ModCtrl) && (mods & ModAlt)) {
		error = "Ctrl+Alt+Delete belongs to Windows";
		return false;
	}

	return true;
}

} // namespace qs::windows::hotkeys
