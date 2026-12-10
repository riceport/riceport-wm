#include "focus_shadow.hpp"

#include "super_drag.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>

#include <dwmapi.h>
#include <qcursor.h>
#include <qdatetime.h>
#include <qdir.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qpointer.h>

#include "desktop_slide.hpp"
#include "hypr_model.hpp"
#include "key_input.hpp"
#include "scratchpad.hpp"
#include "tiling.hpp"
#include "util.hpp"
#include "virtual_desktops.hpp"
#include "window_tracker.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logShadow, "riceport.wm.focus.shadow", QtInfoMsg);

constexpr int SETTLE_MS = 600;
constexpr DWORD CLICK_MS = 1500;
constexpr DWORD KEY_MS = 1000;
constexpr ULONGLONG REQUEST_MS = 2000;
constexpr int ELEVATED_MISS_TICKS = 60;
constexpr ULONGLONG ACTIVATION_REPEAT_MS = 1500;
constexpr qsizetype TITLE_CHARS = 40;
constexpr int WORKSPACE_POLL_MS = 30;
constexpr int WORKSPACE_MAX_WAITS = 60;
constexpr int WORKSPACE_VERIFY_MS = 150;
constexpr ULONGLONG SELF_MINIMIZE_MS = 2000;
constexpr UINT SELF_RESTORE_TIMEOUT_MS = 300;
constexpr auto PLACEHOLDER_CLASS = L"RiceportFocusPlaceholder";

std::atomic<FocusShadow*> gPointerTarget = nullptr; // NOLINT
std::atomic<std::uint64_t> gPointer = 0;          // NOLINT
std::atomic<bool> gPointerPending = false;        // NOLINT

bool buttonsDown() {
	return (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 || (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0
	    || (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
}

bool isDesktop(HWND hwnd) {
	wchar_t name[32] {};
	if (GetClassNameW(hwnd, name, 32) == 0) return false;
	return wcscmp(name, L"Progman") == 0 || wcscmp(name, L"WorkerW") == 0 || hwnd == GetShellWindow();
}

bool cloaked(HWND hwnd) {
	DWORD value = 0;
	return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &value, sizeof(value))) && value != 0;
}

bool ownWindow(HWND hwnd) {
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	return pid == GetCurrentProcessId();
}

LRESULT CALLBACK placeholderProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

HWND root(HWND hwnd) { return hwnd == nullptr ? nullptr : GetAncestor(hwnd, GA_ROOT); }

HWND toHwnd(FocusId id) { return reinterpret_cast<HWND>(static_cast<quintptr>(id)); } // NOLINT(performance-no-int-to-ptr)
FocusId toId(HWND hwnd) { return static_cast<FocusId>(reinterpret_cast<quintptr>(hwnd)); }

QString className(HWND hwnd) {
	wchar_t name[128] {};
	GetClassNameW(hwnd, name, static_cast<int>(std::size(name)));
	return QString::fromWCharArray(name);
}

QString effectText(const FocusEffect& effect, const std::function<QString(HWND)>& label) {
	const auto window = toHwnd(effect.window);
	switch (effect.kind) {
	case FocusEffect::Kind::Focus: return QStringLiteral("enfocar ") + label(window);
	case FocusEffect::Kind::FocusLayer: return QStringLiteral("enfocar capa ") + label(window);
	case FocusEffect::Kind::Clear: return QStringLiteral("dejar sin foco");
	case FocusEffect::Kind::Raise: return QStringLiteral("subir ") + label(window);
	case FocusEffect::Kind::WarpCursor: return QStringLiteral("mover el cursor a ") + label(window);
	case FocusEffect::Kind::SwitchWorkspace:
		return QStringLiteral("!! CAMBIARÍA AL ESCRITORIO ") + effect.workspace + QStringLiteral(" por ") + label(window);
	case FocusEffect::Kind::CloseSpecial: return QStringLiteral("!! CERRARÍA EL ESPECIAL ") + effect.workspace;
	case FocusEffect::Kind::ExitFullscreen: return QStringLiteral("quitar pantalla completa a ") + label(window);
	case FocusEffect::Kind::TakeFullscreen: return QStringLiteral("pasar pantalla completa a ") + label(window);
	case FocusEffect::Kind::Urgent: return QStringLiteral("marcar urgente ") + label(window);
	}
	return {};
}

} // namespace

FocusShadow* FocusShadow::instance() {
	static auto* shadow = new FocusShadow(); // NOLINT
	return shadow;
}

FocusShadow::FocusShadow() {
	this->settleTimer.setSingleShot(true);
	this->settleTimer.setInterval(SETTLE_MS);
	QObject::connect(&this->settleTimer, &QTimer::timeout, this, &FocusShadow::settle);
	this->workspaceTimer.setSingleShot(true);
	this->workspaceTimer.setInterval(WORKSPACE_POLL_MS);
	QObject::connect(&this->workspaceTimer, &QTimer::timeout, this, &FocusShadow::waitForWorkspace);
	this->elevatedPointerTimer.setInterval(16);
	QObject::connect(&this->elevatedPointerTimer, &QTimer::timeout, this, [this] {
		POINT point {};
		auto* foreground = root(GetForegroundWindow());
		if (foreground != this->elevatedForeground && (foreground == nullptr || !isMoreElevated(foreground))) {
			if (++this->elevatedMisses < ELEVATED_MISS_TICKS) return;
			this->elevatedForeground = nullptr;
			this->elevatedPointerTimer.stop();
			return;
		}
		this->elevatedMisses = 0;
		this->elevatedForeground = foreground;
		if (!GetCursorPos(&point) || (point.x == this->elevatedPointer.x && point.y == this->elevatedPointer.y)) return;
		this->elevatedPointer = point;
		FocusShadow::notePointer(point);
	});
}

