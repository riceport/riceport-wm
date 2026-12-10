#pragma once

#include <functional>

#include <windows.h>

namespace qs::windows {

// A window that closes by itself is gone before anybody hears of it, and the desktop shows through until
// the scene is up. The park DLL inside its app tells us right before it hides, and holds it there while
// `prepare` runs on the main thread, up to a short limit: with us busy or gone, the app goes on as always.
void watchLeaving(std::function<void(HWND)> prepare);

// The window is drawn by us when it closes: its app has to tell before hiding it.
void announcesLeaving(HWND window, bool announces);

} // namespace qs::windows
