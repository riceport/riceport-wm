#include "mouse_hook.hpp"

#include "blur_layer.hpp"
#include "focus_shadow.hpp"

#include <qlogging.h>
#include <qloggingcategory.h>
#include <qt_windows.h>

#include "key_binds.hpp"
#include "key_input.hpp"
#include "super_drag.hpp"
#include "util.hpp"

namespace qs::windows {

namespace {
Q_LOGGING_CATEGORY(logMouseHook, "quickshell.windows.mousehook", QtWarningMsg);

constexpr UINT WM_REHOOK = WM_APP + 1;
} // namespace

MouseHook* MouseHook::instance() {
	static auto* hook = new MouseHook(); // NOLINT
	return hook;
}

void MouseHook::acquire() {
	if (this->holders++ == 0) this->start();
}

void MouseHook::release() {
	if (this->holders <= 0) return;
	if (--this->holders == 0) this->stop();
}

void MouseHook::moveToFront() {
	auto id = this->threadId.load();
	if (this->running && id != 0) PostThreadMessageW(id, WM_REHOOK, 0, 0);
}

void MouseHook::start() {
	if (this->running) return;
	this->failed.store(false);
	this->stopRequested.store(false);
	this->threadId.store(0);
	this->running = true;
	this->thread = std::thread([this] { this->threadMain(); });
	while (this->threadId.load() == 0 && !this->failed.load()) Sleep(0);
}

void MouseHook::stop() {
	if (!this->running) return;
	this->stopRequested.store(true);
	auto id = this->threadId.load();
	if (id != 0) PostThreadMessageW(id, WM_QUIT, 0, 0);
	this->thread.join();
	this->running = false;
}

void MouseHook::threadMain() {
	MSG msg {};
	PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
	prioritizeInputThread(THREAD_PRIORITY_TIME_CRITICAL);

	auto* hook = SetWindowsHookExW(WH_MOUSE_LL, &MouseHook::hookProc, GetModuleHandleW(nullptr), 0);
	if (hook == nullptr) {
		qCWarning(logMouseHook) << "Mouse hook unavailable, error" << GetLastError();
		this->failed.store(true);
		return;
	}
	this->threadId.store(GetCurrentThreadId());
	if (this->stopRequested.load()) {
		UnhookWindowsHookEx(hook);
		return;
	}

	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		if (msg.hwnd == nullptr && msg.message == WM_REHOOK) {
			auto* front = SetWindowsHookExW(WH_MOUSE_LL, &MouseHook::hookProc, GetModuleHandleW(nullptr), 0);
			if (front != nullptr) {
				UnhookWindowsHookEx(hook);
				hook = front;
			}
			continue;
		}
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}

	UnhookWindowsHookEx(hook);
	SuperDragManager::onHookStopped();
}

LRESULT CALLBACK MouseHook::hookProc(int code, WPARAM wParam, LPARAM lParam) {
	if (code == HC_ACTION) {
		auto* info = reinterpret_cast<MSLLHOOKSTRUCT*>(lParam); // NOLINT(performance-no-int-to-ptr)
		if (SuperDragManager::onMouseHook(wParam, info)) return 1;
		if (KeyBinds::onMouseHook(wParam, info)) return 1;

		auto button = wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN
		           || wParam == WM_XBUTTONDOWN;
		if (button && (info->flags & LLMHF_INJECTED) == 0) keys::notePress(info->time);
		if (button && (info->flags & LLMHF_INJECTED) == 0) keys::noteClick(info->pt, GetTickCount());
		if (wParam == WM_MOUSEMOVE && (info->flags & LLMHF_INJECTED) == 0) FocusShadow::notePointer(info->pt);
		if (wParam == WM_MOUSEMOVE) BlurLayer::notePointer();
	}

	return CallNextHookEx(nullptr, code, wParam, lParam);
}

} // namespace qs::windows