void FocusShadow::watchElevatedPointer(HWND foreground) {
	if (foreground == nullptr || !isMoreElevated(foreground)) {
		this->elevatedForeground = nullptr;
		this->elevatedPointerTimer.stop();
		return;
	}
	this->elevatedForeground = foreground;
	this->elevatedMisses = 0;
	GetCursorPos(&this->elevatedPointer);
	if (!this->elevatedPointerTimer.isActive()) this->elevatedPointerTimer.start();
}

void FocusShadow::start() {
	if (this->mRunning || qEnvironmentVariable("RICEPORT_FOCUS_SHADOW") == QStringLiteral("0")) return;
	this->mRunning = true;
	gPointerTarget.store(this);
	this->mDriveWorkspace = qEnvironmentVariable("RICEPORT_FOCUS_WORKSPACE") != QStringLiteral("0");

	const auto base = qEnvironmentVariable("LOCALAPPDATA") + QStringLiteral("/Riceport/logs");
	QDir().mkpath(base);
	this->file.setFileName(
	    base + QStringLiteral("/foco-sombra-") + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"))
	    + QStringLiteral(".log")
	);
	if (!this->file.open(QIODevice::WriteOnly | QIODevice::Text)) {
		qCWarning(logShadow) << "Cannot write" << this->file.fileName();
	}

	auto* tracker = WindowTracker::instance();
	for (auto* window: tracker->windows()) {
		this->model.mapped(toId(window->hwnd()), true);
		this->watchMinimize(window);
	}
	this->model.takeEffects();
	if (auto* window = tracker->windowFor(root(GetForegroundWindow()))) {
		this->model.foregroundTaken(toId(window->hwnd()));
		this->model.takeEffects();
	}

	QObject::connect(tracker, &WindowTracker::windowAdded, this, &FocusShadow::onAdded);
	QObject::connect(tracker, &WindowTracker::windowRemoved, this, &FocusShadow::onRemoved);
	QObject::connect(tracker, &WindowTracker::foregroundChanged, this, [this](HWND hwnd, quint32) {
		this->watchElevatedPointer(root(hwnd));
		this->onForeground(hwnd);
	});
	QObject::connect(VirtualDesktops::instance(), &VirtualDesktops::currentChanged, this, &FocusShadow::onWorkspaceShown);
	QObject::connect(Scratchpad::instance(), &Scratchpad::shownChanged, this, &FocusShadow::onSpecialChanged);

	this->write(
	    QStringLiteral("Modo sombra del foco: solo observa. Escritorio %1, %2 ventanas, foco del modelo: %3")
	        .arg(this->activeWorkspace())
	        .arg(tracker->windows().size())
	        .arg(this->label(toHwnd(this->model.focused())))
	);
	qCInfo(logShadow) << "Focus shadow writing to" << this->file.fileName();
}

void FocusShadow::setOptions(const FocusOptions& options) { this->model.setOptions(options); }

void FocusShadow::write(const QString& line) {
	if (!this->file.isOpen()) return;
	const auto text = QTime::currentTime().toString(QStringLiteral("HH:mm:ss.zzz")) + QStringLiteral("  ") + line
	                + QLatin1Char('\n');
	this->file.write(text.toUtf8());
	this->file.flush();
}

QString FocusShadow::label(HWND hwnd) const {
	if (hwnd == nullptr) return QStringLiteral("(nada)");
	if (auto* window = WindowTracker::instance()->windowFor(hwnd)) {
		auto title = window->title();
		if (title.size() > TITLE_CHARS) title = title.left(TITLE_CHARS) + QStringLiteral("…");
		const auto text = QStringLiteral("%1 «%2» [%3 esc %4]")
		                      .arg(window->appId(), title)
		                      .arg(reinterpret_cast<quintptr>(hwnd), 0, 16)
		                      .arg(this->workspaceOf(window));
		this->labels.insert(hwnd, text);
		return text;
	}
	if (auto it = this->labels.constFind(hwnd); it != this->labels.cend()) return *it + QStringLiteral(" (cerrada)");
	return QStringLiteral("%1 [%2]").arg(className(hwnd)).arg(reinterpret_cast<quintptr>(hwnd), 0, 16);
}

QString FocusShadow::workspaceOf(const TrackedWindow* window) const {
	if (Scratchpad::holds(window)) return QStringLiteral("special:") + Scratchpad::instance()->nameOf(window);
	const auto desktop = window->desktop();
	return desktop >= 0 ? QString::number(desktop + 1) : this->activeWorkspace();
}

FocusFacts FocusShadow::liveFacts(const TrackedWindow* window) const {
	auto* tiling = TilingManager::active();
	auto* scratchpad = Scratchpad::instance();
	return {
	    .exists = true,
	    .mapped = IsIconic(window->hwnd()) == FALSE && IsWindowVisible(window->hwnd()) != FALSE,
	    .floating = tiling == nullptr || !tiling->isTiled(const_cast<TrackedWindow*>(window)), // NOLINT
	    .pinned = window->desktop() < 0 && !Scratchpad::holds(window),
	    .besideSpecial = scratchpad->shown() && MonitorFromWindow(window->hwnd(), MONITOR_DEFAULTTONEAREST) != scratchpad->monitor(),
	    .workspace = this->workspaceOf(window),
	};
}

