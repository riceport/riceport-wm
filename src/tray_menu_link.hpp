#pragma once

#include <windows.h>

#include <qstring.h>

namespace qs::windows {

[[nodiscard]] QString parkHookSourcePath();
[[nodiscard]] QString parkHookCopyPath();

namespace traymenu {

struct Report {
	HWND owner = nullptr;
	DWORD thread = 0;
};

[[nodiscard]] bool available();
[[nodiscard]] UINT reportMessage();
[[nodiscard]] UINT ownMenuMessage();
void setSink(HWND sink);
void setTrace(bool enabled);
void want(DWORD pid);
void wantFamily(DWORD pid, const DWORD* family, int count);
void releaseOwnMenu();
void forget(DWORD pid);
[[nodiscard]] UINT ownCloseMessage();
[[nodiscard]] bool active(LONG seq, Report* report);
void answer(LONG seq, HMENU menu, int pos, UINT id);
void prepareFor(HWND owner);
[[nodiscard]] bool reachable(HWND owner);

} // namespace traymenu

} // namespace qs::windows
