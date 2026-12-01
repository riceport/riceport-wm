#pragma once

#include <cstdint>

#include <windows.h>

#include "protocol.hpp"

namespace qs::windows::elevated {

[[nodiscard]] bool available();
[[nodiscard]] bool needsHelper(HWND hwnd);
[[nodiscard]] bool canMove(HWND hwnd);

BOOL setWindowPos(HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags);
BOOL showWindow(HWND hwnd, int command);
BOOL showWindowAsync(HWND hwnd, int command);
BOOL setWindowPlacement(HWND hwnd, const WINDOWPLACEMENT* placement);
bool pinWindow(HWND hwnd, bool pinned);
bool moveToDesktop(HWND hwnd, int index);
bool controlDwmClip(bool enabled);
BOOL setProp(HWND hwnd, const wchar_t* name, HANDLE value);
HANDLE removeProp(HWND hwnd, const wchar_t* name);

using KeyHandler = bool (*)(const KeyEvent& event, std::uint32_t& actions);
void startKeyForwarding(KeyHandler handler, ULONG_PTR marker, std::uint8_t maskKey);
[[nodiscard]] bool forwardingKeys();

} // namespace qs::windows::elevated