FocusFacts FocusShadow::facts(FocusId id) const {
	if (id == 0) return {};
	const auto hwnd = toHwnd(id);
	if (hwnd == this->dying) return this->dyingFacts;
	auto* window = WindowTracker::instance()->windowFor(hwnd);
	return window == nullptr ? FocusFacts {} : this->liveFacts(window);
}

QString FocusShadow::activeWorkspace() const {
	return QString::number(VirtualDesktops::instance()->currentIndex() + 1);
}

QString FocusShadow::activeSpecial() const {
	auto* scratchpad = Scratchpad::instance();
	// On its way out it no longer counts, as in Hyprland.
	return scratchpad->announced() ? QStringLiteral("special:") + scratchpad->activeName() : QString();
}

FocusId FocusShadow::fullscreenOn(const QString& workspace) const {
	for (auto* window: WindowTracker::instance()->windows()) {
		if (window->hwnd() != this->dying && window->fullscreen() && this->workspaceOf(window) == workspace) {
			return toId(window->hwnd());
		}
	}
	return 0;
}

bool FocusShadow::workspaceEmpty(const QString& workspace) const {
	for (auto* window: WindowTracker::instance()->windows()) {
		if (window->hwnd() == this->dying || window->minimized()) continue;
		if (this->workspaceOf(window) == workspace) return false;
	}
	return true;
}

FocusId FocusShadow::underCursor() const {
	POINT cursor {};
	if (!GetCursorPos(&cursor)) return 0;
	auto* window = WindowTracker::instance()->windowFor(root(WindowFromPoint(cursor)));
	return window == nullptr || window->hwnd() == this->dying ? 0 : toId(window->hwnd());
}

FocusId FocusShadow::historyCandidate(FocusId closing, const QString& workspace) const {
	const auto& history = this->model.history();
	for (auto i = history.size() - 1; i >= 0; --i) {
		const auto id = history[i];
		if (id == closing) continue;
		const auto facts = this->facts(id);
		if (facts.exists && facts.mapped && facts.workspace == workspace) return id;
	}
	return 0;
}

bool FocusShadow::clickedOn(HWND hwnd) const {
	const auto at = keys::lastClickTime();
	if (at == 0 || GetTickCount() - at > CLICK_MS) return false;
	auto* clicked = root(WindowFromPoint(keys::lastClickPoint()));
	return clicked == hwnd || (clicked != nullptr && GetAncestor(clicked, GA_ROOTOWNER) == hwnd);
}

QList<FocusEffect> FocusShadow::report(const QString& cause) {
	const auto effects = this->model.takeEffects();
	QStringList parts;
	for (const auto& effect: effects) parts.append(effectText(effect, [this](HWND hwnd) { return this->label(hwnd); }));
	this->write(cause + QStringLiteral(" → modelo: ") + (parts.isEmpty() ? QStringLiteral("nada") : parts.join(QStringLiteral("; "))));
	this->settleTimer.start();
	return effects;
}

void FocusShadow::applyDispatch(const QList<FocusEffect>& effects, const QString& tag) {
	auto* tracker = WindowTracker::instance();
	for (const auto& effect: effects) {
		auto* window = tracker->windowFor(toHwnd(effect.window));
		switch (effect.kind) {
		case FocusEffect::Kind::SwitchWorkspace:
			if (window != nullptr && window->desktop() >= 0) {
				this->write(tag + QStringLiteral("cambia al escritorio ") + effect.workspace);
				tracker->activateAfterSwitch(window, window->desktop());
			}
			break;
		case FocusEffect::Kind::Focus:
			if (window != nullptr) {
				auto* popup = GetLastActivePopup(window->hwnd());
				if (popup == nullptr || IsWindowVisible(popup) == FALSE) popup = window->hwnd();
				const auto ok = forceForegroundWindow(popup);
				this->write(tag + QStringLiteral("teclado a ") + this->label(window->hwnd())
				            + (ok ? QString() : QStringLiteral(" — Windows lo rechazó")));
			}
			break;
		case FocusEffect::Kind::WarpCursor:
			if (RECT rect {}; window != nullptr && GetWindowRect(window->hwnd(), &rect) != FALSE) {
				SetCursorPos((rect.left + rect.right) / 2, (rect.top + rect.bottom) / 2);
			}
			break;
		default: break;
		}
	}
}

void FocusShadow::focusCurrentOrLast() {
	if (!this->mRunning) return;
	this->model.focusCurrentOrLast();
	this->applyDispatch(this->report(QStringLiteral("Atajo: ventana anterior")), QStringLiteral("   Atajo: "));
}

void FocusShadow::focusUrgentOrLast() {
	if (!this->mRunning) return;
	auto* window = WindowTracker::instance()->windowFor(this->urgent);
	if (window == nullptr || toId(this->urgent) == this->model.focused()) {
		this->urgent = nullptr;
		this->focusCurrentOrLast();
		return;
	}
	this->model.switchToWindow(toId(this->urgent));
	this->urgent = nullptr;
	this->applyDispatch(this->report(QStringLiteral("Atajo: ventana urgente")), QStringLiteral("   Atajo: "));
}

