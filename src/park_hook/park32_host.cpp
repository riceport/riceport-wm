#include <windows.h>
#include <shellapi.h>

#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <utility>
#include <vector>

#include "park32_bridge.hpp"

namespace {

using SetEnabledFn = void (*)(BOOL, DWORD);
using ShutdownFn = void (*)();
using SetSinkFn = void (*)(HWND);
using SetTraceFn = void (*)(BOOL);
using WantFamilyFn = void (*)(DWORD, const DWORD*, int);
using ForgetFn = void (*)(DWORD);
using ReleaseFn = void (*)();
using ActiveFn = BOOL (*)(LONG, HWND*, DWORD*);
using AnswerFn = void (*)(LONG, HMENU, int, UINT);

struct Park {
	HMODULE module = nullptr;
	HOOKPROC proc = nullptr;
	SetEnabledFn setEnabled = nullptr;
	ShutdownFn shutdown = nullptr;
	SetSinkFn setSink = nullptr;
	SetTraceFn setTrace = nullptr;
	WantFamilyFn wantFamily = nullptr;
	ForgetFn forget = nullptr;
	ReleaseFn release = nullptr;
	ActiveFn active = nullptr;
	AnswerFn answer = nullptr;
};

Park gPark;
DWORD gShell = 0;
std::vector<std::pair<DWORD, HHOOK>> gHooks;

template <typename Fn>
Fn exported(const char* name) {
	return reinterpret_cast<Fn>(GetProcAddress(gPark.module, name)); // NOLINT
}

bool loadPark() {
	wchar_t path[MAX_PATH] {};
	const auto length = GetModuleFileNameW(nullptr, path, MAX_PATH);
	if (length == 0 || length >= MAX_PATH) return false;
	auto* slash = std::wcsrchr(path, L'\\');
	if (slash == nullptr) return false;
	slash[1] = L'\0';
	if (wcscat_s(path, qs::windows::park32::DLL_NAME) != 0) return false;
	gPark.module = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (gPark.module == nullptr) return false;
	gPark.proc = exported<HOOKPROC>("qsParkCallWndProc");
	gPark.setEnabled = exported<SetEnabledFn>("qsParkSetEnabled");
	gPark.shutdown = exported<ShutdownFn>("qsParkShutdown");
	gPark.setSink = exported<SetSinkFn>("qsTrayMenuSetSink");
	gPark.setTrace = exported<SetTraceFn>("qsTrayMenuSetTrace");
	gPark.wantFamily = exported<WantFamilyFn>("qsTrayMenuWantFamily");
	gPark.forget = exported<ForgetFn>("qsTrayMenuForget");
	gPark.release = exported<ReleaseFn>("qsTrayMenuOwnRelease");
	gPark.active = exported<ActiveFn>("qsTrayMenuActive");
	gPark.answer = exported<AnswerFn>("qsTrayMenuAnswer");
	return gPark.proc != nullptr && gPark.setEnabled != nullptr && gPark.shutdown != nullptr && gPark.setSink != nullptr
	    && gPark.setTrace != nullptr && gPark.wantFamily != nullptr && gPark.forget != nullptr && gPark.release != nullptr
	    && gPark.active != nullptr && gPark.answer != nullptr;
}

bool threadAlive(DWORD thread) {
	auto* handle = OpenThread(SYNCHRONIZE, FALSE, thread);
	if (handle == nullptr) return false;
	const auto alive = WaitForSingleObject(handle, 0) == WAIT_TIMEOUT;
	CloseHandle(handle);
	return alive;
}

DWORD gHookError = 0; // NOLINT

bool hookThread(DWORD thread) {
	gHookError = 0;
	if (thread == 0) return false;
	std::erase_if(gHooks, [](const std::pair<DWORD, HHOOK>& entry) {
		if (threadAlive(entry.first)) return false;
		UnhookWindowsHookEx(entry.second);
		return true;
	});
	for (const auto& entry: gHooks) {
		if (entry.first == thread) return true;
	}
	auto* hook = SetWindowsHookExW(WH_CALLWNDPROC, gPark.proc, gPark.module, thread);
	if (hook == nullptr) {
		gHookError = GetLastError();
		return false;
	}
	gHooks.emplace_back(thread, hook);
	return true;
}

LRESULT onRequest(const qs::windows::park32::Request& request) {
	using qs::windows::park32::Op;
	switch (request.op) {
	case Op::Hook: return hookThread(static_cast<DWORD>(request.a)) ? 1 : -static_cast<LRESULT>(gHookError != 0 ? gHookError : 1);
	case Op::SetSink: gPark.setSink(reinterpret_cast<HWND>(static_cast<std::uintptr_t>(request.a))); return 1; // NOLINT
	case Op::SetTrace: gPark.setTrace(request.a != 0 ? TRUE : FALSE); return 1;
	case Op::WantFamily: {
		DWORD family[qs::windows::park32::MAX_FAMILY] {};
		const auto count = request.count < 0 ? 0 : (request.count > qs::windows::park32::MAX_FAMILY ? qs::windows::park32::MAX_FAMILY : request.count);
		for (int i = 0; i < count; i++) family[i] = request.family[i];
		gPark.wantFamily(static_cast<DWORD>(request.a), family, count);
		return 1;
	}
	case Op::Forget: gPark.forget(static_cast<DWORD>(request.a)); return 1;
	case Op::Release: gPark.release(); return 1;
	case Op::Active: {
		HWND owner = nullptr;
		DWORD thread = 0;
		if (gPark.active(static_cast<LONG>(request.a), &owner, &thread) == FALSE) return 0;
		return static_cast<LRESULT>(reinterpret_cast<std::uintptr_t>(owner)); // NOLINT
	}
	case Op::Answer:
		gPark.answer(
		    static_cast<LONG>(request.a),
		    reinterpret_cast<HMENU>(static_cast<std::uintptr_t>(request.b)), // NOLINT
		    static_cast<int>(request.c),
		    static_cast<UINT>(request.d)
		);
		return 1;
	default: return 0;
	}
}

LRESULT CALLBACK windowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	if (msg == WM_COPYDATA) {
		const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(lParam); // NOLINT
		if (data == nullptr || data->dwData != qs::windows::park32::COPYDATA_TAG || data->lpData == nullptr
		    || data->cbData != sizeof(qs::windows::park32::Request))
		{
			return 0;
		}
		qs::windows::park32::Request request {};
		std::memcpy(&request, data->lpData, sizeof(request));
		if (request.magic != qs::windows::park32::MAGIC) return 0;
		return onRequest(request);
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

DWORD shellArgument() {
	int count = 0;
	auto** args = CommandLineToArgvW(GetCommandLineW(), &count);
	DWORD shell = 0;
	for (int i = 1; args != nullptr && i + 1 < count; i++) {
		if (std::wcscmp(args[i], L"--shell") == 0) shell = static_cast<DWORD>(std::wcstoul(args[i + 1], nullptr, 10));
	}
	if (args != nullptr) LocalFree(args);
	return shell;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE /*previous*/, PWSTR /*command*/, int /*show*/) {
	gShell = shellArgument();
	if (gShell == 0) return 1;
	auto* shell = OpenProcess(SYNCHRONIZE, FALSE, gShell);
	if (shell == nullptr) return 2;
	if (!loadPark()) return 3;

	auto* single = CreateMutexW(nullptr, TRUE, qs::windows::park32::MUTEX_NAME);
	if (single == nullptr || GetLastError() == ERROR_ALREADY_EXISTS) return 4;

	WNDCLASSEXW windowClass {};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.lpfnWndProc = &windowProc;
	windowClass.hInstance = instance;
	windowClass.lpszClassName = qs::windows::park32::WINDOW_CLASS;
	RegisterClassExW(&windowClass);
	auto* window = CreateWindowExW(0, qs::windows::park32::WINDOW_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
	if (window == nullptr) return 5;
	ChangeWindowMessageFilterEx(window, WM_COPYDATA, MSGFLT_ALLOW, nullptr);

	gPark.setEnabled(FALSE, gShell);

	for (;;) {
		const auto woke = MsgWaitForMultipleObjects(1, &shell, FALSE, INFINITE, QS_ALLINPUT);
		if (woke == WAIT_OBJECT_0) break;
		MSG msg {};
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}

	for (const auto& entry: gHooks) UnhookWindowsHookEx(entry.second);
	gPark.shutdown();
	DestroyWindow(window);
	CloseHandle(single);
	CloseHandle(shell);
	return 0;
}
