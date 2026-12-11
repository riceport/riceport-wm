#include "key_binds.hpp"
#include <array>
#include <atomic>
#include <memory>
#include <vector>

#include <qlogging.h>
#include <qloggingcategory.h>
#include <qobject.h>

#include "key_input.hpp"
#include "key_names.hpp"
#include "lua_config.hpp"
#include "mouse_hook.hpp"
#include "shell_bridge.hpp"
#include "window_tracker.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logKeyBinds, "riceport.wm.binds", QtInfoMsg);

constexpr auto WINDOW_CLASS = L"RiceportKeyBinds";
constexpr UINT HOOK_MESSAGE_BASE = WM_APP + 16;
constexpr UINT MOUSE_MESSAGE_PRESSED = WM_APP + 40;
constexpr UINT MOUSE_MESSAGE_RELEASED = WM_APP + 41;
constexpr int RELEASE_POLL_MS = 15;

bool isDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

struct MouseTrigger {
	uint8_t mods = 0;
	uint16_t input = 0;
	uint32_t id = 0;
};

struct MouseSnapshot {
	std::vector<MouseTrigger> triggers;
	uint32_t serial = 0;
};

std::atomic<std::shared_ptr<const MouseSnapshot>> gMouseSnapshot; // NOLINT
std::atomic<HWND> gMouseTarget = nullptr;                         // NOLINT
std::array<std::atomic<uint32_t>, 5> gSwallowedUp {};             // NOLINT

uint8_t heldModifiers() {
	uint8_t mods = 0;
	if (isDown(VK_CONTROL)) mods |= hotkeys::ModCtrl;
	if (isDown(VK_MENU)) mods |= hotkeys::ModAlt;
	if (isDown(VK_SHIFT)) mods |= hotkeys::ModShift;
	if (isDown(VK_LWIN) || isDown(VK_RWIN)) mods |= hotkeys::ModSuper;
	return mods;
}

uint16_t buttonInput(WPARAM message, const MSLLHOOKSTRUCT* info) {
	switch (message) {
	case WM_LBUTTONDOWN:
	case WM_LBUTTONUP: return hotkeys::MouseLeft;
	case WM_RBUTTONDOWN:
	case WM_RBUTTONUP: return hotkeys::MouseRight;
	case WM_MBUTTONDOWN:
	case WM_MBUTTONUP: return hotkeys::MouseMiddle;
	case WM_XBUTTONDOWN:
	case WM_XBUTTONUP: return HIWORD(info->mouseData) == XBUTTON1 ? hotkeys::MouseBack : hotkeys::MouseForward;
	default: return hotkeys::MouseNone;
	}
}

} // namespace

KeyBinds* KeyBinds::instance() {
	static auto* binds = new KeyBinds();
	return binds;
}

KeyBinds::KeyBinds() {
	WNDCLASSW wndClass {};
	wndClass.lpfnWndProc = &KeyBinds::windowProc;
	wndClass.hInstance = GetModuleHandleW(nullptr);
	wndClass.lpszClassName = WINDOW_CLASS;
	RegisterClassW(&wndClass);
	this->window = CreateWindowExW(0, WINDOW_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wndClass.hInstance, nullptr);
	if (this->window == nullptr) qCWarning(logKeyBinds) << "Could not create the bind message window";

	this->releaseTimer.setInterval(RELEASE_POLL_MS);
	QObject::connect(&this->releaseTimer, &QTimer::timeout, [this] { this->pollReleases(); });
	QObject::connect(WindowTracker::instance(), &WindowTracker::foregroundChanged, [this] { this->checkLayout(); });
}

KeyBinds::~KeyBinds() {
	this->unregisterAll();
	hotkeys::KeyboardHook::stop();
	if (this->window != nullptr) DestroyWindow(this->window);
}

void KeyBinds::load() {
	auto* lua = LuaConfig::instance();
	QList<BindSpec> specs;
	for (const auto& bind: lua->binds()) {
		if (bind.mouse) continue;
		BindSpec spec {
		    .keys = bind.keys,
		    .submap = bind.submap,
		    .function = bind.function,
		    .release = bind.release,
		    .repeat = bind.repeating,
		    .universal = bind.universal,
		};
		if (bind.dispatcher == QStringLiteral("hl.dsp.global") && !bind.argument.isEmpty()) spec.global = bind.argument;
		specs.append(spec);
	}

	this->unregisterAll();
	this->layout = hotkeys::activeKeyboardLayout();
	QStringList unbindable;
	const auto skipped = this->table.load(specs, lua->activeSubmap(), &unbindable);
	this->registerTriggers();
	qCInfo(logKeyBinds).nospace() << "Listening for " << this->table.binds().size() << " binds in submap \""
	                              << lua->activeSubmap() << "\" (" << skipped << " need keys Windows cannot bind)";
	if (!unbindable.isEmpty()) qCInfo(logKeyBinds).noquote() << "Unbindable:" << unbindable.join(QStringLiteral(", "));
}

