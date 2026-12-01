#pragma once

#include <algorithm>
#include <windows.h>

namespace qs::windows::dwmclip {

inline LONG clippedOverflow(LONG windowExtent, LONG tileExtent, LONG requestedTrim) {
    return std::max<LONG>({0, requestedTrim, windowExtent - tileExtent});
}

inline RECT clipBounds(RECT rect, LONG trimRight, LONG trimBottom) {
    if (trimRight > 0) rect.right = std::max(rect.left + 1, rect.right - trimRight);
    if (trimBottom > 0) rect.bottom = std::max(rect.top + 1, rect.bottom - trimBottom);
    return rect;
}

inline RECT clipManagedTile(RECT rect, bool tiled, LONG windowWidth, LONG windowHeight,
                            LONG tileWidth, LONG tileHeight, LONG trimRight, LONG trimBottom) {
    if (!tiled || tileWidth <= 0 || tileHeight <= 0 || windowWidth <= 0 || windowHeight <= 0)
        return rect;
    return clipBounds(rect, clippedOverflow(windowWidth, tileWidth, trimRight),
                      clippedOverflow(windowHeight, tileHeight, trimBottom));
}

inline float customRadius(float original, LONG radius) {
    if (original <= 0.0f || radius <= 0) return original;
    return original * static_cast<float>(std::clamp<LONG>(radius, 0, 200)) / 8.0f;
}

} // namespace qs::windows::dwmclip
