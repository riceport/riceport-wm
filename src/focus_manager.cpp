#include "focus_manager.hpp"

#include <qlogging.h>
#include <qloggingcategory.h>

#include "elevated_helper/client.hpp"
#include "hypr_model.hpp"
#include "key_input.hpp"
#include "scratchpad.hpp"
#include "tiling.hpp"
#include "desktop_slide.hpp"
#include "util.hpp"
#include "virtual_desktops.hpp"
#include "window_tracker.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logFocus, "riceport.wm.focus", QtInfoMsg);

constexpr ULONGLONG INTENT_MS = 2000;
constexpr ULONGLONG CLICK_MS = 1500;
constexpr ULONGLONG SYSTEM_UI_MS = 3000;
constexpr ULONGLONG MAPPED_MS = 2000;
constexpr ULONGLONG CORRECTION_WINDOW_MS = 3000;
constexpr int MAX_CORRECTIONS = 3;
constexpr int BUSY_RETRY_MS = 150;
constexpr ULONGLONG URGENT_REPEAT_MS = 1500;
constexpr auto PLACEHOLDER_CLASS = L"RiceportFocusPlaceholder";

HWND root(HWND hwnd) { return hwnd == nullptr ? nullptr : GetAncestor(hwnd, GA_ROOT); }

QByteArray hexAddress(HWND hwnd) {
	return QByteArray::number(static_cast<qulonglong>(reinterpret_cast<quintptr>(hwnd)), 16);
}

LRESULT CALLBACK placeholderProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

} // namespace

FocusManager* FocusManager::instance() {
	static auto* manager = new FocusManager(); // NOLINT
	return manager;
}

FocusManager::FocusManager() {
	this->busyTimer.setSingleShot(true);
	this->busyTimer.setInterval(BUSY_RETRY_MS);
	QObject::connect(&this->busyTimer, &QTimer::timeout, this, [this] { this->reapply(); });
}

FocusManager::~FocusManager() { setForegroundIntentObserver(nullptr); }

void FocusManager::start() {
	if (this->mRunning) return;
	this->mRunning = true;
	auto* tracker = WindowTracker::instance();

	for (auto* window: tracker->windows()) this->model.mapped(idOf(window), true);
	this->model.takeEffects();

	tracker->setFocusDriven(true);
	setForegroundIntentObserver(&FocusManager::onIntent);
	QObject::connect(tracker, &WindowTracker::windowAdded, this, &FocusManager::onAdded);
	QObject::connect(tracker, &WindowTracker::windowRemoved, this, &FocusManager::onRemoved);
	QObject::connect(tracker, &WindowTracker::foregroundSettled, this, &FocusManager::onForeground);
	QObject::connect(VirtualDesktops::instance(), &VirtualDesktops::currentChanged, this, &FocusManager::onWorkspaceShown);
	QObject::connect(Scratchpad::instance(), &Scratchpad::shownChanged, this, &FocusManager::onSpecialChanged);
	QObject::connect(DesktopSlide::instance(), &DesktopSlide::sliding, this, &FocusManager::onSliding, Qt::QueuedConnection);
	QObject::connect(Scratchpad::instance(), &Scratchpad::membershipChanged, this, [this] {
		for (auto* window: WindowTracker::instance()->windows()) this->workspaces.insert(window->hwnd(), this->workspaceOf(window));
	});

	if (auto* window = tracker->windowFor(root(GetForegroundWindow()))) {
		this->model.foregroundTaken(idOf(window));
		this->apply();
	}
	qCInfo(logFocus) << "Focus follows the focus model";
}

void FocusManager::onIntent(HWND hwnd) {
	auto* self = instance();
	self->intent = root(hwnd);
	self->intentAt = GetTickCount64();
}

FocusId FocusManager::idOf(const TrackedWindow* window) {
	return window == nullptr ? 0 : static_cast<FocusId>(reinterpret_cast<quintptr>(window->hwnd()));
}

