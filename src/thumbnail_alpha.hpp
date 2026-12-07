#pragma once

#include <algorithm>
#include <cmath>

#include <windows.h>

namespace qs::windows {

// The alpha a layered window already carries (SetLayeredWindowAttributes), 255 otherwise.
inline BYTE layeredWindowAlpha(HWND hwnd) {
	if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED) == 0) return 255;
	BYTE alpha = 255;
	DWORD flags = 0;
	if (!GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) || (flags & LWA_ALPHA) == 0) return 255;
	return alpha;
}

// DWM already applies a layered window's alpha to its thumbnails
// (CSecondaryWindowRepresentation::UpdateAlpha), so a thumbnail shown at `wanted` opacity only
// needs the part the window does not carry yet.
inline BYTE thumbnailOpacity(HWND hwnd, double wanted, long minimum = 26) {
	const auto carried = layeredWindowAlpha(hwnd);
	const double target = std::clamp(wanted, 0.0, 1.0) * 255.0;
	const double extra = carried == 0 ? target : target * 255.0 / carried;
	return static_cast<BYTE>(std::clamp(std::lround(extra), minimum, 255L));
}

} // namespace qs::windows
