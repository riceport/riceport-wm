#pragma once

// Taking the Windows title bar off a window and giving it back. Shared by the manager and the elevated helper, which
// does the same for windows the manager can't restyle.

#include <windows.h>

namespace qs::windows::titles {

inline constexpr auto NO_TITLE_PROP = L"qs.notitle";

inline void refreshFrame(HWND hwnd) {
	SetWindowPos(
	    hwnd, nullptr, 0, 0, 0, 0,
	    SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED
	        | SWP_ASYNCWINDOWPOS
	);
}

inline bool floating(HWND hwnd) {
	return GetPropW(hwnd, L"qs.nomin") == nullptr && IsZoomed(hwnd) == FALSE && IsIconic(hwnd) == FALSE;
}

// Keep the client area where it was: grow or shrink the frame around it.
inline void fitFrame(HWND hwnd, LONG_PTR style) {
	RECT client {};
	POINT origin {};
	if (!floating(hwnd) || !GetClientRect(hwnd, &client) || !ClientToScreen(hwnd, &origin)) {
		refreshFrame(hwnd);
		return;
	}
	OffsetRect(&client, origin.x, origin.y);
	const auto exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
	if (!AdjustWindowRectExForDpi(&client, static_cast<DWORD>(style), GetMenu(hwnd) != nullptr, exStyle, GetDpiForWindow(hwnd))) {
		refreshFrame(hwnd);
		return;
	}
	SetWindowPos(
	    hwnd, nullptr, client.left, client.top, client.right - client.left, client.bottom - client.top,
	    SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED | SWP_ASYNCWINDOWPOS
	);
}

inline bool drawsOwnTitle(HWND hwnd) {
	RECT window {};
	POINT client {};
	if (!GetWindowRect(hwnd, &window) || !ClientToScreen(hwnd, &client)) return false;
	return client.y - window.top < GetSystemMetricsForDpi(SM_CYCAPTION, GetDpiForWindow(hwnd)) / 2;
}

inline void stripTitle(HWND hwnd) {
	const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
	if ((style & WS_CAPTION) != WS_CAPTION) return;
	// A title bar is there again: anything saved from an earlier strip is stale.
	RemovePropW(hwnd, NO_TITLE_PROP);
	if (drawsOwnTitle(hwnd)) return;
	const auto removed = style & (WS_CAPTION | WS_THICKFRAME);
	SetPropW(hwnd, NO_TITLE_PROP, reinterpret_cast<HANDLE>(removed)); // NOLINT
	SetWindowLongPtrW(hwnd, GWL_STYLE, style & ~removed);
	fitFrame(hwnd, style & ~removed);
}

inline void giveTitleBack(HWND hwnd) {
	const auto removed = reinterpret_cast<LONG_PTR>(RemovePropW(hwnd, NO_TITLE_PROP)) & (WS_CAPTION | WS_THICKFRAME); // NOLINT
	if (removed == 0) return;
	const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE) | removed;
	SetWindowLongPtrW(hwnd, GWL_STYLE, style);
	fitFrame(hwnd, style);
}

} // namespace qs::windows::titles
