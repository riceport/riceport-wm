#include "drag_stage.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>

#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <qloggingcategory.h>
#include <qrect.h>
#include <qscopeguard.h>

#include "blur_layer.hpp"
#include "blur_sources.hpp"
#include "dwindle_scene.hpp"
#include "elevated_helper/client.hpp"
#include "hypr_blur.hpp"
#include "panel_stack.hpp"
#include "window_decorations.hpp"
#include "tiling.hpp"
#include "window_tracker.hpp"

namespace qs::windows::drag_stage {

namespace {

Q_LOGGING_CATEGORY(logDragStage, "riceport.wm.drag.stage", QtWarningMsg);

using Microsoft::WRL::ComPtr;

constexpr auto STAGE_CLASS = L"Riceport.DragStage";
// Room around the hidden window for its shadow.
constexpr int SHADOW_ROOM = 48;
constexpr int LOOK_EVERY_MS = 50;

LRESULT CALLBACK stageProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
	if (msg == WM_NCHITTEST) return HTTRANSPARENT;
	if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

struct Stage {
	HWND window = nullptr;
	HWND host = nullptr;
	QRect monitor;
	QMargins insets;
	QRect frame;
	QRect hidden;
	bool blurred = false;
	// Kept right under the shell's panels, with the real window right under it.
	bool overAll = false;

