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
void noteClick(POINT point, DWORD eventTime);
[[nodiscard]] DWORD lastClickTime();
[[nodiscard]] POINT lastClickPoint();

} // namespace qs::windows::keys