void FocusShadow::onAdded(TrackedWindow* window) {
	const auto hwnd = window->hwnd();
	this->watchMinimize(window);
	if (window->preexisting()) {
		this->model.mapped(toId(hwnd), true);
		this->model.takeEffects();
		return;
	}
	QTimer::singleShot(0, this, [this, hwnd] {
		if (WindowTracker::instance()->windowFor(hwnd) == nullptr) return;
		this->model.mapped(toId(hwnd));
		this->report(QStringLiteral("Abierta ") + this->label(hwnd));
		if (!this->mDriveWorkspace || this->model.focused() != toId(hwnd)) return;
		this->closedAt = GetTickCount64();
		this->applyFocus(QStringLiteral("Paso 2 (abrir): "), false);
		QTimer::singleShot(WORKSPACE_VERIFY_MS, this, [this] { this->applyFocus(QStringLiteral("Paso 2 (abrir, comprobación): "), true); });
	});
}

void FocusShadow::rememberTiling() {
	auto* tiling = TilingManager::active();
	for (auto* window: WindowTracker::instance()->windows()) {
		this->tiled.insert(window->hwnd(), tiling != nullptr && tiling->isTiled(window));
	}
}

FocusId FocusShadow::closeCandidate(HWND closing, const QRect& rect) const {
	const auto workspace = this->dyingFacts.workspace;
	if (!this->tiled.value(closing, false)) return this->historyCandidate(toId(closing), workspace);

	const auto middle = rect.center();
	FocusId best = 0;
	qint64 bestDistance = std::numeric_limits<qint64>::max();
	for (auto* window: WindowTracker::instance()->windows()) {
		auto* hwnd = window->hwnd();
		if (hwnd == closing || !this->tiled.value(hwnd, false)) continue;
		const auto facts = this->liveFacts(window);
		if (!facts.mapped || facts.workspace != workspace) continue;
		const auto box = window->rect();
		const auto dx = std::max({box.left() - middle.x(), 0, middle.x() - box.right()});
		const auto dy = std::max({box.top() - middle.y(), 0, middle.y() - box.bottom()});
		const auto distance = static_cast<qint64>(dx) * dx + static_cast<qint64>(dy) * dy;
		if (distance < bestDistance) {
			bestDistance = distance;
			best = toId(hwnd);
		}
	}
	return best != 0 ? best : this->historyCandidate(toId(closing), workspace);
}

void FocusShadow::onRemoved(TrackedWindow* window) {
	const auto hwnd = window->hwnd();
	this->selfMinimized.remove(hwnd);
	this->lostWhileFullscreen.remove(hwnd);
	if (this->lastForegroundTop == hwnd) this->lastForegroundTop = nullptr;
	this->dyingFacts = this->liveFacts(window);
	this->dyingFacts.mapped = false;
	this->dyingFacts.floating = !this->tiled.value(hwnd, false);
	const auto text = this->label(hwnd);
	const auto rect = window->rect();
	this->dying = hwnd;
	const auto id = toId(hwnd);
	const auto wasFocused = this->model.focused() == id;
	const auto candidate = this->closeCandidate(hwnd, rect);
	auto under = this->underCursor();
	// Hyprland recalculates the layout before it looks under the cursor, so a pointer over a closing tile
	// lands on the tile that takes its place; here the other tiles have not moved yet.
	if ((under == 0 || under == id) && this->tiled.value(hwnd, false) && rect.contains(QCursor::pos())) under = candidate;
	this->model.unmapped(id, under, candidate);
	this->dying = nullptr;
	this->dyingFacts = {};
	this->activatedAt.remove(hwnd);
	this->tiled.remove(hwnd);
	this->report(QStringLiteral("Cerrada ") + text);
	this->labels.remove(hwnd);
	if (!wasFocused || !this->mDriveWorkspace) return;
	this->closedAt = GetTickCount64();
	QTimer::singleShot(0, this, [this] { this->applyFocus(QStringLiteral("Paso 2 (cerrar): "), false); });
	QTimer::singleShot(WORKSPACE_VERIFY_MS, this, [this] { this->applyFocus(QStringLiteral("Paso 2 (cerrar, comprobación): "), true); });
}

void FocusShadow::applyFocus(const QString& tag, bool retry) {
	if (retry) {
		const auto press = keys::lastPressTime();
		const auto click = keys::lastClickTime();
		const auto since = static_cast<DWORD>(GetTickCount64() - this->closedAt);
		if ((press != 0 && GetTickCount() - press < since) || (click != 0 && GetTickCount() - click < since)) return;
	}
	auto* foreground = root(GetForegroundWindow());
	const auto target = toHwnd(this->model.focused());
	if (this->keyboardHeldByLayer(tag, foreground, target, retry)) return;
	if (target != nullptr) {
		if (foreground == target || (foreground != nullptr && GetAncestor(foreground, GA_ROOTOWNER) == target)) {
			if (!retry) this->write(tag + QStringLiteral("el teclado ya está en ") + this->label(target));
			return;
		}
		auto* popup = GetLastActivePopup(target);
		if (popup == nullptr || IsWindowVisible(popup) == FALSE) popup = target;
		const auto ok = forceForegroundWindow(popup);
		this->write(tag + QStringLiteral("teclado a ") + this->label(target) + QStringLiteral(" (estaba en ")
		            + this->label(foreground) + (ok ? QStringLiteral(")") : QStringLiteral(") — Windows lo rechazó")));
		return;
	}
	if (WindowTracker::instance()->windowFor(foreground) == nullptr) return;
	this->createPlaceholder();
	const auto ok = this->mPlaceholder != nullptr && forceForegroundWindow(this->mPlaceholder);
	this->write(tag + QStringLiteral("sin ventana que enfocar: teclado fuera de ") + this->label(foreground)
	            + (ok ? QString() : QStringLiteral(" — Windows lo rechazó")));
}