	ComPtr<IDCompositionDesktopDevice> device;
	ComPtr<IDCompositionTarget> target;
	ComPtr<IDCompositionVisual2> root;
	ComPtr<IDCompositionVisual2> patch;
	ComPtr<IDCompositionRectangleClip> patchClip;
	ComPtr<IDCompositionVisual2> blurGroup;
	ComPtr<IDCompositionRectangleClip> blurClip;
	ComPtr<IDCompositionVisual2> blurInner;
	ComPtr<IDCompositionGaussianBlurEffect> blur;
	ComPtr<IDCompositionVisual2> copyGroup;
	ComPtr<IDCompositionRectangleClip> copyClip;
	std::vector<blur::Copy> patchCopies;
	std::vector<blur::Copy> blurCopies;
	blur::Copy copy;
	QSize copySize;
	BYTE alpha = 255;
	QList<HWND> panels;
	QList<HWND> skip;
	QList<blur::Behind> behind;
	std::chrono::steady_clock::time_point looked;
};

std::mutex gMutex; // NOLINT
Stage* gStage = nullptr; // NOLINT
// Building waits on other windows (stacking over another app's window), and the GUI thread then
// takes sent messages: a second drag's request can arrive in the middle and must not lock again.
bool gBuilding = false; // NOLINT
std::atomic<HWND> gWindow = nullptr; // NOLINT
std::atomic<HWND> gHost = nullptr; // NOLINT

// The whole window, invisible resize border included, shifted so that its frame falls in the clip. DWM may
// size the thumbnail as the frame alone, yet it counts from the border all the same.
void sizeCopy(Stage& stage, const QRect& raw, const QRect& frame) {
	if (stage.copy.handle == nullptr || frame.size() == stage.copySize) return;
	DWM_THUMBNAIL_PROPERTIES props {};
	props.dwFlags = DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | blur::COMPOSITION_THUMBNAIL;
	props.fVisible = TRUE;
	props.opacity = stage.alpha;
	props.rcSource = {0, 0, raw.width(), raw.height()};
	props.rcDestination = props.rcSource;
	const auto sized = DwmUpdateThumbnailProperties(stage.copy.handle, &props);
	stage.copySize = frame.size();
	stage.copy.visual->SetOffsetX(static_cast<float>(-stage.insets.left()));
	stage.copy.visual->SetOffsetY(static_cast<float>(-stage.insets.top()));
	blur::placeClip(stage.copyClip.Get(), QRect(QPoint(0, 0), frame.size()));
	SIZE source {};
	DwmQueryThumbnailSourceSize(stage.copy.handle, &source);
	qCDebug(logDragStage) << "Copy of" << stage.window << "raw" << raw.size() << "frame" << frame.size() << "border"
	                      << stage.insets << "source" << source.cx << "x" << source.cy << "ok" << SUCCEEDED(sized);
}

// The real window stays hidden wherever it is: something else (the tiling, the app) may move it.
void hide(Stage& stage) {
	const auto real = blur::windowRect(stage.window);
	if (real.isEmpty() || real == stage.hidden) return;
	const auto covered = real.adjusted(-SHADOW_ROOM, -SHADOW_ROOM, SHADOW_ROOM, SHADOW_ROOM).intersected(stage.monitor);
	blur::placeClip(stage.patchClip.Get(), covered.translated(-stage.monitor.topLeft()));
	stage.hidden = real;
}

// What lies behind changes during the drag (the scene starts animating the other tiles): look again
// now and then and redraw from what is there.
void lookBehind(Stage& stage, bool force) {
	const auto now = std::chrono::steady_clock::now();
	if (!force && now - stage.looked < std::chrono::milliseconds(LOOK_EVERY_MS)) return;
	stage.looked = now;
	auto behind = blur::behind(stage.window, stage.skip, stage.monitor, true);
	if (!force && behind == stage.behind) return;
	blur::dropCopies(stage.patchCopies, stage.patch.Get());
	blur::addCopies(stage.host, stage.device.Get(), stage.patch.Get(), behind, stage.monitor.topLeft(), stage.patchCopies);
	if (stage.blurred) {
		blur::dropCopies(stage.blurCopies, stage.blurInner.Get());
		blur::addCopies(stage.host, stage.device.Get(), stage.blurInner.Get(), behind, stage.monitor.topLeft(), stage.blurCopies);
	}
	stage.behind = std::move(behind);
	if (!logDragStage().isDebugEnabled()) return;
	QList<HWND> windows;
	for (const auto& source: std::as_const(stage.behind)) windows.append(source.hwnd);
	qCDebug(logDragStage) << "Behind" << stage.window << windows;
}

// Right under the shell's panels, and the window right under it: an order to raise the window that lands late lands
// there too. Activating it can still take it over everything, so this runs again with every move.
void stack(Stage& stage, UINT extra) {
	constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
	if (stage.overAll) {
		HWND lowestPanel = nullptr;
		auto hostSeen = false;
		auto hostOverPanel = false;
		auto windowOver = false;
		for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr && blur::topmost(hwnd); hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
			if (hwnd == stage.host) hostSeen = true;
			else if (hwnd == stage.window) windowOver = !hostSeen;
			else if (stage.panels.contains(hwnd)) {
				lowestPanel = hwnd;
				hostOverPanel = hostOverPanel || hostSeen;
			}
		}
		const auto moved = !hostSeen || hostOverPanel;
		if (moved) SetWindowPos(stage.host, lowestPanel != nullptr ? lowestPanel : HWND_TOPMOST, 0, 0, 0, 0, flags | extra);
		if (windowOver) elevated::setWindowPos(stage.window, stage.host, 0, 0, 0, 0, flags | SWP_ASYNCWINDOWPOS);
		if (moved || windowOver)
			qCDebug(logDragStage) << "Order of" << stage.window << "fixed: stage" << moved << "window over it" << windowOver;
		return;
	}
	auto* above = GetWindow(stage.window, GW_HWNDPREV);
	if (above == stage.host) return;
	const auto insertAfter = above != nullptr ? above : (blur::topmost(stage.window) ? HWND_TOPMOST : HWND_TOP);
	SetWindowPos(stage.host, insertAfter, 0, 0, 0, 0, flags | extra);
}

void place(Stage& stage, const QRect& raw) {
	hide(stage);
	const auto frame = raw.marginsRemoved(stage.insets);
	sizeCopy(stage, raw, frame);
	const auto local = frame.translated(-stage.monitor.topLeft());
	stage.copyGroup->SetOffsetX(static_cast<float>(local.x()));
	stage.copyGroup->SetOffsetY(static_cast<float>(local.y()));
	if (stage.blurred) blur::placeClip(stage.blurClip.Get(), local);
	stage.frame = frame;
}

void release(Stage& stage) {
	blur::dropCopies(stage.patchCopies, stage.patch.Get());
	blur::dropCopies(stage.blurCopies, stage.blurInner.Get());
	if (stage.copy.handle != nullptr) DwmUnregisterThumbnail(stage.copy.handle);
	stage.copy = {};
	if (stage.target != nullptr) stage.target->SetRoot(nullptr);
	if (stage.device != nullptr) stage.device->Commit();
	gHost.store(nullptr);
	gWindow.store(nullptr);
	if (stage.host != nullptr) DestroyWindow(stage.host);
	stage.host = nullptr;
}

bool build(Stage& stage) {
	auto* window = stage.window;
	const auto raw = blur::windowRect(window);
	const auto frame = blur::frameOf(window);
	stage.monitor = blur::monitorOf(window);
	if (raw.isEmpty() || frame.isEmpty() || stage.monitor.isEmpty()) return false;
	stage.insets = QMargins(frame.left() - raw.left(), frame.top() - raw.top(), raw.right() - frame.right(),
	                        raw.bottom() - frame.bottom());
	auto* tracker = WindowTracker::instance();
	auto* tracked = tracker != nullptr ? tracker->windowFor(window) : nullptr;
	stage.blurred = HyprBlur::wanted(tracked);
	stage.alpha = DecorationManager::copyAlpha(window);
	stage.overAll = TilingManager::active() != nullptr;

	static auto registered = false; // NOLINT
	auto* instance = GetModuleHandleW(nullptr);
	if (!registered) {
		WNDCLASSEXW cls {};
		cls.cbSize = sizeof(cls);
		cls.lpfnWndProc = &stageProc;
		cls.hInstance = instance;
		cls.lpszClassName = STAGE_CLASS;
		registered = RegisterClassExW(&cls) != 0;
	}
	const auto& m = stage.monitor;
	stage.host = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT
	                                 | WS_EX_LAYERED | (stage.overAll || blur::topmost(window) ? WS_EX_TOPMOST : 0),
	                             STAGE_CLASS, L"", WS_POPUP, m.x(), m.y(), m.width(), m.height(), nullptr, nullptr, instance,
	                             nullptr);
	if (stage.host == nullptr) return false;
	gHost.store(stage.host);
	SetLayeredWindowAttributes(stage.host, 0, 255, LWA_ALPHA);
	BOOL disableTransitions = TRUE;
	DwmSetWindowAttribute(stage.host, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));

	ComPtr<ID3D11Device> d3d;
	ComPtr<IDXGIDevice> dxgi;
	ComPtr<IDCompositionDevice3> device3;
	const auto radius = DwindleScene::cornerRadiusOf(window);
	auto made = SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
	                                        nullptr, 0, D3D11_SDK_VERSION, d3d.GetAddressOf(), nullptr, nullptr))
	         && SUCCEEDED(d3d.As(&dxgi))
	         && SUCCEEDED(DCompositionCreateDevice3(dxgi.Get(), IID_PPV_ARGS(stage.device.GetAddressOf())))
	         && SUCCEEDED(stage.device.As(&device3))
	         && SUCCEEDED(stage.device->CreateTargetForHwnd(stage.host, TRUE, stage.target.GetAddressOf()))
	         && SUCCEEDED(stage.device->CreateVisual(stage.root.GetAddressOf()))
	         && SUCCEEDED(stage.target->SetRoot(stage.root.Get()))
	         && SUCCEEDED(stage.device->CreateVisual(stage.patch.GetAddressOf()))
	         && SUCCEEDED(stage.device->CreateRectangleClip(stage.patchClip.GetAddressOf()))
	         && SUCCEEDED(stage.patch->SetClip(stage.patchClip.Get()))
	         && SUCCEEDED(stage.root->AddVisual(stage.patch.Get(), FALSE, nullptr))
	         && SUCCEEDED(stage.device->CreateVisual(stage.copyGroup.GetAddressOf()))
	         && blur::roundedClip(stage.device.Get(), radius, stage.copyClip)
	         && SUCCEEDED(stage.copyGroup->SetClip(stage.copyClip.Get()));
	if (!made) return false;

	// What the eye would see if the window weren't there, over where it is and its shadow.
	// Never the panels: they are over every window, whatever the order is while this one is being raised.
	stage.panels = PanelStack::instance()->aboveWindowHandles();
	stage.skip = QList<HWND> {stage.host, BlurLayer::instance()->floatBlurWindow(window)} + stage.panels;

	if (stage.blurred) {
		made = SUCCEEDED(stage.device->CreateVisual(stage.blurGroup.GetAddressOf()))
		    && blur::roundedClip(stage.device.Get(), radius, stage.blurClip)
		    && SUCCEEDED(stage.blurGroup->SetClip(stage.blurClip.Get()))
		    && SUCCEEDED(stage.device->CreateVisual(stage.blurInner.GetAddressOf()))
		    && SUCCEEDED(device3->CreateGaussianBlurEffect(stage.blur.GetAddressOf()))
		    && SUCCEEDED(stage.blur->SetStandardDeviation(blur::DEVIATION))
		    && SUCCEEDED(stage.blur->SetBorderMode(D2D1_BORDER_MODE_HARD))
		    && SUCCEEDED(stage.blurInner->SetEffect(stage.blur.Get()))
		    && SUCCEEDED(stage.blurGroup->AddVisual(stage.blurInner.Get(), FALSE, nullptr))
		    && SUCCEEDED(stage.root->AddVisual(stage.blurGroup.Get(), FALSE, nullptr));
		if (!made) return false;
	}
	lookBehind(stage, true);

	stage.copy = blur::copyOf(stage.host, stage.device.Get(), window, frame.size(), stage.alpha);
	made = stage.copy.visual != nullptr && SUCCEEDED(stage.copyGroup->AddVisual(stage.copy.visual.Get(), FALSE, nullptr))
	    && SUCCEEDED(stage.root->AddVisual(stage.copyGroup.Get(), FALSE, nullptr));
	if (!made) return false;
	place(stage, raw);
	if (FAILED(stage.device->Commit())) return false;
	DwmFlush();

	stack(stage, 0);
	ShowWindow(stage.host, SW_SHOWNOACTIVATE);
	return true;
}

} // namespace

