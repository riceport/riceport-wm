#pragma once

#include <cstdint>
#include <cwchar>
#include <iterator>
#include <string>

#include <windows.h>
#include <dwmapi.h>

namespace qs::windows::elevated {

constexpr std::uint32_t MAGIC = 0x52505748;
constexpr std::uint32_t VERSION = 8;

enum class Op : std::uint32_t {
	Hello = 0,
	SetWindowPos = 1,
	ShowWindow = 2,
	SetWindowPlacement = 3,
	PinWindow = 4,
	MoveToDesktop = 5,
	KeyListen = 6,
	SetProp = 7,
	DwmClip = 8,
	Layered = 9,
	Foreground = 10,
	Title = 11,
	DwmAttribute = 12,
	TrayMenuHook = 13,
};

// Op::Layered flags: change only the alpha, add the layered style we own, or give the window back as it was.
enum LayeredAction : std::uint32_t {
	LayeredAlpha = 0,
	LayeredAdd = 1,
	LayeredRestore = 2,
};

enum TitleAction : std::uint32_t {
	TitleStrip = 0,
	TitleRestore = 1,
};

inline bool allowedDwmAttribute(int attribute) {
	return attribute == DWMWA_TRANSITIONS_FORCEDISABLED || attribute == DWMWA_WINDOW_CORNER_PREFERENCE
	    || attribute == DWMWA_BORDER_COLOR;
}

inline constexpr auto LAYERED_MARK = L"RiceportAddedLayered";

inline constexpr const wchar_t* PROP_NAMES[] = {
    L"qs.nomin", L"qs.tw", L"qs.th", L"qs.clipped", L"qs.drag", L"qs.gx", L"qs.gy", L"qs.gw", L"qs.gh", L"qs.sceneowner",
};

inline int propIndex(const wchar_t* name) {
	for (int i = 0; i < static_cast<int>(std::size(PROP_NAMES)); i++) {
		if (std::wcscmp(PROP_NAMES[i], name) == 0) return i;
	}
	return -1;
}

struct Request {
	std::uint32_t magic = MAGIC;
	std::uint32_t version = VERSION;
	Op op = Op::Hello;
	std::uint32_t flags = 0;
	std::uint64_t hwnd = 0;
	std::uint64_t after = 0;
	std::int32_t x = 0;
	std::int32_t y = 0;
	std::int32_t cx = 0;
	std::int32_t cy = 0;
	std::int32_t command = 0;
	std::int32_t reserved = 0;
	WINDOWPLACEMENT placement {};
};

struct Reply {
	std::uint32_t magic = MAGIC;
	std::uint32_t ok = 0;
	std::uint32_t error = 0;
	std::uint32_t reserved = 0;
};

struct KeyEvent {
	std::uint32_t magic = MAGIC;
	std::uint32_t vk = 0;
	std::uint32_t scan = 0;
	std::uint32_t flags = 0;
	std::uint32_t time = 0;
	std::uint32_t reserved = 0;
	std::uint64_t extraInfo = 0;
	std::uint8_t keys[32] {};
};

enum KeyAction : std::uint32_t {
	KeyActionMask = 1 << 0,
	KeyActionMaskedRelease = 1 << 1,
};

struct KeyVerdict {
	std::uint32_t magic = MAGIC;
	std::uint32_t swallow = 0;
	std::uint32_t actions = 0;
	std::uint32_t reserved = 0;
};

inline bool keyDown(const std::uint8_t (&keys)[32], int vk) {
	return vk >= 0 && vk < 256 && (keys[vk / 8] & (1u << (vk % 8))) != 0;
}
constexpr UINT ALLOWED_SWP = SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_NOREDRAW | SWP_NOACTIVATE
                           | SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_HIDEWINDOW | SWP_NOCOPYBITS | SWP_NOOWNERZORDER
                           | SWP_NOSENDCHANGING | SWP_DEFERERASE | SWP_ASYNCWINDOWPOS;

inline bool allowedShowCommand(int command) {
	switch (command) {
	case SW_SHOWNOACTIVATE:
	case SW_SHOWNA:
	case SW_RESTORE:
	case SW_MAXIMIZE:
	case SW_MINIMIZE:
	case SW_SHOWMINNOACTIVE:
	case SW_SHOWNORMAL:
	case SW_SHOW:
	case SW_HIDE: return true;
	default: return false;
	}
}

inline std::wstring pipeName() {
	DWORD session = 0;
	ProcessIdToSessionId(GetCurrentProcessId(), &session);
	return L"\\\\.\\pipe\\riceport-wm-" + std::to_wstring(session);
}

} // namespace qs::windows::elevated
