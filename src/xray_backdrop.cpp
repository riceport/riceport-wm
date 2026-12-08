#include "xray_backdrop.hpp"

#include <map>

#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <qloggingcategory.h>

#include "elevated_helper/client.hpp"
#include "util.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logXray, "riceport.wm.xray", QtInfoMsg);

using Microsoft::WRL::ComPtr;

MIDL_INTERFACE("EACDD04C-117E-4E17-88F4-D1B12B0E3D89")
InteropCompositionTarget: IUnknown {
	virtual HRESULT STDMETHODCALLTYPE SetRoot(IDCompositionVisual* visual) = 0;
};
using CreateSharedResourceFn = HRESULT(STDMETHODCALLTYPE*)(void*, REFIID, void**);
using OpenSharedResourceHandleFn = HRESULT(STDMETHODCALLTYPE*)(void*, InteropCompositionTarget*, HANDLE*);

constexpr WORD SharedThumbnailOrdinal = 147;
constexpr DWORD SharedThumbnailKind = 2;
constexpr DWORD CompositionThumbnail = 0x04000000;
constexpr float BlurDeviation = 12.0f;
using CreateThumbnailVisual = HRESULT(WINAPI*)(HWND, HWND, DWORD, DWM_THUMBNAIL_PROPERTIES*, void*, void**, HTHUMBNAIL*);

struct Shared {
	ComPtr<IDCompositionVisual2> root;
	ComPtr<IDCompositionVisual> thumbnail;
	HTHUMBNAIL handle = nullptr;
	ComPtr<IDCompositionGaussianBlurEffect> blur;
	ComPtr<InteropCompositionTarget> target;
	HANDLE shared = nullptr;
	HWND source = nullptr;
};

ComPtr<IDCompositionDesktopDevice> gDevice;
HWND gHost = nullptr;
std::map<HWND, Shared> gShared;

bool createDevice() {
	if (gDevice) return true;
	ComPtr<ID3D11Device> d3d;
	ComPtr<IDXGIDevice> dxgi;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
	                             nullptr, 0, D3D11_SDK_VERSION, d3d.GetAddressOf(), nullptr, nullptr))
	    || FAILED(d3d.As(&dxgi))
	    || FAILED(DCompositionCreateDevice3(dxgi.Get(), IID_PPV_ARGS(gDevice.GetAddressOf()))))
	{
		gDevice.Reset();
		return false;
	}
	return true;
}

bool createHost() {
	if (gHost) return true;
	WNDCLASSEXW cls {};
	cls.cbSize = sizeof(cls);
	cls.lpfnWndProc = &DefWindowProcW;
	cls.hInstance = GetModuleHandleW(nullptr);
	cls.lpszClassName = L"Riceport.XrayBackdropHost";
	RegisterClassExW(&cls);
	gHost = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
	                        cls.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, cls.hInstance, nullptr);
	if (!gHost) return false;
	ShowWindow(gHost, SW_SHOWNOACTIVATE);
	return true;
}

QRect frameOf(HWND window) {
	RECT r {};
	if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) return {};
	return {r.left, r.top, r.right - r.left, r.bottom - r.top};
}

HWND wallpaperFor(const QRect& work) {
	HWND found = nullptr;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (hwnd == gHost || !IsWindowVisible(hwnd) || !frameOf(hwnd).contains(work)) continue;
		DWORD pid = 0;
		GetWindowThreadProcessId(hwnd, &pid);
		if (isRiceportProcess(pid) && (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) return hwnd;
		if (hwnd == GetShellWindow()) found = hwnd;
	}
	return found;
}

void release(Shared& shared) {
	if (shared.handle) DwmUnregisterThumbnail(shared.handle);
	if (shared.shared) CloseHandle(shared.shared);
	shared = {};
}

