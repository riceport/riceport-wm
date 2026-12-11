#include "blur_sources.hpp"

#include "blur_layer.hpp"
#include "thumbnail_alpha.hpp"
#include "util.hpp"
#include "panel_stack.hpp"
#include "scratchpad.hpp"
#include "window_decorations.hpp"

namespace qs::windows::blur {

namespace {

constexpr WORD SHARED_THUMBNAIL_ORDINAL = 147;
constexpr DWORD SHARED_THUMBNAIL_KIND = 2;
constexpr int MAX_BEHIND = 24;
using CreateThumbnailVisual = HRESULT(WINAPI*)(HWND, HWND, DWORD, DWM_THUMBNAIL_PROPERTIES*, void*, void**, HTHUMBNAIL*);

HRESULT createThumbnail(HWND host, HWND source, IDCompositionDesktopDevice* device, DWM_THUMBNAIL_PROPERTIES* props,
                        IDCompositionVisual** visual, HTHUMBNAIL* handle) {
	static auto create = reinterpret_cast<CreateThumbnailVisual>(
	    GetProcAddress(GetModuleHandleW(L"dwmapi.dll"), MAKEINTRESOURCEA(SHARED_THUMBNAIL_ORDINAL)));
	if (create == nullptr) return E_NOTIMPL;
	__try {
		return create(host, source, SHARED_THUMBNAIL_KIND, props, device, reinterpret_cast<void**>(visual), handle);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return E_FAIL;
	}
}

} // namespace

bool cloaked(HWND hwnd) {
	DWORD value = 0;
	return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &value, sizeof(value))) && value != 0;
}

QRect windowRect(HWND hwnd) {
	RECT r {};
	if (!GetWindowRect(hwnd, &r)) return {};
	return {r.left, r.top, r.right - r.left, r.bottom - r.top};
}

QRect frameOf(HWND hwnd) {
	RECT bounds {};
	if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds)))) return {};
	return {bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top};
}

QRect monitorOf(HWND hwnd) {
	MONITORINFO info {.cbSize = sizeof(MONITORINFO)};
	if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info)) return {};
	const auto& r = info.rcMonitor;
	return {r.left, r.top, r.right - r.left, r.bottom - r.top};
}

bool topmost(HWND hwnd) { return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0; }

QList<Behind> behind(HWND window, const QList<HWND>& skip, const QRect& area, bool everything) {
	QList<Behind> found;
	const auto monitor = monitorOf(window);
	auto* shell = GetShellWindow();
	// The special's dim darkens what is under it: it belongs in the picture.
	auto* dim = Scratchpad::instance()->dimWindow();
	for (auto* hwnd = GetWindow(window, GW_HWNDNEXT); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (skip.contains(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd) || cloaked(hwnd)) continue;
		if (GetPropW(hwnd, OWNER_PROP) == window) continue;
		const auto rect = windowRect(hwnd);
		if (!rect.intersects(area)) continue;
		if (hwnd != shell && hwnd != dim && !everything) {
			DWORD pid = 0;
			GetWindowThreadProcessId(hwnd, &pid);
			const auto wallpaper = rect.contains(monitor) && PanelStack::instance()->isWallpaper(hwnd);
			if (isRiceportProcess(pid) && !BlurLayer::isLayerWindow(hwnd) && !wallpaper) continue;
		}
		found.prepend({.hwnd = hwnd, .rect = rect, .opacity = DecorationManager::copyAlpha(hwnd)});
		if (hwnd == shell || found.size() >= MAX_BEHIND) break;
	}
	return found;
}

Copy copyOf(HWND host, IDCompositionDesktopDevice* device, HWND source, const QSize& size, BYTE opacity) {
	DWM_THUMBNAIL_PROPERTIES props {};
	props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | COMPOSITION_THUMBNAIL;
	props.fVisible = TRUE;
	props.opacity = opacity;
	props.rcSource = {0, 0, size.width(), size.height()};
	props.rcDestination = {0, 0, size.width(), size.height()};
	Copy copy;
	const auto made = SUCCEEDED(createThumbnail(host, source, device, &props, copy.visual.GetAddressOf(), &copy.handle))
	               && copy.visual != nullptr;
	if (!made) {
		if (copy.handle != nullptr) DwmUnregisterThumbnail(copy.handle);
		return {};
	}
	return copy;
}

void addCopies(HWND host, IDCompositionDesktopDevice* device, IDCompositionVisual2* parent, const QList<Behind>& sources,
               QPoint origin, std::vector<Copy>& into) {
	for (const auto& source: sources) {
		auto copy = copyOf(host, device, source.hwnd, source.rect.size(), source.opacity);
		if (copy.visual == nullptr) continue;
		copy.visual->SetOffsetX(static_cast<float>(source.rect.x() - origin.x()));
		copy.visual->SetOffsetY(static_cast<float>(source.rect.y() - origin.y()));
		parent->AddVisual(copy.visual.Get(), FALSE, nullptr);
		into.push_back(std::move(copy));
	}
}

void dropCopies(std::vector<Copy>& copies, IDCompositionVisual2* parent) {
	for (auto& copy: copies)
		if (copy.handle != nullptr) DwmUnregisterThumbnail(copy.handle);
	copies.clear();
	if (parent != nullptr) parent->RemoveAllVisuals();
}

bool roundedClip(IDCompositionDesktopDevice* device, float radius, Microsoft::WRL::ComPtr<IDCompositionRectangleClip>& clip) {
	const auto r = radius;
	return SUCCEEDED(device->CreateRectangleClip(clip.GetAddressOf()))
	    && SUCCEEDED(clip->SetTopLeftRadiusX(r)) && SUCCEEDED(clip->SetTopLeftRadiusY(r))
	    && SUCCEEDED(clip->SetTopRightRadiusX(r)) && SUCCEEDED(clip->SetTopRightRadiusY(r))
	    && SUCCEEDED(clip->SetBottomLeftRadiusX(r)) && SUCCEEDED(clip->SetBottomLeftRadiusY(r))
	    && SUCCEEDED(clip->SetBottomRightRadiusX(r)) && SUCCEEDED(clip->SetBottomRightRadiusY(r));
}

void placeClip(IDCompositionRectangleClip* clip, const QRect& rect) {
	clip->SetLeft(static_cast<float>(rect.left()));
	clip->SetTop(static_cast<float>(rect.top()));
	clip->SetRight(static_cast<float>(rect.left() + rect.width()));
	clip->SetBottom(static_cast<float>(rect.top() + rect.height()));
}

} // namespace qs::windows::blur