bool begin(HWND window) {
	if (gBuilding) {
		qCDebug(logDragStage) << "Stage for" << window << "asked while another is being built; it moves for real";
		return false;
	}
	const auto started = std::chrono::steady_clock::now();
	auto lock = std::lock_guard(gMutex);
	gBuilding = true;
	const auto built = qScopeGuard([] { gBuilding = false; });
	if (gStage != nullptr) {
		release(*gStage);
		delete gStage;
		gStage = nullptr;
	}
	auto* stage = new Stage();
	stage->window = window;
	gWindow.store(window);
	if (!build(*stage)) {
		qCWarning(logDragStage) << "Could not stage" << window << "for its drag; it moves for real";
		release(*stage);
		delete stage;
		return false;
	}
	gStage = stage;
	// The scene may still be moving it as a tile: it goes on with the others.
	DwindleScene::letGo(window);
	if (stage->overAll) TilingManager::raiseForDrag(window, stage->host);
	qCDebug(logDragStage) << "Staged" << window << "in"
	                      << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count()
	                      << "ms, behind" << stage->behind.size() << "windows";
	return true;
}

void move(HWND window, const RECT& rect) {
	auto lock = std::lock_guard(gMutex);
	if (gStage == nullptr || gStage->window != window) return;
	place(*gStage, QRect(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top));
	lookBehind(*gStage, false);
	gStage->device->Commit();
	stack(*gStage, SWP_ASYNCWINDOWPOS);
}

bool staging(HWND window) {
	auto lock = std::lock_guard(gMutex);
	return gStage != nullptr && gStage->window == window;
}

HWND stagedWindow() { return gWindow.load(); }

HWND host() { return gHost.load(); }

void end(HWND window) {
	if (gBuilding) return;
	auto lock = std::lock_guard(gMutex);
	qCDebug(logDragStage) << "End for" << window << "staging" << (gStage != nullptr ? gStage->window : nullptr);
	if (gStage == nullptr || gStage->window != window) return;
	release(*gStage);
	delete gStage;
	gStage = nullptr;
}

} // namespace qs::windows::drag_stage