TrackedWindow* FocusManager::windowOf(FocusId id) const {
	if (id == 0) return nullptr;
	auto* hwnd = reinterpret_cast<HWND>(static_cast<quintptr>(id)); // NOLINT(performance-no-int-to-ptr)
	if (this->dying != nullptr && this->dying->hwnd() == hwnd) return this->dying;
	return WindowTracker::instance()->windowFor(hwnd);
}

TrackedWindow* FocusManager::focused() const { return this->windowOf(this->model.focused()); }

int FocusManager::historyIndex(const TrackedWindow* window) const { return this->model.historyIndex(idOf(window)); }

QString FocusManager::workspaceOf(const TrackedWindow* window) const {
	if (window == this->dying) return this->workspaces.value(window->hwnd(), this->activeWorkspace());
	const auto workspace = [&]() {
		if (Scratchpad::holds(window)) return QStringLiteral("special:") + Scratchpad::instance()->nameOf(window);
		const auto desktop = window->desktop();
		return desktop >= 0 ? QString::number(desktop + 1) : this->activeWorkspace();
	}();
	this->workspaces.insert(window->hwnd(), workspace);
	return workspace;
}

FocusFacts FocusManager::facts(FocusId id) const {
	auto* window = this->windowOf(id);
	if (window == nullptr) return {};
	auto* tiling = TilingManager::active();
	const auto dying = window == this->dying;
	return {
	    .exists = true,
	    .mapped = !dying && !window->minimized() && IsWindowVisible(window->hwnd()) != FALSE,
	    .floating = tiling == nullptr || !tiling->isTiled(window),
	    .pinned = window->desktop() < 0 && !Scratchpad::holds(window),
	    .workspace = this->workspaceOf(window),
	};
}

QString FocusManager::activeWorkspace() const {
	const auto index = this->showing >= 0 ? this->showing : VirtualDesktops::instance()->currentIndex();
	return QString::number(index + 1);
}

QString FocusManager::activeSpecial() const {
	auto* scratchpad = Scratchpad::instance();
	return scratchpad->shown() ? QStringLiteral("special:") + scratchpad->activeName() : QString();
}

FocusId FocusManager::fullscreenOn(const QString& workspace) const {
	for (auto* window: WindowTracker::instance()->windows()) {
		if (window != this->dying && window->fullscreen() && this->workspaceOf(window) == workspace) return idOf(window);
	}
	return 0;
}

bool FocusManager::workspaceEmpty(const QString& workspace) const {
	for (auto* window: WindowTracker::instance()->windows()) {
		if (window == this->dying || window->minimized()) continue;
		if (this->workspaceOf(window) == workspace) return false;
	}
	return true;
}

TrackedWindow* FocusManager::windowUnderCursor() const {
	POINT cursor {};
	if (!GetCursorPos(&cursor)) return nullptr;
	auto* window = WindowTracker::instance()->windowFor(root(WindowFromPoint(cursor)));
	return window == this->dying ? nullptr : window;
}

FocusId FocusManager::historyCandidate(FocusId closing, const QString& workspace) const {
	const auto& history = this->model.history();
	for (auto i = history.size() - 1; i >= 0; --i) {
		const auto id = history[i];
		if (id == closing) continue;
		const auto facts = this->facts(id);
		if (facts.exists && facts.mapped && facts.workspace == workspace) return id;
	}
	return 0;
}

bool FocusManager::clickedOn(HWND hwnd) const {
	const auto at = keys::lastClickTime();
	if (at == 0 || GetTickCount() - at > CLICK_MS) return false;
	auto* clicked = root(WindowFromPoint(keys::lastClickPoint()));
	return clicked == hwnd || (clicked != nullptr && GetAncestor(clicked, GA_ROOTOWNER) == hwnd);
}

bool FocusManager::busy(HWND foreground) {
	if (foreground == nullptr || isOwnProcessWindow(foreground)) return false;
	GUITHREADINFO gui {.cbSize = sizeof(GUITHREADINFO)};
	if (!GetGUIThreadInfo(GetWindowThreadProcessId(foreground, nullptr), &gui)) return false;
	constexpr DWORD modes = GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE | GUI_INMOVESIZE;
	return (gui.flags & modes) != 0;
}

