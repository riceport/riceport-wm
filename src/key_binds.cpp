#include "key_binds.hpp"
#include <memory>

#include <qlogging.h>
#include <qloggingcategory.h>
#include <qobject.h>

#include "key_names.hpp"
#include "lua_config.hpp"
#include "shell_bridge.hpp"
#include "window_tracker.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logKeyBinds, "riceport.wm.binds", QtInfoMsg);

constexpr auto WINDOW_CLASS = L"RiceportKeyBinds";
constexpr UINT HOOK_MESSAGE_BASE = WM_APP + 16;
constexpr int RELEASE_POLL_MS = 15;

bool isDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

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
	const auto skipped = this->table.load(specs, lua->activeSubmap());
	this->registerTriggers();
	qCInfo(logKeyBinds).nospace() << "Listening for " << this->table.binds().size() << " binds in submap \""
	                              << lua->activeSubmap() << "\" (" << skipped << " need keys Windows cannot bind)";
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
}

void KeyBinds::registerTriggers() {
	if (this->window == nullptr) {
		this->mOwning = false;
		return;
	}

	auto snapshot = std::make_shared<hotkeys::HookSnapshot>();
	snapshot->serial = this->serial;
	auto& triggers = this->table.triggers();
	for (auto i = 0; i < triggers.size(); i++) {
		auto& trigger = triggers[i];
		const auto& combo = trigger.combo;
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
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

void KeyBinds::onHotkey(int id) {
	const auto index = static_cast<qsizetype>(id) - 1;
	auto& triggers = this->table.triggers();
	if (index < 0 || index >= triggers.size() || triggers.at(index).via != BindTrigger::Via::Hotkey) return;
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