void FocusShadow::watchMinimize(TrackedWindow* window) {
	const auto hwnd = window->hwnd();
	QObject::connect(window, &TrackedWindow::minimizedChanged, this, [this, hwnd] {
		if (IsIconic(hwnd) == FALSE) {
			this->selfMinimized.remove(hwnd);
			return;
		}
		const auto lost = this->lostWhileFullscreen.take(hwnd);
		if (lost == 0 || GetTickCount64() - lost > SELF_MINIMIZE_MS) return;
		this->selfMinimized.insert(hwnd);
		this->write(this->label(hwnd) + QStringLiteral(" se minimizó sola al perder el teclado; vuelve al mostrar su escritorio"));
	});
}

HWND FocusShadow::selfMinimizedOn(qsizetype desktop) const {
	auto* tracker = WindowTracker::instance();
	for (auto* hwnd: this->selfMinimized) {
		auto* window = tracker->windowFor(hwnd);
		if (window != nullptr && window->desktop() == desktop && IsIconic(hwnd) != FALSE) return hwnd;
	}
	return nullptr;
}

void FocusShadow::onWorkspaceShown() {
	if (this->mDriveWorkspace && !Scratchpad::instance()->shown()) {
		if (auto* game = this->selfMinimizedOn(VirtualDesktops::instance()->currentIndex())) {
			DWORD_PTR result = 0;
			SendMessageTimeoutW(game, WM_SYSCOMMAND, SC_RESTORE, 0, SMTO_ABORTIFHUNG, SELF_RESTORE_TIMEOUT_MS, &result);
			this->selfMinimized.remove(game);
			this->write(QStringLiteral("Restaurada ") + this->label(game) + QStringLiteral(" (se había minimizado sola)"));
		}
	}
	this->model.workspaceShown(this->activeWorkspace(), this->underCursor());
	if (this->movedDuringSlide && this->model.options().followMouse == 1 && this->slideHover != nullptr) {
		auto* window = WindowTracker::instance()->windowFor(this->slideHover);
		if (window != nullptr && this->workspaceOf(window) == this->activeWorkspace()) {
			this->model.pointerMoved({.hovered = toId(this->slideHover), .distance = 1e9, .timeMs = static_cast<qint64>(GetTickCount64())});
		}
	}
	this->slideHover = nullptr;
	this->movedDuringSlide = false;
	this->report(QStringLiteral("Escritorio ") + this->activeWorkspace() + QStringLiteral(" visible"));
	if (!this->mDriveWorkspace) return;
	if (WindowTracker::instance()->activationPending()) {
		this->write(QStringLiteral("Paso 1: el cambio es para activar una ventana concreta, no se toca"));
		return;
	}
	this->workspaceWaits = 0;
	this->workspaceTimer.start(0);
}

HWND FocusShadow::focusAfterSwitch(qsizetype desktop) const {
	const auto workspace = QString::number(desktop + 1);
	if (auto* game = this->selfMinimizedOn(desktop)) return game;
	if (this->slideHover != nullptr && this->model.options().followMouse == 1) {
		auto* window = WindowTracker::instance()->windowFor(this->slideHover);
		if (window != nullptr && window->desktop() == desktop) return this->slideHover;
	}
	const auto focused = this->model.focused();
	if (focused != 0) {
		const auto facts = this->facts(focused);
		if (facts.exists && facts.mapped && !facts.pinned && facts.workspace == workspace) return toHwnd(focused);
	}
	POINT cursor {};
	auto* hovered = GetCursorPos(&cursor) ? this->hoveredOn(cursor, desktop) : nullptr;
	return toHwnd(this->model.candidateFor(workspace, hovered == nullptr ? 0 : toId(hovered)));
}

void FocusShadow::waitForWorkspace() {
	auto* desktops = VirtualDesktops::instance();
	const auto current = desktops->currentIndex();
	const auto settled = desktops->nativeCurrentIndex() == current;
	if (!settled && ++this->workspaceWaits < WORKSPACE_MAX_WAITS) {
		this->workspaceTimer.start(WORKSPACE_POLL_MS);
		return;
	}
	this->applyWorkspaceFocus(false);
}

