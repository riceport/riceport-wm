#pragma once

#include <qt_windows.h>

// While a window is dragged it is a copy, like every other animation: the real window stays where
// it was, hidden under a composition window that draws what lies behind it, and a live copy of it,
// with its blur under it, goes wherever the drag puts it. The real window moves once, on release.
namespace qs::windows::drag_stage {

// GUI thread. False: the window can't be staged and moves for real.
bool begin(HWND window);
// Any thread: where the real window would be now (its window rect).
void move(HWND window, const RECT& rect);
[[nodiscard]] bool staging(HWND window);
// Any thread, without waiting: the window being staged, from the moment it starts being built, and what draws it.
[[nodiscard]] HWND stagedWindow();
[[nodiscard]] HWND host();
// GUI thread, once the real window is in its place.
void end(HWND window);

} // namespace qs::windows::drag_stage
