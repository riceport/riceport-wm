#include "geometry.hpp"

#include <cmath>

using namespace qs::windows::dwmclip;

int main() {
    const RECT raw {7, 0, 958, 511};
    const auto zen = clipBounds(raw, clippedOverflow(965, 485, 0), 0);
    if (zen.left != 7 || zen.right != 478 || zen.bottom != 511) return 1;

    const auto tiny = clipBounds(raw, clippedOverflow(965, 10, 0),
                                 clippedOverflow(518, 10, 0));
    if (tiny.right != raw.left + 1 || tiny.bottom != raw.top + 3) return 2;

    const auto minimum = clipBounds(RECT {0, 0, 20, 20}, 500, 500);
    if (minimum.right != 1 || minimum.bottom != 1) return 3;

    const auto unchanged = clipBounds(raw, 0, 0);
    if (unchanged.right != raw.right || unchanged.bottom != raw.bottom) return 4;

    if (clippedOverflow(100, 200, -15) != 0) return 5;
    if (clippedOverflow(100, 200, 8) != 8) return 6;
    if (clippedOverflow(200, 100, 20) != 100) return 7;

    const RECT full {7, 0, 958, 1030};
    const auto normal = clipManagedTile(full, true, 965, 1037, 965, 1037, 0, 0);
    if (normal.left != full.left || normal.right != full.right || normal.bottom != full.bottom) return 11;
    const auto floating = clipManagedTile(full, false, 1200, 1037, 500, 300, 400, 400);
    if (floating.right != full.right || floating.bottom != full.bottom) return 12;
    const auto noTile = clipManagedTile(full, true, 1200, 1037, 0, 300, 400, 400);
    if (noTile.right != full.right || noTile.bottom != full.bottom) return 13;

    if (customRadius(8.0f, 18) != 18.0f) return 8;
    if (customRadius(8.0f, 6) != 6.0f) return 9;
    if (customRadius(0.0f, 18) != 0.0f) return 10;
    if (customRadius(8.0f, 0) != 8.0f) return 11;
    return 0;
}