void FocusShadow::createPlaceholder() {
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

// Like a Hyprland focus grab: the focused window changes, but a shell layer holding the keyboard keeps it.
bool FocusShadow::keyboardHeldByLayer(const QString& tag, HWND foreground, HWND target, bool quiet) {
	if (foreground == nullptr || foreground == this->mPlaceholder || !isOwnProcessWindow(foreground)) return false;
	auto* tracker = WindowTracker::instance();
	if (tracker->windowFor(foreground) != nullptr || IsWindowVisible(foreground) == FALSE) return false;
	if ((GetWindowLongPtrW(foreground, GWL_EXSTYLE) & WS_EX_NOACTIVATE) != 0) return false;
	tracker->setActiveBehindLayer(target == nullptr ? nullptr : tracker->windowFor(target));
	if (!quiet) {
		this->write(tag + QStringLiteral("el teclado se queda en la capa ") + this->label(foreground)
		            + QStringLiteral("; enfocada para los dots: ") + this->label(target));
	}
	return true;
}

void FocusShadow::applyWorkspaceFocus(bool retry) {
	if (!DesktopSlide::instance()->busy()) this->slideHover = nullptr;
	const auto tag = retry ? QStringLiteral("Paso 1 (reintento): ") : QStringLiteral("Paso 1: ");
	if (Scratchpad::instance()->shown()) {
		this->write(tag + QStringLiteral("especial abierto, no se toca"));
		return;
	}
	if (retry) {
		const auto press = keys::lastPressTime();
		const auto click = keys::lastClickTime();
		const auto since = static_cast<DWORD>(GetTickCount64() - this->workspaceAppliedAt);
		if ((press != 0 && GetTickCount() - press < since) || (click != 0 && GetTickCount() - click < since)) {
			this->write(tag + QStringLiteral("el usuario ya hizo algo, no se corrige"));
			return;
		}
	}

	auto* foreground = root(GetForegroundWindow());
	const auto target = toHwnd(this->model.focused());
	auto* tracker = WindowTracker::instance();
	const auto targetFacts = this->facts(this->model.focused());
	const auto onActive = targetFacts.exists && targetFacts.mapped
	                   && (targetFacts.pinned || targetFacts.workspace == this->activeWorkspace());
	if (this->keyboardHeldByLayer(tag, foreground, onActive ? target : nullptr, false)) return;

	if (target != nullptr && onActive) {
		if (foreground == target || (foreground != nullptr && GetAncestor(foreground, GA_ROOTOWNER) == target)) {
			this->write(tag + QStringLiteral("el teclado ya está en ") + this->label(target));
			return;
		}
		// Giving the keyboard to a window on another desktop makes Windows switch there: with quick switches
		// that bounced between two desktops. Wait until Windows is on the desktop that was asked for.
		auto* desktops = VirtualDesktops::instance();
		if (desktops->nativeCurrentIndex() != desktops->shownIndex()
		    || (!targetFacts.pinned && !desktops->isWindowOnCurrent(target)))
		{
			this->write(tag + QStringLiteral("Windows aún no está en el escritorio de ") + this->label(target)
			            + QStringLiteral(", se espera"));
			return;
		}
		auto* popup = GetLastActivePopup(target);
		if (popup == nullptr || IsWindowVisible(popup) == FALSE) popup = target;
		const auto ok = forceForegroundWindow(popup);
		this->write(tag + QStringLiteral("teclado a ") + this->label(target) + QStringLiteral(" (estaba en ")
		            + this->label(foreground) + (ok ? QStringLiteral(")") : QStringLiteral(") — Windows lo rechazó")));
	} else {
		auto* window = tracker->windowFor(foreground);
		if (window == nullptr) {
			this->write(tag + QStringLiteral("sin ventana que enfocar; el primer plano no es una ventana (")
			            + this->label(foreground) + QStringLiteral("), no se toca"));
			return;
		}
		this->createPlaceholder();
		const auto ok = this->mPlaceholder != nullptr && forceForegroundWindow(this->mPlaceholder);
		this->write(tag + QStringLiteral("escritorio sin foco: teclado fuera de ") + this->label(foreground)
		            + (ok ? QString() : QStringLiteral(" — Windows lo rechazó")));
	}

	if (retry) return;
	this->workspaceAppliedAt = GetTickCount64();
	QTimer::singleShot(WORKSPACE_VERIFY_MS, this, [this] {
		auto* now = root(GetForegroundWindow());
		const auto wanted = toHwnd(this->model.focused());
		const auto good = wanted != nullptr ? (now == wanted || (now != nullptr && GetAncestor(now, GA_ROOTOWNER) == wanted))
		                                    : WindowTracker::instance()->windowFor(now) == nullptr;
		if (!good) this->applyWorkspaceFocus(true);
	});
}

void FocusShadow::onSpecialChanged() {
	const auto open = Scratchpad::instance()->shown();
	this->model.specialToggled(open, this->underCursor());
	this->report(open ? QStringLiteral("Especial abierto ") + this->activeSpecial() : QStringLiteral("Especial cerrado"));
}

void FocusShadow::activationRequested(HWND hwnd) {
	if (!this->mRunning) return;
	auto* tracker = WindowTracker::instance();
	auto* window = tracker->windowFor(root(hwnd));
	if (window == nullptr) window = tracker->windowFor(GetAncestor(hwnd, GA_ROOTOWNER));
	if (window == nullptr) return;
	if (this->switchingTo(window)) {
		this->write(QStringLiteral("Pide foco ") + this->label(window->hwnd())
		            + QStringLiteral(" durante el cambio de escritorio: es Windows activando el destino (se ignora)"));
		return;
	}
	const auto now = GetTickCount64();
	if (now - this->activatedAt.value(window->hwnd(), 0) < ACTIVATION_REPEAT_MS) return;
	this->activatedAt.insert(window->hwnd(), now);
	this->model.activationRequested(toId(window->hwnd()));
	const auto effects = this->report(QStringLiteral("Pide foco ") + this->label(window->hwnd()));
	for (const auto& effect: effects) {
		if (effect.kind != FocusEffect::Kind::Urgent || !this->mDriveWorkspace) continue;
		this->urgent = window->hwnd();
		if (auto* hypr = HyprModel::current()) {
			hypr->publishEvent("urgent", QByteArray::number(static_cast<qulonglong>(reinterpret_cast<quintptr>(window->hwnd())), 16));
		}
	}
}

// A desktop switch is under way (from the moment it is shown, before Windows switches) or just ended,
// and the window is on the destination: Windows activating it is part of the switch.
bool FocusShadow::switchUnderway() const {
	auto* desktops = VirtualDesktops::instance();
	const auto now = GetTickCount64();
	return desktops->shownIndex() != desktops->currentIndex() || this->workspaceTimer.isActive()
	    || (this->workspaceAppliedAt != 0 && now - this->workspaceAppliedAt < WORKSPACE_VERIFY_MS * 2);
}

bool FocusShadow::switchingTo(const TrackedWindow* window) const {
	if (!this->switchUnderway()) return false;
	return window->desktop() < 0 || window->desktop() == VirtualDesktops::instance()->shownIndex();
}

void FocusShadow::onForeground(HWND hwnd) {
	this->rememberTiling();
	auto* top = root(hwnd);
	if (this->lastForegroundTop != nullptr && this->lastForegroundTop != top) {
		auto* previous = WindowTracker::instance()->windowFor(this->lastForegroundTop);
		if (previous != nullptr && previous->fullscreen() && IsIconic(this->lastForegroundTop) == FALSE) {
			this->lostWhileFullscreen.insert(this->lastForegroundTop, GetTickCount64());
		}
	}
	this->lastForegroundTop = top;
	auto* window = WindowTracker::instance()->windowFor(top);
	if (window == nullptr) {
		this->write(QStringLiteral("Real: primer plano fuera de las ventanas → ") + this->label(top));
		this->settleTimer.start();
		return;
	}

	const auto id = toId(top);
	const auto text = this->label(top);
	if (id == this->model.focused()) {
		this->write(QStringLiteral("Real: ") + text + QStringLiteral(" (coincide)"));
		this->settleTimer.start();
		return;
	}

	const auto now = GetTickCount64();
	const auto request = lastForegroundRequest();
	if (this->switchUnderway() && !this->clickedOn(top)) {
		this->write(QStringLiteral("Real: durante el cambio de escritorio Windows activó ") + text + QStringLiteral(" (se ignora)"));
		this->settleTimer.start();
		return;
	}
	if (this->closedAt != 0 && now - this->closedAt < WORKSPACE_VERIFY_MS * 2 && !this->clickedOn(top)) {
		this->write(QStringLiteral("Real: al cerrar, Windows activó ") + text + QStringLiteral(" (se ignora)"));
		this->settleTimer.start();
		return;
	}
	if (this->clickedOn(top)) {
		this->model.clicked(id);
		this->report(QStringLiteral("Real: clic en ") + text);
	} else if (request.hwnd == top && now - request.at < REQUEST_MS) {
		this->write(QStringLiteral("Real: el gestor actual enfocó ") + text);
		this->settleTimer.start();
	} else if (keys::lastPressTime() != 0 && GetTickCount() - keys::lastPressTime() < KEY_MS) {
		this->model.foregroundTaken(id);
		this->report(QStringLiteral("Real: tras una tecla (Alt+Tab u otra) ") + text);
	} else {
		this->model.activationRequested(id);
		this->report(QStringLiteral("Real: se activó sola ") + text);
	}
}

void FocusShadow::settle() {
	this->rememberTiling();
	auto* foreground = root(GetForegroundWindow());
	auto* tracker = WindowTracker::instance();
	auto* real = tracker->windowFor(foreground);
	const auto modelFocus = toHwnd(this->model.focused());
	auto* active = tracker->activeWindow();
	const auto activeHwnd = active == nullptr ? nullptr : active->hwnd();

	if (real == nullptr && foreground != nullptr && isOwnProcessWindow(foreground)) {
		this->write(QStringLiteral("   = sin comparar: el primer plano es del gestor (") + this->label(foreground) + QStringLiteral(")"));
		return;
	}
	if (real == nullptr && foreground != nullptr && modelFocus != nullptr) {
		this->write(QStringLiteral("   = sin comparar: primer plano en algo que no es ventana (panel, menú o sistema) ")
		            + this->label(foreground));
		return;
	}

	const auto realHwnd = real == nullptr ? nullptr : real->hwnd();
	if (realHwnd == modelFocus) {
		++this->matches;
		this->write(QStringLiteral("   = COINCIDE: ") + this->label(modelFocus));
		if (activeHwnd != modelFocus) {
			this->write(QStringLiteral("   ? los dots ven otra ventana activa: ") + this->label(activeHwnd));
		}
		return;
	}

	++this->differences;
	this->write(QStringLiteral("   ≠ DIFERENCIA #%1 (coinciden %2): modelo = %3 | Windows = %4 | dots = %5")
	                .arg(this->differences)
	                .arg(this->matches)
	                .arg(this->label(modelFocus), this->label(foreground), this->label(activeHwnd)));

	const auto switching = this->workspaceTimer.isActive()
	                    || (this->workspaceAppliedAt != 0 && GetTickCount64() - this->workspaceAppliedAt < 1000)
	                    || (this->closedAt != 0 && GetTickCount64() - this->closedAt < 1000);
	if (!switching && real != nullptr && this->facts(toId(realHwnd)).workspace == this->activeWorkspace()) {
		this->model.foregroundTaken(toId(realHwnd));
		this->model.takeEffects();
		this->write(QStringLiteral("     (el modelo se pone al día con lo real para seguir comparando)"));
	}
}

} // namespace qs::windows