bool KeyBinds::onMouseHook(WPARAM message, const MSLLHOOKSTRUCT* info) {
	if ((info->flags & LLMHF_INJECTED) != 0) return false;
	auto* target = gMouseTarget.load();
	auto snapshot = gMouseSnapshot.load(std::memory_order_acquire);
	if (target == nullptr || snapshot == nullptr) return false;

	const auto up = message == WM_LBUTTONUP || message == WM_RBUTTONUP || message == WM_MBUTTONUP || message == WM_XBUTTONUP;
	auto input = buttonInput(message, info);
	if (up) {
		auto& swallowed = gSwallowedUp.at(input - hotkeys::MouseLeft);
		const auto id = swallowed.exchange(0);
		if (id == 0) return false;
		PostMessageW(target, MOUSE_MESSAGE_RELEASED, id - 1, static_cast<LPARAM>(snapshot->serial));
		return true;
	}

	if (message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) {
		const auto delta = static_cast<short>(HIWORD(info->mouseData));
		if (message == WM_MOUSEWHEEL) input = delta > 0 ? hotkeys::WheelUp : hotkeys::WheelDown;
		else input = delta > 0 ? hotkeys::WheelRight : hotkeys::WheelLeft;
	}
	if (input == hotkeys::MouseNone) return false;

	const auto mods = heldModifiers();
	for (const auto& trigger: snapshot->triggers) {
		if (trigger.input != input || trigger.mods != mods) continue;
		if ((mods & hotkeys::ModSuper) != 0) keys::noteSuperChord();
		const auto serial = static_cast<LPARAM>(snapshot->serial);
		PostMessageW(target, MOUSE_MESSAGE_PRESSED, trigger.id, serial);
		if (input >= hotkeys::MouseLeft) gSwallowedUp.at(input - hotkeys::MouseLeft).store(trigger.id + 1);
		else PostMessageW(target, MOUSE_MESSAGE_RELEASED, trigger.id, serial);
		return true;
	}
	return false;
}

void KeyBinds::onMouse(bool pressed, quint32 trigger, quint32 serial) {
	if (serial != this->serial || trigger >= static_cast<quint32>(this->table.triggers().size())) return;
	this->fire(static_cast<qsizetype>(trigger), pressed ? BindPhase::Press : BindPhase::Release);
}

void KeyBinds::checkLayout() {
	if (!this->mOwning || hotkeys::activeKeyboardLayout() == this->layout) return;
	this->load();
}

void KeyBinds::unregisterAll() {
	this->releaseTimer.stop();
	auto& triggers = this->table.triggers();
	for (auto i = 0; i < triggers.size(); i++) {
		if (triggers.at(i).via == BindTrigger::Via::Hotkey) UnregisterHotKey(this->window, static_cast<int>(i + 1));
		if (triggers.at(i).down) {
			triggers[i].down = false;
			this->fire(i, BindPhase::Release);
		}
	}
	this->serial++;
	hotkeys::KeyboardHook::setSnapshot(nullptr);
	gMouseSnapshot.store(nullptr);
}

void KeyBinds::registerTriggers() {
	if (this->window == nullptr) {
		this->mOwning = false;
		return;
	}

	auto snapshot = std::make_shared<hotkeys::HookSnapshot>();
	snapshot->serial = this->serial;
	auto mouse = std::make_shared<MouseSnapshot>();
	mouse->serial = this->serial;
	auto& triggers = this->table.triggers();
	for (auto i = 0; i < triggers.size(); i++) {
		auto& trigger = triggers[i];
		const auto& combo = trigger.combo;
		if (trigger.mouse != 0) {
			trigger.via = BindTrigger::Via::Mouse;
			mouse->triggers.push_back({.mods = combo.mods, .input = trigger.mouse, .id = static_cast<uint32_t>(i)});
			continue;
		}
		const auto altTab = combo.vk == VK_TAB && (combo.mods == hotkeys::ModAlt || combo.mods == (hotkeys::ModAlt | hotkeys::ModShift));
		auto useHook = trigger.kind != hotkeys::HookTrigger::Combo || (combo.mods & hotkeys::ModSuper) != 0 || altTab
		               || combo.vk == VK_SNAPSHOT;
		if (!useHook) {
			const auto modifiers = hotkeys::hotkeyModifiers(combo.mods) | (trigger.repeat ? 0 : MOD_NOREPEAT);
			if (RegisterHotKey(this->window, static_cast<int>(i + 1), modifiers, combo.vk)) {
				trigger.via = BindTrigger::Via::Hotkey;
			} else {
				qCInfo(logKeyBinds) << "RegisterHotKey failed for" << this->table.binds().at(trigger.binds.first()).keys
				                    << "(error" << GetLastError() << "), using the keyboard hook";
				useHook = true;
			}
		}
		if (useHook) {
			trigger.via = BindTrigger::Via::Hook;
			snapshot->triggers.push_back({.kind = trigger.kind, .combo = combo, .id = static_cast<uint32_t>(i)});
		}
	}

	if (!snapshot->triggers.empty()) {
		hotkeys::KeyboardHook::setSnapshot(snapshot);
		if (!this->hookRunning) {
			this->hookRunning = hotkeys::KeyboardHook::start(this->window, HOOK_MESSAGE_BASE);
			if (this->hookRunning) qCInfo(logKeyBinds) << "Keyboard hook installed";
			else qCWarning(logKeyBinds) << "Could not install the keyboard hook (error" << GetLastError() << ")";
		}
	}
	gMouseTarget.store(this->window);
	gMouseSnapshot.store(mouse->triggers.empty() ? nullptr : mouse, std::memory_order_release);
	if (!mouse->triggers.empty() && !this->mouseAcquired) {
		MouseHook::instance()->acquire();
		this->mouseAcquired = true;
	} else if (mouse->triggers.empty() && this->mouseAcquired) {
		MouseHook::instance()->release();
		this->mouseAcquired = false;
	}

	this->mOwning = this->hookRunning || snapshot->triggers.empty();
}

