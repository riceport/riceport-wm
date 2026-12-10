#pragma once

#include <windows.h>

namespace qs::windows::leaving {

// Set by the window manager on each window it will draw closing: the window to tell before it hides.
inline constexpr auto PROP = L"qs.leaves";
inline constexpr auto MESSAGE = L"RiceportWindowLeaves";
// How long the window manager takes at most, and the app's own limit should it not even answer.
inline constexpr DWORD HOLD_MS = 60;
inline constexpr UINT APP_LIMIT_MS = 90;

} // namespace qs::windows::leaving