namespace qs::windows {

void FocusShadow::notePointer(POINT point) {
	auto* self = gPointerTarget.load();
	if (self == nullptr) return;
	gPointer.store((static_cast<std::uint64_t>(static_cast<std::uint32_t>(point.x)) << 32)
	               | static_cast<std::uint32_t>(point.y));
	if (gPointerPending.exchange(true)) return;
	QMetaObject::invokeMethod(self, [self] { self->onPointer(); }, Qt::QueuedConnection);
}

bool FocusShadow::foreignForeground() {
	auto* foreground = GetForegroundWindow();
	auto* top = root(foreground);
	if (top == nullptr || IsWindowVisible(top) == FALSE) return false;
	if (WindowTracker::instance()->windowFor(top) != nullptr) {
		GUITHREADINFO gui {.cbSize = sizeof(GUITHREADINFO)};
		constexpr DWORD modes = GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE | GUI_INMOVESIZE;
		return GetGUIThreadInfo(GetWindowThreadProcessId(foreground, nullptr), &gui) != FALSE && (gui.flags & modes) != 0;
	}
	if (ownWindow(top) || isDesktop(top)) return false;
	if (auto* owner = GetAncestor(top, GA_ROOTOWNER); owner != top && WindowTracker::instance()->windowFor(owner) != nullptr) {
		return true;
	}
	return true;
}

bool FocusShadow::boxHolds(const TrackedWindow* window, QPoint point) {
	if (Scratchpad::stashes(window) || (Scratchpad::holds(window) && !Scratchpad::instance()->announced())) return false;
	if (auto* tiling = TilingManager::active()) {
		const auto goal = tiling->goalFrame(window->hwnd());
		if (!goal.isEmpty()) return goal.contains(point);
	}
	return window->rect().contains(point);
}

FocusId FocusShadow::hovered(POINT point) const {
	const QPoint at(point.x, point.y);
	auto* tracker = WindowTracker::instance();
	auto* top = root(WindowFromPoint(point));
	if (top == nullptr) return 0;
	// Windows lets the pointer through a window's transparent pixels; Hyprland hit-tests the whole window box.
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr && hwnd != top; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		auto* window = tracker->windowFor(hwnd);
		if (window == nullptr || IsWindowVisible(hwnd) == FALSE || IsIconic(hwnd) != FALSE || cloaked(hwnd)) continue;
		if (boxHolds(window, at)) return toId(hwnd);
	}
	if (auto* window = tracker->windowFor(top)) {
		// Still where it was, on its way to another place in the layout: what counts is the tile that takes over.
		if (boxHolds(window, at) || !window->rect().contains(at)) return toId(top);
	} else if (!ownWindow(top)) {
		return 0;
	}
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		auto* window = tracker->windowFor(hwnd);
		if (window == nullptr || IsWindowVisible(hwnd) == FALSE || IsIconic(hwnd) != FALSE || cloaked(hwnd)) continue;
		if (boxHolds(window, at)) return toId(hwnd);
	}
	return 0;
}