void FocusManager::activationRequested(HWND hwnd) {
	if (!this->mRunning) return;
	auto* tracker = WindowTracker::instance();
	auto* window = tracker->windowFor(root(hwnd));
	if (window == nullptr) window = tracker->windowFor(GetAncestor(hwnd, GA_ROOTOWNER));
	if (window == nullptr) return;
	const auto now = GetTickCount64();
	if (window->hwnd() == this->intent && now - this->intentAt < INTENT_MS) return;
	if (window->hwnd() == this->applied && now - this->appliedAt < INTENT_MS) return;
	if (now - this->urgentAt.value(window->hwnd(), 0) < URGENT_REPEAT_MS) return;
	this->model.activationRequested(idOf(window));
	this->apply();
}

void FocusManager::focusCurrentOrLast() {
	this->model.focusCurrentOrLast();
	this->apply();
}

void FocusManager::focusUrgentOrLast() {
	auto* window = WindowTracker::instance()->windowFor(this->urgent);
	if (window != nullptr && window != this->focused()) {
		this->model.switchToWindow(idOf(window));
		this->apply();
		return;
	}
	this->focusCurrentOrLast();
}

void FocusManager::onAdded(TrackedWindow* window) {
	this->workspaces.insert(window->hwnd(), this->workspaceOf(window));
	if (window->preexisting()) {
		this->model.mapped(idOf(window), true);
		this->model.takeEffects();
		return;
	}
	this->mappedAt.insert(window->hwnd(), GetTickCount64());
	QTimer::singleShot(0, this, [this, window = QPointer<TrackedWindow>(window)] {
		if (window != nullptr && WindowTracker::instance()->windowFor(window->hwnd()) == window) this->addNow(window);
	});
}

void FocusManager::addNow(TrackedWindow* window) {
	qCDebug(logFocus) << "Opened" << window->hwnd() << window->appId() << "on" << this->workspaceOf(window);
	this->model.mapped(idOf(window));
	this->apply();
}

void FocusManager::onRemoved(TrackedWindow* window) {
	this->mappedAt.remove(window->hwnd());
	this->urgentAt.remove(window->hwnd());
	if (this->urgent == window->hwnd()) this->urgent = nullptr;
	this->dying = window;
	const auto id = idOf(window);
	const auto candidate = this->historyCandidate(id, this->workspaceOf(window));
	const auto under = idOf(this->windowUnderCursor());
	qCDebug(logFocus) << "Closed" << window->hwnd() << "from" << this->workspaceOf(window) << "candidate"
	                  << reinterpret_cast<HWND>(candidate) << "under cursor" << reinterpret_cast<HWND>(under); // NOLINT
	this->model.unmapped(id, under, candidate);
	this->dying = nullptr;
	this->workspaces.remove(window->hwnd());
	this->apply();
}

void FocusManager::onSliding(qsizetype to) {
	if (to < 0 || to == VirtualDesktops::instance()->currentIndex()) {
		this->showing = -1;
		return;
	}
	this->showing = to;
	qCDebug(logFocus) << "Slide towards workspace" << to + 1;
	this->model.workspaceShown(this->activeWorkspace(), 0);
	this->apply(false);
}

void FocusManager::onWorkspaceShown() {
	const auto current = VirtualDesktops::instance()->currentIndex();
	if (this->showing == current) {
		this->showing = -1;
		qCDebug(logFocus) << "Workspace" << current + 1 << "shown after its slide";
		if (auto* window = this->focused()) this->applyFocus(window, false);
		else if (this->model.focusedLayer() == 0) this->applyClear();
		return;
	}
	this->showing = -1;
	qCDebug(logFocus) << "Workspace" << current + 1 << "shown";
	this->model.workspaceShown(this->activeWorkspace(), idOf(this->windowUnderCursor()));
	this->apply();
}

void FocusManager::onSpecialChanged() {
	this->model.specialToggled(Scratchpad::instance()->shown(), idOf(this->windowUnderCursor()));
	this->apply();
}