bool build(HWND window, Shared& shared) {
	MONITORINFO monitor {sizeof(monitor)};
	if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) return false;
	const QRect screen(monitor.rcMonitor.left, monitor.rcMonitor.top, monitor.rcMonitor.right - monitor.rcMonitor.left,
	                   monitor.rcMonitor.bottom - monitor.rcMonitor.top);
	shared.source = wallpaperFor(screen);
	if (!shared.source) return false;
	const auto wallpaper = frameOf(shared.source);

	static auto create = reinterpret_cast<CreateThumbnailVisual>(
	    GetProcAddress(GetModuleHandleW(L"dwmapi.dll"), MAKEINTRESOURCEA(SharedThumbnailOrdinal)));
	if (!create) return false;
	DWM_THUMBNAIL_PROPERTIES props {};
	props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | CompositionThumbnail;
	props.fVisible = TRUE;
	props.opacity = 255;
	props.rcSource = {0, 0, wallpaper.width(), wallpaper.height()};
	props.rcDestination = {0, 0, wallpaper.width(), wallpaper.height()};
	if (FAILED(create(gHost, shared.source, SharedThumbnailKind, &props, gDevice.Get(),
	                  reinterpret_cast<void**>(shared.thumbnail.GetAddressOf()), &shared.handle))
	    || !shared.thumbnail)
		return false;

	ComPtr<IDCompositionDevice3> device3;
	auto* table = *reinterpret_cast<void***>(gDevice.Get());
	if (FAILED(gDevice.As(&device3))
	    || FAILED(gDevice->CreateVisual(shared.root.GetAddressOf()))
	    || FAILED(device3->CreateGaussianBlurEffect(shared.blur.GetAddressOf()))
	    || FAILED(shared.blur->SetStandardDeviation(BlurDeviation))
	    || FAILED(shared.blur->SetBorderMode(D2D1_BORDER_MODE_HARD))
	    || FAILED(shared.root->SetEffect(shared.blur.Get()))
	    || FAILED(shared.root->AddVisual(shared.thumbnail.Get(), FALSE, nullptr))
	    || FAILED(reinterpret_cast<CreateSharedResourceFn>(table[27])(
	        gDevice.Get(), __uuidof(InteropCompositionTarget), reinterpret_cast<void**>(shared.target.GetAddressOf())))
	    || FAILED(shared.target->SetRoot(shared.root.Get()))
	    || FAILED(gDevice->Commit())
	    || FAILED(reinterpret_cast<OpenSharedResourceHandleFn>(table[28])(gDevice.Get(), shared.target.Get(), &shared.shared))
	    || !shared.shared)
		return false;
	return true;
}

} // namespace

void XrayBackdrop::start() {
	if (qEnvironmentVariableIntValue("RICEPORT_XRAY_POC") != 1) return;
	static auto* backdrop = new XrayBackdrop(); // NOLINT
	(void)backdrop;
}

XrayBackdrop::XrayBackdrop() {
	qCInfo(logXray) << "Xray backdrop proof of concept on";
	this->timer.setInterval(1000);
	QObject::connect(&this->timer, &QTimer::timeout, this, [this] { this->sync(); });
	this->timer.start();
}

void XrayBackdrop::sync() {
	if (!createDevice() || !createHost()) return;
	for (auto it = gShared.begin(); it != gShared.end();) {
		if (IsWindow(it->first) && GetPropW(it->first, L"qs.blur") != nullptr) {
			++it;
			continue;
		}
		if (IsWindow(it->first)) elevated::removeProp(it->first, L"qs.xraysrc");
		release(it->second);
		it = gShared.erase(it);
	}
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (gShared.contains(hwnd) || !IsWindowVisible(hwnd) || GetPropW(hwnd, L"qs.blur") == nullptr) continue;
		wchar_t cls[64] {};
		GetClassNameW(hwnd, cls, 64);
		if (wcscmp(cls, L"CASCADIA_HOSTING_WINDOW_CLASS") != 0) continue;
		Shared shared;
		if (!build(hwnd, shared)) {
			qCInfo(logXray) << "Could not build a shared wallpaper for" << hwnd;
			release(shared);
			continue;
		}
		const auto set = elevated::setProp(hwnd, L"qs.xraysrc", shared.shared);
		qCInfo(logXray) << "Shared wallpaper" << shared.source << "for" << hwnd << "handle" << shared.shared << "prop" << set;
		gShared.emplace(hwnd, std::move(shared));
		SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
		             SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER
		                 | SWP_ASYNCWINDOWPOS);
	}
}

} // namespace qs::windows
