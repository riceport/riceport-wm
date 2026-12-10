#pragma once

#include <cstdint>
#include <functional>

#include <windows.h>

#include "protocol.hpp"

namespace qs::windows::elevated {

[[nodiscard]] bool available();
[[nodiscard]] bool needsHelper(HWND hwnd);
[[nodiscard]] bool canMove(HWND hwnd);

// Told before every change of order asked for here, with whether it takes the window out of the topmost band.
void onOrder(std::function<void(HWND hwnd, bool lowered)> watcher);
BOOL setWindowPos(HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags);
BOOL showWindow(HWND hwnd, int command);
BOOL showWindowAsync(HWND hwnd, int command);
BOOL setWindowPlacement(HWND hwnd, const WINDOWPLACEMENT* placement);
bool pinWindow(HWND hwnd, bool pinned);
bool moveToDesktop(HWND hwnd, int index);
bool controlDwmClip(bool enabled);
BOOL setProp(HWND hwnd, const wchar_t* name, HANDLE value);
HANDLE removeProp(HWND hwnd, const wchar_t* name);
// Opacity through our own layered style, for windows we can't restyle ourselves.
bool addLayered(HWND hwnd);
BOOL setLayeredAlpha(HWND hwnd, BYTE alpha);
bool restoreLayered(HWND hwnd);
void stripTitle(HWND hwnd);
void giveTitleBack(HWND hwnd);
bool setDwmAttribute(HWND hwnd, DWORD attribute, DWORD value);
// Load the park DLL from the helper's folder into the elevated app that owns hwnd, for its tray menu.
bool hookTrayMenu(HWND hwnd);
// Give the foreground to hwnd from the elevated helper, when an elevated window holds it.
bool setForeground(HWND hwnd, std::uint8_t maskKey, ULONG_PTR marker);

using KeyHandler = bool (*)(const KeyEvent& event, std::uint32_t& actions);
void startKeyForwarding(KeyHandler handler, ULONG_PTR marker, std::uint8_t maskKey);
[[nodiscard]] bool forwardingKeys();

} // namespace qs::windows::elevated