void FocusManager::onForeground(HWND hwnd) {
	auto* top = root(hwnd);
	if (top == nullptr || top == this->mPlaceholder) return;
	auto* tracker = WindowTracker::instance();
	auto* window = tracker->windowFor(top);
	const auto now = GetTickCount64();
	if (window == nullptr) {
		if (!isOwnProcessWindow(top)) this->systemUiAt = now;
		return;
	}

	const auto id = idOf(window);
	if (id == this->model.focused()) {
		if (tracker->activeWindow() != window) tracker->setActiveWindow(window);
		return;
	}

	if (this->intent == top && now - this->intentAt < INTENT_MS) {
		qCDebug(logFocus) << "Foreground" << top << "was asked for by Riceport";
		this->intent = nullptr;
		this->model.foregroundTaken(id);
		this->apply();
		return;
	}
	if (this->applied == top && now - this->appliedAt < INTENT_MS) {
		qCDebug(logFocus) << "Late foreground for" << top << "after focus moved on";
		this->reapply();
		return;
	}
	const auto unfocused = this->model.focused() == 0 && this->model.focusedLayer() == 0;
	const auto onActive = this->facts(id).workspace == this->activeWorkspace();
	if (this->clickedOn(top) || now - this->systemUiAt < SYSTEM_UI_MS || (unfocused && onActive)) {
		qCDebug(logFocus) << "Foreground" << top << "chosen by the user";
		this->model.foregroundTaken(id);
		this->apply();
		return;
	}
	if (now - this->mappedAt.value(top, 0) < MAPPED_MS) {
		qCDebug(logFocus) << "Foreground" << top << "is a new window the model did not focus";
		this->reapply();
		return;
	}

	if (now - this->urgentAt.value(top, 0) < URGENT_REPEAT_MS) {
		this->reapply();
		return;
	}
	qCDebug(logFocus) << "Foreground moved to" << top << "on its own; treating it as an activation request";
	this->model.activationRequested(id);
	this->apply();
	if (this->model.focused() != id) this->reapply();
}

void FocusManager::reapply() {
	auto* foreground = GetForegroundWindow();
	if (busy(foreground)) {
		this->busyTimer.start();
		return;
	}

	const auto now = GetTickCount64();
	if (now - this->correctionsSince > CORRECTION_WINDOW_MS) {
		this->corrections = 0;
		this->correctionsSince = now;
	}
	if (++this->corrections > MAX_CORRECTIONS) {
		if (auto* window = WindowTracker::instance()->windowFor(root(foreground))) {
			qCInfo(logFocus) << "Giving focus to" << window->appId() << "after it kept taking it back";
			this->model.foregroundTaken(idOf(window));
			this->apply();
		}
		return;
	}

	if (auto* window = this->focused()) this->applyFocus(window, false);
	else if (this->model.focusedLayer() == 0) this->applyClear();
}