HWND FocusShadow::hoveredOn(POINT point, qsizetype desktop) const {
	auto* tracker = WindowTracker::instance();
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		auto* window = tracker->windowFor(hwnd);
		if (window == nullptr || window->minimized() || window->desktop() != desktop || Scratchpad::holds(window)) continue;
		if (window->rect().contains(QPoint(point.x, point.y))) return hwnd;
	}
	return nullptr;
}

void FocusShadow::onPointer() {
	gPointerPending.store(false);
	if (!this->mDriveWorkspace) return;
	const auto packed = gPointer.load();
	const POINT point {.x = static_cast<LONG>(static_cast<std::int32_t>(packed >> 32)),
	                   .y = static_cast<LONG>(static_cast<std::int32_t>(packed & 0xffffffffU))};
	const auto distance = this->pointerKnown ? std::hypot(point.x - this->lastPointer.x, point.y - this->lastPointer.y) : 0.0;
	this->lastPointer = point;
	this->pointerKnown = true;
	auto* slide = DesktopSlide::instance();
	if (slide->busy() || this->workspaceTimer.isActive()) {
		const auto desktop = slide->destination();
		if (desktop < 0 || desktop != VirtualDesktops::instance()->nativeCurrentIndex() || this->workspaceTimer.isActive()) {
			if (desktop < 0 || buttonsDown() || distance == 0) return;
			this->movedDuringSlide = true;
			auto* hover = this->hoveredOn(point, desktop);
			if (hover == nullptr || hover == this->slideHover) return;
			this->slideHover = hover;
			this->write(QStringLiteral("Ratón durante el cambio: vista previa del foco en ") + this->label(hover));
			slide->refreshFocusPreview();
			return;
		}
	}
	if (!slide->busy()) this->slideHover = nullptr;
	if (buttonsDown() || foreignForeground()) return;

	const auto before = this->model.focused();
	this->model.pointerMoved({
	    .hovered = this->hovered(point),
	    .buttonsHeld = false,
	    .dragging = SuperDragManager::instance()->dragging(),
	    .distance = distance,
	    .timeMs = static_cast<qint64>(GetTickCount64()),
	});
	const auto effects = this->model.takeEffects();
	const auto after = this->model.focused();
	if (after == before || after == 0) return;
	this->write(QStringLiteral("Ratón: foco a ") + this->label(toHwnd(after)));
	this->focusWithoutRaise(toHwnd(after));
	if (slide->busy()) {
		this->slideHover = toHwnd(after);
		slide->refreshFocusPreview();
	}
}

void FocusShadow::focusWithoutRaise(HWND target) {
	auto* foreground = root(GetForegroundWindow());
	if (foreground == target || (foreground != nullptr && GetAncestor(foreground, GA_ROOTOWNER) == target)) return;
	auto* anchor = GetWindow(target, GW_HWNDPREV);
	while (anchor != nullptr && (GetWindowLongPtrW(anchor, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) anchor = nullptr;
	auto* popup = GetLastActivePopup(target);
	if (popup == nullptr || IsWindowVisible(popup) == FALSE) popup = target;
	if (!forceForegroundWindow(popup)) {
		this->write(QStringLiteral("   Ratón: Windows lo rechazó"));
		return;
	}
	if (anchor != nullptr && IsWindow(anchor) != FALSE && popup == target) {
		SetWindowPos(target, anchor, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
	}
}

} // namespace qs::windows