LRESULT CALLBACK KeyBinds::windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	if (message == WM_HOTKEY) {
		KeyBinds::instance()->onHotkey(static_cast<int>(wParam));
		return 0;
	}
	if (message >= HOOK_MESSAGE_BASE && message < HOOK_MESSAGE_BASE + hotkeys::HookEventCount) {
		KeyBinds::instance()->onHook(
		    static_cast<hotkeys::HookEvent>(message - HOOK_MESSAGE_BASE),
		    static_cast<quint32>(wParam),
		    static_cast<quint32>(lParam)
		);
		return 0;
	}
	if (message == MOUSE_MESSAGE_PRESSED || message == MOUSE_MESSAGE_RELEASED) {
		KeyBinds::instance()->onMouse(message == MOUSE_MESSAGE_PRESSED, static_cast<quint32>(wParam), static_cast<quint32>(lParam));
		return 0;
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

void KeyBinds::onHotkey(int id) {
	const auto index = static_cast<qsizetype>(id) - 1;
	auto& triggers = this->table.triggers();
	if (index < 0 || index >= triggers.size() || triggers.at(index).via != BindTrigger::Via::Hotkey) return;
	keys::noteShortcut();
	if (triggers.at(index).down) {
		this->fire(index, BindPhase::Repeat);
		return;
	}
	triggers[index].down = true;
	this->fire(index, BindPhase::Press);
	if (!this->releaseTimer.isActive()) this->releaseTimer.start();
}

void KeyBinds::pollReleases() {
	auto anyDown = false;
	auto& triggers = this->table.triggers();
	for (auto i = 0; i < triggers.size(); i++) {
		auto& trigger = triggers[i];
		if (!trigger.down || trigger.via != BindTrigger::Via::Hotkey) continue;
		if (isDown(trigger.combo.vk)) {
			anyDown = true;
			continue;
		}
		trigger.down = false;
		this->fire(i, BindPhase::Release);
	}
	if (!anyDown) this->releaseTimer.stop();
}

void KeyBinds::onHook(hotkeys::HookEvent event, quint32 trigger, quint32 serial) {
	if (serial != this->serial || trigger >= static_cast<quint32>(this->table.triggers().size())) return;
	const auto index = static_cast<qsizetype>(trigger);
	switch (event) {
	case hotkeys::HookPressed: this->fire(index, BindPhase::Press); break;
	case hotkeys::HookRepeated: this->fire(index, BindPhase::Repeat); break;
	case hotkeys::HookReleased: this->fire(index, BindPhase::Release); break;
	case hotkeys::HookTapped: this->fire(index, BindPhase::Tap); break;
	default: break;
	}
}

void KeyBinds::fire(qsizetype trigger, BindPhase phase) {
	const auto actions = this->table.fire(trigger, phase);
	qCDebug(logKeyBinds) << "Trigger" << trigger << "phase" << static_cast<int>(phase) << "runs" << actions.size() << "actions"
	                     << keys::sinceShortcutMs() << "ms after its key";
	for (const auto& action: actions) {
		switch (action.kind) {
		case BindAction::GlobalPress:
		case BindAction::GlobalRelease:
			if (auto* bridge = ShellBridge::instance()) bridge->globalKey(action.global, action.kind == BindAction::GlobalPress);
			break;
		case BindAction::Invoke: LuaConfig::instance()->invoke(action.function); break;
		}
	}
}

} // namespace qs::windows
