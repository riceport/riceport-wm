#pragma once

#include <vector>

#include <dcomp.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <qlist.h>
#include <qrect.h>
#include <qt_windows.h>

// Pieces shared by the blur drawn under windows (blur_layer.cpp) and the copy a dragged window
// becomes (drag_stage.cpp): live copies of windows inside a composition tree, and what lies
// behind a window.
namespace qs::windows::blur {

// The blur everywhere else (slide_backdrop.cpp, dwindle_scene.cpp addBlur).
inline constexpr float DEVIATION = 12.0f;
// Every update of a copy needs it: without it DWM refuses the whole call.
inline constexpr DWORD COMPOSITION_THUMBNAIL = 0x04000000;
// On a floating window's blur window: the window it is drawn for.
inline constexpr auto OWNER_PROP = L"qs.blurfor";

[[nodiscard]] bool cloaked(HWND hwnd);
[[nodiscard]] QRect windowRect(HWND hwnd);
[[nodiscard]] QRect frameOf(HWND hwnd);
[[nodiscard]] QRect monitorOf(HWND hwnd);
[[nodiscard]] bool topmost(HWND hwnd);

struct Behind {
	HWND hwnd = nullptr;
	QRect rect;
	BYTE opacity = 255;
	bool operator==(const Behind&) const = default;
};

// The windows under `window` that cross `area`, bottom first, down to the wallpaper, leaving out
// `skip`. Without `everything`, Riceport's own windows count only as the wallpaper or as blur
// layers; with it, every window counts (the scene, dims), as the eye sees them. The window's own
// blur window never counts.
[[nodiscard]] QList<Behind> behind(HWND window, const QList<HWND>& skip, const QRect& area, bool everything = false);

struct Copy {
	HTHUMBNAIL handle = nullptr;
	Microsoft::WRL::ComPtr<IDCompositionVisual> visual;
};

// A live copy of `source` as a visual of `device`, drawn by `host`; null visual if it failed.
[[nodiscard]] Copy copyOf(HWND host, IDCompositionDesktopDevice* device, HWND source, const QSize& size, BYTE opacity);
// Live copies of `sources` on top of `parent`'s children, bottom first, placed relative to `origin`.
void addCopies(HWND host, IDCompositionDesktopDevice* device, IDCompositionVisual2* parent, const QList<Behind>& sources,
               QPoint origin, std::vector<Copy>& into);
void dropCopies(std::vector<Copy>& copies, IDCompositionVisual2* parent);

// A clip with every corner rounded by `radius`.
[[nodiscard]] bool roundedClip(IDCompositionDesktopDevice* device, float radius,
                               Microsoft::WRL::ComPtr<IDCompositionRectangleClip>& clip);
void placeClip(IDCompositionRectangleClip* clip, const QRect& rect);

} // namespace qs::windows::blur
