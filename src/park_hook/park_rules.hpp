#pragma once

#include <windows.h>

#include <cwchar>

namespace qs::windows::parking {

inline bool standardDialog(HWND hwnd) {
	wchar_t name[16] {};
	return GetClassNameW(hwnd, name, static_cast<int>(std::size(name))) > 0 && std::wcscmp(name, L"#32770") == 0;
}

inline bool parkable(HWND hwnd) {
	if (GetAncestor(hwnd, GA_ROOT) != hwnd) return false;
	const auto removed = reinterpret_cast<LONG_PTR>(GetPropW(hwnd, L"qs.notitle")) & (WS_CAPTION | WS_THICKFRAME); // NOLINT
	const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE) | removed;
	const auto exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
	if ((style & (WS_CHILD | WS_MINIMIZE)) != 0) return false;
	if ((exStyle & (WS_EX_TOPMOST | WS_EX_NOACTIVATE)) != 0) return false;
	if ((exStyle & WS_EX_TOOLWINDOW) != 0 && (exStyle & WS_EX_APPWINDOW) == 0) return false;
	const auto owned = GetWindow(hwnd, GW_OWNER) != nullptr;
	if ((style & WS_THICKFRAME) != 0) return !owned;
	// An unowned window that asks for a taskbar button is an app's main window even without a frame,
	// as kitty's with hide_window_decorations; the tracker takes it on the same terms.
	if ((exStyle & WS_EX_APPWINDOW) != 0 && !owned && GetWindowTextLengthW(hwnd) > 0) return true;
	if ((style & WS_CAPTION) != WS_CAPTION || GetWindowTextLengthW(hwnd) == 0) return false;
	return !owned || standardDialog(hwnd);
}

} // namespace qs::windows::parking