void FocusManager::apply(bool toWindows) {
	const auto effects = this->model.takeEffects();
	if (effects.isEmpty()) return;
	for (const auto& effect: effects) {
		qCDebug(logFocus) << "Effect" << static_cast<int>(effect.kind) << reinterpret_cast<HWND>(effect.window) << effect.workspace; // NOLINT
	}

	auto* tracker = WindowTracker::instance();
	QSet<FocusId> raised;
	TrackedWindow* target = nullptr;
	auto focusChanged = false;
	auto cleared = false;

	for (const auto& effect: effects) {
		auto* window = this->windowOf(effect.window);
		switch (effect.kind) {
		case FocusEffect::Kind::Focus:
			target = window;
			focusChanged = true;
			cleared = false;
			break;
		case FocusEffect::Kind::Clear:
			target = nullptr;
			focusChanged = true;
			cleared = true;
			break;
		case FocusEffect::Kind::Raise:
			raised.insert(effect.window);
			if (window != nullptr) {
				elevated::setWindowPos(
				    window->hwnd(), HWND_TOP, 0, 0, 0, 0,
				    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
				);
			}
			break;
		case FocusEffect::Kind::WarpCursor:
			if (RECT rect {}; window != nullptr && GetWindowRect(window->hwnd(), &rect) != FALSE) {
				SetCursorPos((rect.left + rect.right) / 2, (rect.top + rect.bottom) / 2);
			}
			break;
		case FocusEffect::Kind::SwitchWorkspace: {
			bool numeric = false;
			const auto index = effect.workspace.toLongLong(&numeric);
			if (numeric) VirtualDesktops::instance()->switchToAsync(index - 1);
			break;
		}
		case FocusEffect::Kind::CloseSpecial:
			if (Scratchpad::instance()->shown()) Scratchpad::instance()->toggle();
			break;
		case FocusEffect::Kind::Urgent:
			if (window != nullptr) {
				this->urgent = window->hwnd();
				this->urgentAt.insert(window->hwnd(), GetTickCount64());
				if (auto* model = HyprModel::current()) model->publishEvent("urgent", hexAddress(window->hwnd()));
			}
			break;
		case FocusEffect::Kind::FocusLayer:
		case FocusEffect::Kind::ExitFullscreen:
		case FocusEffect::Kind::TakeFullscreen: break;
		}
	}

	if (!focusChanged) return;
	tracker->setActiveWindow(target);
	if (!toWindows) return;
	if (target != nullptr) this->applyFocus(target, raised.contains(idOf(target)));
	else if (cleared) this->applyClear();
}

void FocusManager::applyFocus(TrackedWindow* window, bool raise) {
	auto* hwnd = window->hwnd();
	auto* foreground = root(GetForegroundWindow());
	if (foreground == hwnd || (foreground != nullptr && GetAncestor(foreground, GA_ROOTOWNER) == hwnd)) return;
	if (busy(GetForegroundWindow())) {
		this->busyTimer.start();
		return;
	}

	auto* anchor = raise ? nullptr : GetWindow(hwnd, GW_HWNDPREV);
	if (anchor != nullptr && (GetWindowLongPtrW(anchor, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) anchor = nullptr;
	auto* target = GetLastActivePopup(hwnd);
	if (target == nullptr || IsWindowVisible(target) == FALSE) target = hwnd;

	this->applied = hwnd;
	this->appliedAt = GetTickCount64();
	if (!forceForegroundWindow(target)) {
		qCDebug(logFocus) << "Windows refused the foreground for" << hwnd;
		return;
	}
	if (anchor != nullptr && IsWindow(anchor) != FALSE) {
		SetWindowPos(hwnd, anchor, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
	}
}

void FocusManager::createPlaceholder() {
	if (this->mPlaceholder != nullptr && IsWindow(this->mPlaceholder) != FALSE) return;
	auto* instance = GetModuleHandleW(nullptr);
	WNDCLASSEXW cls {.cbSize = sizeof(WNDCLASSEXW)};
	cls.lpfnWndProc = placeholderProc;
	cls.hInstance = instance;
	cls.lpszClassName = PLACEHOLDER_CLASS;
	RegisterClassExW(&cls);
	auto* owner = CreateWindowExW(WS_EX_TOOLWINDOW, PLACEHOLDER_CLASS, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
	this->mPlaceholder = CreateWindowExW(
	    WS_EX_LAYERED | WS_EX_TRANSPARENT, PLACEHOLDER_CLASS, L"", WS_POPUP, 0, 0, 1, 1, owner, nullptr, instance, nullptr
	);
	if (this->mPlaceholder == nullptr) return;
	SetLayeredWindowAttributes(this->mPlaceholder, 0, 0, LWA_ALPHA);
	ShowWindow(this->mPlaceholder, SW_SHOWNOACTIVATE);
	VirtualDesktops::instance()->pinWindow(this->mPlaceholder, true);
}

void FocusManager::applyClear() {
	this->createPlaceholder();
	if (this->mPlaceholder == nullptr) return;
	auto* foreground = GetForegroundWindow();
	if (foreground == this->mPlaceholder || isOwnProcessWindow(foreground)) return;
	this->applied = this->mPlaceholder;
	this->appliedAt = GetTickCount64();
	forceForegroundWindow(this->mPlaceholder);
}

} // namespace qs::windows
