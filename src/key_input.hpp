#pragma once

#include <cstdint>

#include <qt_windows.h>

namespace qs::windows::keys {

enum Modifier : uint8_t {
	ModCtrl = 1 << 0,
	ModAlt = 1 << 1,
	ModShift = 1 << 2,
	ModSuper = 1 << 3,
};

constexpr ULONG_PTR INJECTION_MARKER = 0x5153484B;
constexpr uint8_t MASK_KEY = 0xE8;

bool sendKey(uint8_t vk);
bool sendChord(uint8_t mods, uint8_t vk, int times = 1);

void noteSuperChord();
void clearSuperChord();
[[nodiscard]] bool superChord();

void notePress(DWORD eventTime);
[[nodiscard]] DWORD lastPressTime();
[[nodiscard]] HWND lastPressForeground();
void noteClick(POINT point, DWORD tick);
[[nodiscard]] DWORD lastClickTime();
[[nodiscard]] POINT lastClickPoint();

// How long a shortcut takes to show: from the hook taking its key to the first picture of what it does.
void noteShortcut();
// An order that did not come from a key is timed too, unless one is still on its way.
void noteOrder();
[[nodiscard]] double sinceShortcutMs();
// Logs that time, once for each shortcut.
void noteShown(const char* what);

} // namespace qs::windows::keys
