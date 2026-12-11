#include "key_input.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

#include <qlogging.h>
#include <qloggingcategory.h>
#include <qt_windows.h>

namespace qs::windows::keys {

namespace {

Q_LOGGING_CATEGORY(logLatency, "riceport.wm.latency", QtInfoMsg);

constexpr double SHORTCUT_LIMIT_MS = 2000;

std::atomic<std::int64_t> gShortcut = 0;  // NOLINT
std::atomic<bool> gShortcutShown = true; // NOLINT

std::int64_t ticks() {
	LARGE_INTEGER value {};
	QueryPerformanceCounter(&value);
	return value.QuadPart;
}

struct SharedState {
	std::atomic<std::uint32_t> superChord;
	std::atomic<std::uint32_t> lastPress;
	std::atomic<std::uint64_t> pressForeground;
	std::atomic<std::uint32_t> lastClick;
	std::atomic<std::uint64_t> clickPoint;
};

static_assert(std::atomic<std::uint32_t>::is_always_lock_free && std::atomic<std::uint64_t>::is_always_lock_free);

SharedState& state() {
	static SharedState* shared = [] {
		auto* mapping = CreateFileMappingW(
		    INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SharedState), L"Local\\RiceportKeyState"
		);
		void* view = mapping == nullptr ? nullptr : MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedState));
		if (view != nullptr) return static_cast<SharedState*>(view);
		static SharedState local {};
		return &local;
	}();
	return *shared;
}

bool isDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

bool isExtendedKey(uint8_t vk) {
	switch (vk) {
	case VK_INSERT:
	case VK_DELETE:
	case VK_HOME:
	case VK_END:
	case VK_PRIOR:
	case VK_NEXT:
	case VK_LEFT:
	case VK_RIGHT:
	case VK_UP:
	case VK_DOWN:
	case VK_LWIN:
	case VK_RWIN:
	case VK_APPS:
	case VK_RCONTROL:
	case VK_RMENU:
	case VK_DIVIDE:
	case VK_SNAPSHOT: return true;
	default: return vk >= VK_BROWSER_BACK && vk <= VK_LAUNCH_APP2;
	}
}

INPUT keyInput(uint8_t vk, bool up, WORD scan = 0, bool extended = false) {
	INPUT input {};
	input.type = INPUT_KEYBOARD;
	input.ki.wVk = vk;
	input.ki.wScan = scan;
	input.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | (extended ? KEYEVENTF_EXTENDEDKEY : 0);
	input.ki.dwExtraInfo = INJECTION_MARKER;
	return input;
}

INPUT chordInput(uint8_t vk, bool up) {
	auto scan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
	return keyInput(vk, up, scan, isExtendedKey(vk));
}

} // namespace

bool sendKey(uint8_t vk) {
	auto scan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
	auto extended = isExtendedKey(vk);

	std::array<INPUT, 2> inputs {
	    keyInput(vk, false, scan, extended),
	    keyInput(vk, true, scan, extended),
	};

	return SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT)) == inputs.size();
}

bool sendChord(uint8_t mods, uint8_t vk, int times) {
	struct Group {
		uint8_t bit;
		uint8_t left;
		uint8_t right;
	};

	static constexpr std::array<Group, 4> groups {{
	    {.bit = ModCtrl, .left = VK_LCONTROL, .right = VK_RCONTROL},
	    {.bit = ModAlt, .left = VK_LMENU, .right = VK_RMENU},
	    {.bit = ModShift, .left = VK_LSHIFT, .right = VK_RSHIFT},
	    {.bit = ModSuper, .left = VK_LWIN, .right = VK_RWIN},
	}};

	std::vector<INPUT> lift;
	std::vector<INPUT> press;
	std::vector<INPUT> restore;
	auto masked = false;

	for (const auto& group: groups) {
		if ((mods & group.bit) != 0) {
			if (!isDown(group.left) && !isDown(group.right)) {
				press.push_back(chordInput(group.left, false));
			}

			continue;
		}

		for (auto key: {group.left, group.right}) {
			if (!isDown(key)) continue;
			lift.push_back(chordInput(key, true));
			restore.push_back(chordInput(key, false));
			masked = masked || group.bit == ModSuper || group.bit == ModAlt;
		}
	}

	std::vector<INPUT> inputs;
	auto mask = [&inputs]() {
		inputs.push_back(keyInput(MASK_KEY, false));
		inputs.push_back(keyInput(MASK_KEY, true));
	};

	if (masked) mask();
	inputs.insert(inputs.end(), lift.begin(), lift.end());
	inputs.insert(inputs.end(), press.begin(), press.end());

	for (auto i = 0; i < times; i++) {
		inputs.push_back(chordInput(vk, false));
		inputs.push_back(chordInput(vk, true));
	}

	for (auto input = press.rbegin(); input != press.rend(); ++input) {
		input->ki.dwFlags |= KEYEVENTF_KEYUP;
		inputs.push_back(*input);
	}

	inputs.insert(inputs.end(), restore.begin(), restore.end());
	if (masked) mask();

	return SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT)) == inputs.size();
}

void noteSuperChord() { state().superChord.store(1); }
void clearSuperChord() { state().superChord.store(0); }
bool superChord() { return state().superChord.load() != 0; }

void notePress(DWORD eventTime) {
	auto foreground = reinterpret_cast<std::uintptr_t>(GetForegroundWindow()); // NOLINT
	state().pressForeground.store(foreground, std::memory_order_relaxed);
	state().lastPress.store(eventTime == 0 ? 1 : eventTime, std::memory_order_relaxed);
}

DWORD lastPressTime() { return state().lastPress.load(std::memory_order_relaxed); }

void noteClick(POINT point, DWORD tick) {
	const auto packed = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(point.x)) << 32)
	                  | static_cast<std::uint32_t>(point.y);
	state().clickPoint.store(packed, std::memory_order_relaxed);
	state().lastClick.store(tick == 0 ? 1 : tick, std::memory_order_relaxed);
}

DWORD lastClickTime() { return state().lastClick.load(std::memory_order_relaxed); }

POINT lastClickPoint() {
	const auto packed = state().clickPoint.load(std::memory_order_relaxed);
	return {.x = static_cast<LONG>(static_cast<std::int32_t>(packed >> 32)),
	        .y = static_cast<LONG>(static_cast<std::int32_t>(packed & 0xffffffffU))};
}

void noteShortcut() {
	gShortcut.store(ticks());
	gShortcutShown.store(false);
}

void noteOrder() {
	if (gShortcutShown.load()) noteShortcut();
}

double sinceShortcutMs() {
	static const auto frequency = [] {
		LARGE_INTEGER value {};
		QueryPerformanceFrequency(&value);
		return static_cast<double>(value.QuadPart);
	}();
	return static_cast<double>(ticks() - gShortcut.load()) * 1000.0 / frequency;
}

void noteShown(const char* what) {
	if (gShortcutShown.exchange(true)) return;
	const auto ms = sinceShortcutMs();
	if (ms < SHORTCUT_LIMIT_MS) qCDebug(logLatency) << "Shown" << what << ms << "ms after its key";
}

HWND lastPressForeground() {
	return reinterpret_cast<HWND>(static_cast<std::uintptr_t>(state().pressForeground.load(std::memory_order_relaxed))); // NOLINT
}

} // namespace qs::windows::keys
