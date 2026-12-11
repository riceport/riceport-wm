#include "scratchpad.hpp"
#include "window_decorations.hpp"
#include "elevated_helper/client.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>

#include <dwmapi.h>
#include <qcoreapplication.h>
#include <qlogging.h>
#include <qloggingcategory.h>
#include <qpointer.h>
#include <qrect.h>
#include <qscreen.h>
#include <qtypes.h>

#include "blur_layer.hpp"
#include "blur_sources.hpp"
#include "desktop_slide.hpp"
#include "thumbnail_alpha.hpp"
#include "dispatcher.hpp"
#include "dwindle_scene.hpp"
#include "hypr_blur.hpp"
#include "hypr_options.hpp"
#include "key_input.hpp"
#include "lua_config.hpp"
#include "panel_stack.hpp"
#include "tiling.hpp"
#include "util.hpp"
#include "virtual_desktops.hpp"
#include "window_tracker.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logScratchpad, "quickshell.windows.scratchpad", QtWarningMsg);

constexpr auto* SCRATCHPAD_PROP = L"QuickshellScratchpadRect";
constexpr std::size_t CRASH_SLOTS = 32;
constexpr qint32 SPECIAL_BASE_ID = -98;
constexpr int DIM_STEP = 18;
constexpr int DIM_FRAME_MS = 16;
constexpr ULONGLONG FOCUS_GRACE_MS = 400;
constexpr int LANDING_TRIES = 20;
constexpr int ORPHAN_RETRY_MS = 250;
constexpr int ORPHAN_RETRIES = 40;
constexpr int LANDING_STEP_MS = 8;
constexpr auto* COVER_CLASS = L"QuickshellScratchpadCover";
constexpr COLORREF COVER_KEY = RGB(255, 0, 255);

int specialDimAlpha() {
	return static_cast<int>(std::lround(std::clamp(hypr::optionValue(QStringLiteral("decoration:dim_special")).toDouble(), 0.0, 1.0) * 255));
}
constexpr auto* DIM_CLASS = L"QuickshellScratchpadDim";
constexpr int ORDER_VERIFY_MS = 60;
constexpr int ORDER_RETRIES = 3;
constexpr int STAGE_WARM_MS = 4000;

struct CrashSlot {
	std::atomic<HWND> hwnd {nullptr};
	std::atomic<quint64> rect {0};
};
std::array<CrashSlot, CRASH_SLOTS> gCrashSlots {}; // NOLINT

quint64 packRect(const QRect& rect) {
	auto part = [](int value) { return static_cast<quint64>(static_cast<quint16>(value)); };
	auto packed = (part(rect.x()) << 48) | (part(rect.y()) << 32) | (part(rect.width()) << 16)
	            | part(rect.height());
	return packed == 0 ? 1 : packed;
}

QRect unpackRect(quint64 packed) {
	auto part = [packed](int shift) { return static_cast<qint16>((packed >> shift) & 0xffff); };
	return QRect(part(48), part(32), static_cast<quint16>(part(16)), static_cast<quint16>(part(0)));
}

void remember(HWND hwnd, const QRect& rect) {
	auto packed = packRect(rect);
	SetPropW(hwnd, SCRATCHPAD_PROP, reinterpret_cast<HANDLE>(static_cast<quintptr>(packed)));

	for (auto& slot: gCrashSlots) {
		if (slot.hwnd.load() == hwnd) {
			slot.rect.store(packed);
			return;
		}
	}
	for (auto& slot: gCrashSlots) {
		HWND empty = nullptr;
		if (slot.hwnd.compare_exchange_strong(empty, hwnd)) {
			slot.rect.store(packed);
			return;
		}
	}
}

void forget(HWND hwnd) {
	RemovePropW(hwnd, SCRATCHPAD_PROP);
	for (auto& slot: gCrashSlots) {
		auto* current = hwnd;
		slot.hwnd.compare_exchange_strong(current, nullptr);
	}
}

void placeAt(HWND hwnd, HWND insertAfter, const QRect& rect) {
	elevated::setWindowPos(
	    hwnd,
	    insertAfter,
	    rect.x(),
	    rect.y(),
	    rect.width(),
	    rect.height(),
	    SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS
	);
}

void release(HWND hwnd, const QRect& rect) {
	if (IsWindow(hwnd)) {
		if (!rect.isEmpty()) placeAt(hwnd, HWND_NOTOPMOST, rect);
		VirtualDesktops::instance()->pinWindow(hwnd, false);
	}
	forget(hwnd);
}

QPoint parkPosition() {
	return QPoint(
	    GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 100,
	    GetSystemMetrics(SM_YVIRTUALSCREEN)
	);
}

bool isParked(const RECT& rect) { return rect.left >= parkPosition().x() - 10; }

QRect visibleRect(HWND hwnd) {
	if (IsZoomed(hwnd)) {
		WINDOWPLACEMENT placement {};
		placement.length = sizeof(placement);
		if (GetWindowPlacement(hwnd, &placement)) {
			const auto& r = placement.rcNormalPosition;
			return QRect(r.left, r.top, r.right - r.left, r.bottom - r.top);
		}
	}

	RECT r {};
	if (!GetWindowRect(hwnd, &r) || isParked(r)) return QRect();
	return QRect(r.left, r.top, r.right - r.left, r.bottom - r.top);
}

struct OrphanScan {
	QList<HWND> held;
	bool pending = false;
};

bool recoverOrphans(const QList<HWND>& held = {}) {
	OrphanScan scan {held, false};
	EnumWindows(
	    [](HWND hwnd, LPARAM param) -> BOOL {
		    auto packed = reinterpret_cast<quintptr>(GetPropW(hwnd, SCRATCHPAD_PROP));
		    if (packed == 0) return TRUE;
		    auto* scan = reinterpret_cast<OrphanScan*>(param);
		    if (scan->held.contains(hwnd)) return TRUE;
		    auto* desktops = VirtualDesktops::instance();
		    if (!desktops->accessorLoaded() || !desktops->pinWindow(hwnd, false)) {
			    scan->pending = true;
			    return TRUE;
		    }
		    auto rect = unpackRect(packed);
		    if (!rect.isEmpty()) placeAt(hwnd, HWND_NOTOPMOST, rect);
		    RemovePropW(hwnd, SCRATCHPAD_PROP);
		    return TRUE;
	    },
	    reinterpret_cast<LPARAM>(&scan)
	);
	return scan.pending;
}

}

namespace {
QPointer<Scratchpad> SCRATCHPAD; // NOLINT
}

Scratchpad* Scratchpad::instance() {
	if (SCRATCHPAD.isNull()) SCRATCHPAD = new Scratchpad(QCoreApplication::instance());
	return SCRATCHPAD.data();
}

bool Scratchpad::blursItself(const TrackedWindow* window) {
	return SlideStage::wanted() && Scratchpad::holds(window)
	    && !hypr::optionValue(QStringLiteral("decoration:blur:xray")).toBool();
}

QList<HWND> Scratchpad::coveredBy(HWND window) const {
	QList<HWND> covered;
	auto* tiling = TilingManager::active();
	if (!this->containsWindow(window) || tiling == nullptr) return covered;
	auto* covering = tiling->specialCoveringWindow();
	if (covering == nullptr || covering->hwnd() != window) return covered;
	for (const auto& entry: this->entries) {
		if (entry.hwnd == window) continue;
		covered.append(entry.hwnd);
		if (auto* blur = BlurLayer::instance()->floatBlurWindow(entry.hwnd)) covered.append(blur);
	}
	return covered;
}

void Scratchpad::raiseWindow(HWND /*hwnd*/) { Scratchpad::instance()->order(); }

bool Scratchpad::stashes(const TrackedWindow* window) {
	if (SCRATCHPAD.isNull() || window == nullptr) return false;
	for (const auto& list: SCRATCHPAD->stashed) {
		if (std::ranges::any_of(list, [window](const Entry& entry) { return entry.window == window; })) return true;
	}
	return false;
}

bool Scratchpad::holds(const TrackedWindow* window) {
	return !SCRATCHPAD.isNull() && SCRATCHPAD->contains(window);
}

Scratchpad::~Scratchpad() {
	this->finishOutgoing();
	this->closeCover();
}

Scratchpad::Scratchpad(QObject* parent): QObject(parent) {
	if (recoverOrphans()) {
		auto* retry = new QTimer(this);
		retry->setInterval(ORPHAN_RETRY_MS);
		QObject::connect(retry, &QTimer::timeout, this, [this, retry, tries = 0]() mutable {
			QList<HWND> held;
			for (const auto& entry: this->entries) held.append(entry.hwnd);
			if (!recoverOrphans(held) || ++tries >= ORPHAN_RETRIES) retry->deleteLater();
		});
		retry->start();
	}
	if (auto* app = QCoreApplication::instance()) {
		QObject::connect(app, &QCoreApplication::aboutToQuit, this, &Scratchpad::releaseAll);
	}

	this->dimTimer.setInterval(DIM_FRAME_MS);
	QObject::connect(&this->dimTimer, &QTimer::timeout, this, &Scratchpad::stepDim);
	this->orderTimer.setSingleShot(true);
	this->orderTimer.setInterval(ORDER_VERIFY_MS);
	QObject::connect(&this->orderTimer, &QTimer::timeout, this, &Scratchpad::order);
	QObject::connect(
	    WindowTracker::instance(),
	    &WindowTracker::foregroundChanged,
	    this,
	    &Scratchpad::onForeground
	);

	auto* tracker = WindowTracker::instance();
	QObject::connect(tracker, &WindowTracker::windowAdded, this, &Scratchpad::onWindowAdded);
	QObject::connect(tracker, &WindowTracker::windowRemoved, this, &Scratchpad::onWindowRemoved);
	QObject::connect(
	    tracker,
	    &WindowTracker::activeWindowChanged,
	    this,
	    &Scratchpad::onActiveWindowChanged
	);
	// Building the stage takes a while: done ahead, the first special does not wait for it.
	if (SlideStage::wanted())
		QTimer::singleShot(STAGE_WARM_MS, this, [this] {
			if (this->shown()) return;
			POINT cursor {};
			GetCursorPos(&cursor);
			this->mMonitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
			this->prepareStage();
		});
	QObject::connect(VirtualDesktops::instance(), &VirtualDesktops::currentChanged, this, [this]() {
		auto* desktops = VirtualDesktops::instance();
		if (this->shown() && desktops->currentIndex() != this->openedDesktop)
			this->hideNow(QStringLiteral("the desktop changed"));
	});
	QObject::connect(VirtualDesktops::instance(), &VirtualDesktops::shownChanged, this, [this]() {
		if (this->shown() && VirtualDesktops::instance()->shownIndex() != this->openedDesktop)
			this->hideNow(QStringLiteral("another desktop is shown"));
	});
}

void Scratchpad::hideNow(const QString& why) {
	this->handle(ScratchpadEvent::HideNow, why);
}

bool Scratchpad::contains(const TrackedWindow* window) const {
	if (window == nullptr) return false;
	return std::ranges::any_of(this->entries, [window](const Entry& entry) { return entry.window == window; });
}

QString Scratchpad::normalName(const QString& name) {
	auto trimmed = name.trimmed();
	if (trimmed.startsWith(QStringLiteral("special:"))) trimmed = trimmed.mid(8);
	else if (trimmed == QStringLiteral("special")) trimmed.clear();
	return trimmed.isEmpty() ? QStringLiteral("special") : trimmed;
}

QString Scratchpad::nameOf(const TrackedWindow* window) const {
	if (window == nullptr) return {};
	for (const auto& entry: this->entries) {
		if (entry.window == window) return this->mActive;
	}
	for (auto it = this->stashed.cbegin(); it != this->stashed.cend(); ++it) {
		for (const auto& entry: it.value()) {
			if (entry.window == window) return it.key();
		}
	}
	return {};
}

QStringList Scratchpad::names() const {
	QStringList list;
	if (!this->entries.isEmpty() || this->shown()) list.append(this->mActive);
	for (auto it = this->stashed.cbegin(); it != this->stashed.cend(); ++it) {
		if (!it.value().isEmpty() && !list.contains(it.key())) list.append(it.key());
	}
	return list;
}

qint32 Scratchpad::idFor(const QString& name) {
	const auto key = normalName(name);
	if (key == QStringLiteral("special")) return SPECIAL_BASE_ID;
	auto found = this->ids.find(key);
	if (found != this->ids.end()) return *found;
	const auto id = SPECIAL_BASE_ID - 1 - static_cast<qint32>(this->ids.size());
	this->ids.insert(key, id);
	return id;
}

QString Scratchpad::nameForId(qint32 id) const {
	if (id == SPECIAL_BASE_ID) return QStringLiteral("special");
	return this->ids.key(id);
}

void Scratchpad::activate(const QString& name) {
	if (name == this->mActive) return;
	QList<QPointer<TrackedWindow>> moved;
	for (const auto& entry: this->entries) moved.append(entry.window);
	if (!this->entries.isEmpty()) this->stashed.insert(this->mActive, this->entries);
	this->entries = this->stashed.take(name);
	for (const auto& entry: this->entries) moved.append(entry.window);
	this->mActive = name;
	(void) this->idFor(name);
	if (auto* tiling = TilingManager::active()) {
		for (const auto& window: moved) {
			if (window != nullptr) tiling->markWindow(window);
		}
	}
	emit this->membershipChanged();
}

void Scratchpad::stash(TrackedWindow* window, const QString& name) {
	auto* hwnd = window->hwnd();
	if (!VirtualDesktops::instance()->pinWindow(hwnd, true)) {
		qCWarning(logScratchpad) << "Couldn't pin" << window << "to all desktops";
	}
	auto& list = this->stashed[name];
	list.append(Entry {.window = window, .hwnd = hwnd, .rect = visibleRect(hwnd)});
	auto& entry = list.last();
	entry.floating = entry.rect;
	remember(hwnd, entry.rect);
	this->park(entry);
	(void) this->idFor(name);
	if (auto* tiling = TilingManager::active()) tiling->markWindow(window);
	emit this->membershipChanged();
}

bool Scratchpad::removeStashed(TrackedWindow* window, bool restore) {
	for (auto it = this->stashed.begin(); it != this->stashed.end(); ++it) {
		auto& list = it.value();
		for (auto i = 0; i < list.size(); i++) {
			auto& entry = list[i];
			if (entry.window != window) continue;
			if (restore) {
				auto rect = !entry.floating.isEmpty() ? entry.floating : entry.rect;
				if (!rect.isEmpty() && IsWindow(entry.hwnd)) placeAt(entry.hwnd, HWND_NOTOPMOST, rect);
				VirtualDesktops::instance()->pinWindow(entry.hwnd, false);
				forget(entry.hwnd);
			} else {
				release(entry.hwnd, entry.rect);
			}
			list.removeAt(i);
			emit this->membershipChanged();
			return true;
		}
	}
	return false;
}

bool Scratchpad::containsWindow(HWND hwnd) const {
	return std::ranges::any_of(this->entries, [hwnd](const Entry& entry) { return entry.hwnd == hwnd; });
}

void Scratchpad::toggle() { this->toggle(QStringLiteral("special")); }

void Scratchpad::toggle(const QString& name) {
	this->prune();
	const auto key = normalName(name);
	if (this->shown() && key != this->mActive) {
		this->startOutgoing();
		this->hideNow(QStringLiteral("another special opens"));
		this->activate(key);
		this->handle(ScratchpadEvent::Show);
		return;
	}
	if (!this->shown()) this->activate(key);
	this->handle(toggleEvent(this->phase), QStringLiteral("a bind or an order toggled it"));
}

void Scratchpad::open(const QString& name) {
	const auto key = normalName(name);
	if (this->shown() && key == this->mActive) return;
	this->toggle(key);
}

void Scratchpad::add(TrackedWindow* window, bool follow) { this->add(window, follow, QStringLiteral("special")); }

void Scratchpad::add(TrackedWindow* window, bool follow, const QString& name) {
	this->prune();
	if (window == nullptr) return;
	const auto key = normalName(name);
	const auto current = this->nameOf(window);
	if (!current.isEmpty() && current != key) {
		if (current == this->mActive) this->remove(window);
		else this->removeStashed(window, true);
	}
	if (current == key && key != this->mActive && (!this->shown() || !follow)) {
		if (follow) this->toggle(key);
		return;
	}
	if (key != this->mActive) {
		if (!this->shown()) {
			this->activate(key);
		} else if (follow) {
			this->startOutgoing();
			this->hideNow(QStringLiteral("a window goes to another special"));
			this->activate(key);
		} else {
			if (this->nameOf(window).isEmpty()) this->stash(window, key);
			return;
		}
	}

	if (!this->contains(window)) {
		auto* hwnd = window->hwnd();
		if (!VirtualDesktops::instance()->pinWindow(hwnd, true)) {
			qCWarning(logScratchpad) << "Couldn't pin" << window << "to all desktops";
		}
		this->entries.append(Entry {.window = window, .hwnd = hwnd, .rect = visibleRect(hwnd)});
		auto& entry = this->entries.last();
		entry.floating = entry.rect;
		remember(hwnd, entry.rect);
		emit this->membershipChanged();

		if (this->shown()) {
			this->relayout();
			forceForegroundWindow(hwnd);
		} else if (!follow) {
			this->park(entry);
			if (auto* tiling = TilingManager::active()) tiling->markWindow(window);
		}
	}

	if (follow) this->handle(ScratchpadEvent::Show);
}

void Scratchpad::remove(TrackedWindow* window) {
	for (auto i = 0; i < this->entries.size(); i++) {
		auto& entry = this->entries[i];
		if (entry.window != window) continue;

		this->rememberFloating();
		auto rect = this->floats(entry) && !entry.floating.isEmpty() ? entry.floating : entry.rect;
		if (!rect.isEmpty()) placeAt(entry.hwnd, HWND_NOTOPMOST, rect);
		VirtualDesktops::instance()->pinWindow(entry.hwnd, false);
		forget(entry.hwnd);
		this->entries.removeAt(i);
		emit this->membershipChanged();
		if (auto* tiling = TilingManager::active()) tiling->markWindow(window);
		return;
	}
	this->removeStashed(window, true);
}

bool Scratchpad::handle(ScratchpadEvent event, const QString& why) {
	auto from = this->phase;
	auto to = nextPhase(from, event);
	if (to == from) return false;
	const auto wasAnnounced = this->announced();
	this->phase = to;
	qCDebug(logScratchpad) << "Special goes from" << static_cast<int>(from) << "to"
	                       << static_cast<int>(to);
	if (wasAnnounced && !this->announced()) qCDebug(logScratchpad) << "Special" << this->mActive << "closes:" << why;

	switch (to) {
	case ScratchpadPhase::Preparing: this->prepare(); break;
	case ScratchpadPhase::Entering: this->enter(); break;
	case ScratchpadPhase::Shown:
		this->showXrayPatch();
		this->order();
		break;
	case ScratchpadPhase::Leaving: this->leave(); break;
	case ScratchpadPhase::Hidden: this->finishHide(); break;
	}
	if (this->announced() != wasAnnounced) emit this->announcedChanged();
	return true;
}

void Scratchpad::prepare() {
	POINT cursor {};
	GetCursorPos(&cursor);
	this->mMonitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
	this->openedDesktop = VirtualDesktops::instance()->shownIndex();
	this->shownAt = GetTickCount64();
	auto* desktops = VirtualDesktops::instance();
	for (const auto& entry: this->entries) {
		if (IsWindow(entry.hwnd) && !desktops->isWindowPinned(entry.hwnd))
			desktops->pinWindow(entry.hwnd, true);
	}
	this->slideOffset = this->slideDistance();
	this->slideOffsetX = 0;
	this->slideAlpha = 0.F;
	this->moveReal(this->slideOffset);
	this->relayout();
	this->waitForTakeoff(++this->slideGeneration, 0);
	emit this->shownChanged();
}

void Scratchpad::enter() {
	this->openedDesktop = VirtualDesktops::instance()->shownIndex();
	this->shownAt = GetTickCount64();
	auto* focus = this->focusCandidate();
	this->showDim();
	this->showXrayPatch();
	this->slide(true);
	if (focus != nullptr) forceForegroundWindow(focus);
	if (TilingManager::active() == nullptr) this->handle(ScratchpadEvent::Settled);
}

void Scratchpad::leave() {
	this->rememberFloating();
	this->hideDim();
	if (TilingManager::active() == nullptr || this->entries.isEmpty()) {
		this->handle(ScratchpadEvent::Settled);
		return;
	}
	this->slide(false);
}

void Scratchpad::waitForTakeoff(int generation, int tries) {
	if (generation != this->slideGeneration || this->phase != ScratchpadPhase::Preparing) return;
	auto* tiling = TilingManager::active();
	auto frames = tiling != nullptr ? tiling->specialFrames() : QHash<HWND, QRect>();
	auto ready = tiling != nullptr;
	for (const auto& entry: this->entries) {
		RECT bounds {};
		if (this->floats(entry)) {
			RECT raw {};
			if (IsIconic(entry.hwnd) || (GetWindowRect(entry.hwnd, &raw)
			    && raw.top == entry.floating.y() + this->slideDistance() && raw.left == entry.floating.x()))
				continue;
			ready = false;
			break;
		}
		if (!frames.contains(entry.hwnd)
		    || FAILED(
		        DwmGetWindowAttribute(entry.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))
		    )
		    || bounds.left != frames.value(entry.hwnd).left()
		    || bounds.top != frames.value(entry.hwnd).top() + this->slideDistance())
		{
			ready = false;
			break;
		}
	}
	if (!ready && tries < LANDING_TRIES) {
		QTimer::singleShot(LANDING_STEP_MS, this, [this, generation, tries]() {
			this->waitForTakeoff(generation, tries + 1);
		});
		return;
	}
	this->handle(ScratchpadEvent::Ready);
}

QList<HWND> Scratchpad::layerChain() const {
	QList<HWND> windows;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (this->containsWindow(hwnd) && IsWindowVisible(hwnd) && !IsIconic(hwnd)) windows.append(hwnd);
	}

	auto* first = GetForegroundWindow();
	if (windows.removeOne(first)) windows.prepend(first);
	HWND covering = nullptr;
	if (auto* tiling = TilingManager::active()) {
		auto* tracker = WindowTracker::instance();
		std::ranges::stable_partition(windows, [tiling, tracker](HWND hwnd) {
			return !tiling->isTiled(tracker->windowFor(hwnd));
		});
		if (auto* window = tiling->specialCoveringWindow()) {
			covering = window->hwnd();
			std::ranges::stable_partition(windows, [tiling, tracker, covering](HWND hwnd) {
				return hwnd != covering && tiling->overSpecialCover(tracker->windowFor(hwnd));
			});
			if (windows.removeOne(covering)) {
				qsizetype over = 0;
				while (over < windows.size() && tiling->overSpecialCover(tracker->windowFor(windows[over]))) over++;
				windows.insert(over, covering);
			}
		}
	}

	auto* host = DwindleScene::specialHost();
	if (host != nullptr) {
		auto held = DwindleScene::holdsSpecial() && windows.contains(covering);
		windows.insert(held ? windows.indexOf(covering) + 1 : 0, host);
	}
	// Each blur goes wherever its window does.
	for (auto i = windows.size() - 1; i >= 0; i--) {
		auto* blur = BlurLayer::instance()->floatBlurWindow(windows[i]);
		if (blur != nullptr && this->containsWindow(windows[i])) windows.insert(i + 1, blur);
	}
	if (this->cover != nullptr) windows.prepend(this->cover);
	if (this->xrayPatch.ready() && IsWindowVisible(this->xrayPatch.window())) windows.append(this->xrayPatch.window());
	if (this->dim != nullptr && IsWindowVisible(this->dim)) windows.append(this->dim);
	return windows;
}

void Scratchpad::showXrayPatch() {
	if (!hypr::optionValue(QStringLiteral("decoration:blur:xray")).toBool()) return;
	const auto monitor = monitorRects(this->mMonitor).monitor;
	if (!this->xrayPatch.ready() && !this->xrayPatch.create(monitor, SlideBackdrop::wallpaperSources(monitor), false))
		return;
	this->followXrayPatch();
	this->markXrayBlurred();
	ShowWindow(this->xrayPatch.window(), SW_SHOWNOACTIVATE);
	if (!this->xrayTimer.isActive()) {
		this->xrayTimer.setInterval(16);
		QObject::connect(&this->xrayTimer, &QTimer::timeout, this, &Scratchpad::followXrayPatch, Qt::UniqueConnection);
		this->xrayTimer.start();
	}
}

void Scratchpad::markXrayBlurred() {
	QSet<HWND> blurred;
	auto* tracker = WindowTracker::instance();
	for (const auto& entry: this->entries) {
		if (IsWindow(entry.hwnd) && HyprBlur::wanted(tracker->windowFor(entry.hwnd))) blurred.insert(entry.hwnd);
	}
	QSet<HWND> previous;
	{
		auto lock = std::lock_guard(this->slideMutex);
		previous = std::exchange(this->xrayBlurred, blurred);
	}
	auto* blur = HyprBlur::instance();
	for (auto* hwnd: previous)
		if (!blurred.contains(hwnd)) blur->setDrawnElsewhere(hwnd, false);
	for (auto* hwnd: blurred) blur->setDrawnElsewhere(hwnd, true);
}

void Scratchpad::hideXrayPatch() {
	this->xrayTimer.stop();
	QSet<HWND> previous;
	{
		auto lock = std::lock_guard(this->slideMutex);
		previous = std::exchange(this->xrayBlurred, {});
	}
	for (auto* hwnd: previous) HyprBlur::instance()->setDrawnElsewhere(hwnd, false);
	if (!this->xrayPatch.ready()) return;
	this->xrayPatch.setBlurs({});
	this->xrayPatch.hide();
	// Rebuilt on the next opening: the monitor or the wallpaper may differ then.
	this->xrayPatch.destroy();
}

void Scratchpad::followXrayPatch() {
	// While the special slides, layoutCover() places the patches on the moving copies instead.
	if (!this->xrayPatch.ready() || this->phase != ScratchpadPhase::Shown) return;
	this->placeXrayBlurs();
}

void Scratchpad::placeXrayBlurs() {
	this->markXrayBlurred();
	QSet<HWND> blurred;
	{
		auto lock = std::lock_guard(this->slideMutex);
		blurred = this->xrayBlurred;
	}
	const auto origin = monitorRects(this->mMonitor).monitor.topLeft();
	std::vector<SlideBackdrop::Blur> blurs;
	for (const auto& entry: this->entries) {
		if (!IsWindowVisible(entry.hwnd) || IsIconic(entry.hwnd) || !blurred.contains(entry.hwnd)) continue;
		RECT bounds {};
		if (FAILED(DwmGetWindowAttribute(entry.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds)))) continue;
		blurs.push_back({.window = entry.hwnd,
		                 .rect = QRect(bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top)
		                             .translated(-origin)});
	}
	this->xrayPatch.setBlurs(blurs);
}

void Scratchpad::order() {
	if (!this->shown() || this->phase == ScratchpadPhase::Preparing) {
		this->orderRetries = 0;
		return;
	}
	if (!PanelStack::instance()->applyLayers(this->layerChain())) {
		this->orderRetries = 0;
		return;
	}
	BlurLayer::instance()->schedule();
	if (this->orderRetries++ < ORDER_RETRIES) this->orderTimer.start();
	else this->orderRetries = 0;
}

void Scratchpad::focusBelow() {
	if (!this->containsWindow(GetForegroundWindow())) return;
	auto* tracker = WindowTracker::instance();
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (this->containsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) continue;
		if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0) continue;
		if (tracker->windowFor(hwnd) == nullptr) continue;
		DWORD cloaked = 0;
		DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
		if (cloaked != 0) continue;
		forceForegroundWindow(hwnd);
		return;
	}
	forceForegroundWindow(GetShellWindow());
}

void Scratchpad::onForeground(HWND hwnd) {
	if (!this->shown() || this->phase == ScratchpadPhase::Leaving) return;
	if (this->containsWindow(hwnd)) {
		this->order();
		return;
	}
	if (isOwnProcessWindow(hwnd) || WindowTracker::instance()->windowFor(hwnd) != nullptr) return;
	auto titled = captioned(hwnd);
	auto topmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
	if (!titled || topmost || IsZoomed(hwnd) || !IsWindowVisible(hwnd)) return;

	this->lifted.insert(hwnd);
	constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
	elevated::setWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, flags);
	this->orderTimer.start();
}

void Scratchpad::dropLifted() {
	constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;
	for (auto* hwnd: std::as_const(this->lifted)) {
		if (IsWindow(hwnd)) elevated::setWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, flags);
	}
	this->lifted.clear();
}

int Scratchpad::slideDistance() const {
	auto rects = monitorRects(this->mMonitor);
	return rects.valid ? rects.monitor.height() : 0;
}

void Scratchpad::moveReal(int offset) {
	this->realOffset = offset;
	if (auto* tiling = TilingManager::active()) tiling->setSpecialOffset(offset);
	this->placeFloating();
}

bool Scratchpad::floats(const Entry& entry) const {
	auto* tiling = TilingManager::active();
	return tiling != nullptr && tiling->floatsInSpecial(entry.window) && !tiling->covers(entry.window);
}

void Scratchpad::rememberFloating() {
	if (this->realOffset != 0) return;
	for (auto& entry: this->entries) {
		if (!IsWindow(entry.hwnd) || IsIconic(entry.hwnd) || !this->floats(entry)) continue;
		auto rect = TilingManager::active()->settleFloat(entry.window);
		if (rect.isEmpty()) rect = visibleRect(entry.hwnd);
		if (!rect.isEmpty()) entry.floating = rect;
	}
}

void Scratchpad::placeFloating() {
	if (!this->shown()) return;
	const auto rects = monitorRects(this->mMonitor);
	if (!rects.valid) return;
	for (auto& entry: this->entries) {
		if (!IsWindow(entry.hwnd) || IsIconic(entry.hwnd) || IsZoomed(entry.hwnd) || !this->floats(entry))
			continue;
		if (entry.floating.isEmpty()) entry.floating = entry.rect;
		if (entry.floating.isEmpty())
			entry.floating = QRect(QPoint(), QSize(rects.work.width() * 3 / 5, rects.work.height() * 13 / 20));
		if (!rects.monitor.intersects(entry.floating)) entry.floating.moveCenter(rects.work.center());
		elevated::setWindowPos(
		    entry.hwnd,
		    nullptr,
		    entry.floating.x(),
		    entry.floating.y() + this->realOffset,
		    entry.floating.width(),
		    entry.floating.height(),
		    SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS
		);
	}
}

void Scratchpad::jumpReal(int offset) {
	auto delta = offset - this->realOffset;
	if (delta != 0) {
		auto* tiling = TilingManager::active();
		auto* covering = tiling != nullptr && offset == 0 ? tiling->specialCoveringWindow() : nullptr;
		for (const auto& entry: this->entries) {
			RECT rect {};
			if (covering != nullptr && entry.window != covering && !tiling->overSpecialCover(entry.window))
				continue;
			if (!IsWindow(entry.hwnd) || IsIconic(entry.hwnd) || !GetWindowRect(entry.hwnd, &rect))
				continue;
			elevated::setWindowPos(
			    entry.hwnd,
			    nullptr,
			    rect.left,
			    rect.top + delta,
			    0,
			    0,
			    SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER
			);
		}
	}
	this->moveReal(offset);
}

void Scratchpad::slide(bool in) {
	auto* tiling = TilingManager::active();
	if (tiling == nullptr) return;
	this->slideGeneration++;
	if (in) DwindleScene::drop(this->mMonitor);

	if (this->cover == nullptr) {
		if (in) {
			this->moveReal(this->slideDistance());
			this->openCover(true);
		} else {
			this->openCover(false);
			if (this->cover != nullptr) elevated::showWindow(this->cover, SW_SHOWNOACTIVATE);
			if (this->coverStaged.load()) {
				// The stage is on screen before the windows under it lose their blur and go.
				DwmFlush();
				BlurLayer::instance()->updateNow();
			}
			this->jumpReal(this->slideDistance());
			DwmFlush();
		}
	}
	if (this->realOffset != this->slideDistance()) this->moveReal(this->slideDistance());

	{
		auto lock = std::lock_guard(this->slideMutex);
		const auto motion = this->specialMotion(in, this->slideMs, this->slideCurve);
		this->slideIn = in;
		this->slideFrom = in ? motion.offsetFrom : QPointF(this->slideOffsetX, this->slideOffset);
		this->slideTo = motion.offsetTo;
		this->slideAlphaFrom = in ? motion.alphaFrom : this->slideAlpha;
		this->slideAlphaTo = motion.alphaTo;
		this->slideSpan = this->slideDistance();
		this->slideStart = std::chrono::steady_clock::now();
		this->slideDoneSent = false;
		const auto p1 = this->slideCurve.p1();
		const auto p2 = this->slideCurve.p2();
		this->stageMotion = {.desktop = this->stageMotion.desktop, .from = this->slideFrom.x(), .to = this->slideTo.x(),
		                     .fromY = this->slideFrom.y(), .toY = this->slideTo.y(),
		                     .alphaFrom = this->slideAlphaFrom, .alphaTo = this->slideAlphaTo,
		                     .start = SlideStage::ticks(this->slideStart), .seconds = this->slideMs / 1000.0,
		                     .curve = {.x1 = p1.x(), .y1 = p1.y(), .x2 = p2.x(), .y2 = p2.y()}};
	}
	if (this->coverStaged.load()) {
		// The stage draws the blur of what moves.
		if (this->xrayPatch.ready()) this->xrayPatch.setBlurs({});
		if (!this->syncCover()) qCWarning(logScratchpad) << "The special's stage failed in the middle of a slide";
	}
	keys::noteShown("special");
	if (!this->slideWorker.joinable()) {
		this->slideStop.store(false);
		this->slideWorker = std::thread(&Scratchpad::runSlide, this);
	}
}

void Scratchpad::openCover(bool show) {
	auto rects = monitorRects(this->mMonitor);
	if (!rects.valid) return;
	if (this->openStage(show)) return;

	static auto registered = false; // NOLINT
	auto* instance = GetModuleHandleW(nullptr);
	if (!registered) {
		WNDCLASSEXW cls {};
		cls.cbSize = sizeof(cls);
		cls.lpfnWndProc = &DefWindowProcW;
		cls.hInstance = instance;
		cls.hbrBackground = CreateSolidBrush(COVER_KEY);
		cls.lpszClassName = COVER_CLASS;
		registered = RegisterClassExW(&cls) != 0;
	}
	auto monitor = rects.monitor.adjusted(0, 1, 0, 0);
	this->cover = CreateWindowExW(
	    WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
	    COVER_CLASS,
	    L"",
	    WS_POPUP,
	    monitor.x(),
	    monitor.y(),
	    monitor.width(),
	    monitor.height(),
	    nullptr,
	    nullptr,
	    instance,
	    nullptr
	);
	if (this->cover == nullptr) return;
	this->coverOrigin = monitor.topLeft();
	SetLayeredWindowAttributes(this->cover, COVER_KEY, 255, LWA_COLORKEY);
	BOOL noTransitions = TRUE;
	DwmSetWindowAttribute(
	    this->cover,
	    DWMWA_TRANSITIONS_FORCEDISABLED,
	    &noTransitions,
	    sizeof(noTransitions)
	);

	QList<CoverThumb> thumbs;
	for (auto thumb: this->coverWindows(show)) {
		if (FAILED(DwmRegisterThumbnail(this->cover, thumb.hwnd, &thumb.thumbnail))) continue;
		if (thumb.level.now() != 0) thumb.shade = InactiveDim::shadeThumbnail(this->cover, thumb.level.now());
		thumbs.append(thumb);
	}
	{
		auto lock = std::lock_guard(this->slideMutex);
		this->coverThumbs = thumbs;
		this->layoutCover(QPointF(this->slideOffsetX, this->slideOffset), this->slideAlpha);
	}
	this->placeCover();
	if (!show) return;
	elevated::showWindow(this->cover, SW_SHOWNOACTIVATE);
	DwmFlush();
}

QList<Scratchpad::CoverThumb> Scratchpad::coverWindows(bool show) const {
	auto* tiling = TilingManager::active();
	const auto frames = tiling != nullptr ? tiling->specialFrames() : QHash<HWND, QRect>();
	auto* maximized = tiling != nullptr ? tiling->specialCoveringWindow() : nullptr;
	QList<HWND> stack;
	for (auto* hwnd = GetTopWindow(nullptr); hwnd != nullptr; hwnd = GetWindow(hwnd, GW_HWNDNEXT)) {
		if (this->containsWindow(hwnd) && IsWindowVisible(hwnd) && !IsIconic(hwnd)) stack.prepend(hwnd);
	}
	QList<CoverThumb> windows;
	auto* focus = this->focusCandidate();
	for (auto* hwnd: stack) {
		if (maximized != nullptr && hwnd != maximized->hwnd()
		    && !tiling->overSpecialCover(WindowTracker::instance()->windowFor(hwnd)))
			continue;
		QRect frame;
		if (!show && ((maximized != nullptr && hwnd == maximized->hwnd()) || !frames.contains(hwnd)))
			frame = DwindleScene::frameForDrag(hwnd);
		if (frame.isEmpty()) frame = frames.value(hwnd);
		if (frame.isEmpty()) {
			RECT bounds {};
			if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))))
				continue;
			frame = QRect(bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top)
			            .translated(0, -this->realOffset);
		}
		auto level = InactiveDim::levelOf(hwnd);
		if (show && hwnd == focus) level = level.toward(0);
		windows.append({.hwnd = hwnd, .frame = frame, .level = level});
	}
	return windows;
}

bool Scratchpad::prepareStage() {
	if (!SlideStage::wanted()) return false;
	const auto whole = monitorRects(this->mMonitor).monitor;
	if (whole.isEmpty()) return false;
	// One row short of the monitor, so that nothing takes it for a fullscreen window.
	const auto monitor = whole.adjusted(0, 1, 0, 0);
	const auto sources = SlideBackdrop::wallpaperSources(whole);
	// Only with xray is the wallpaper alone behind the blur.
	const auto still = hypr::optionValue(QStringLiteral("decoration:blur:xray")).toBool();
	if (this->stage.attached() && this->stageMonitor == monitor && this->stageSources == sources && this->stageStill == still) return true;

	this->outWindows.clear();
	this->stage.detach();
	if (!this->stageHost.create(monitor, sources, false, false)) return false;
	SetWindowPos(this->stageHost.window(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
	if (!this->stage.attach(this->stageHost.window(), this->stageHost.device(), this->stageHost.root(), this->stageHost.d3d(),
	                        monitor, sources, still))
	{
		this->stageHost.destroy();
		return false;
	}
	this->stageMonitor = monitor;
	this->stageSources = sources;
	this->stageStill = still;
	return true;
}

bool Scratchpad::openStage(bool show) {
	if (!this->prepareStage()) return false;
	auto* tracker = WindowTracker::instance();
	const auto monitor = monitorRects(this->mMonitor).monitor;
	const auto serial = ++this->stageSerial;
	auto* focus = this->focusCandidate();
	QSet<HWND> patched;
	{
		auto lock = std::lock_guard(this->slideMutex);
		patched = this->xrayBlurred;
	}
	QList<HWND> own {this->dim, this->stageHost.window()};
	for (const auto& entry: this->entries) {
		own.append(entry.hwnd);
		if (auto* blur = BlurLayer::instance()->floatBlurWindow(entry.hwnd)) own.append(blur);
	}
	// Everything under the special, from its topmost window down. With xray, the wallpaper alone.
	const auto sliding = this->coverWindows(show);
	const auto behind = this->stageStill || sliding.isEmpty() ? QList<blur::Behind> {} : blur::behind(sliding.last().hwnd, own, monitor);
	this->stage.setBackdrop(behind);
	std::vector<SlideStage::Window> windows;
	for (const auto& window: sliding) {
		SlideStage::Window entry {.source = window.hwnd, .desktop = serial, .rect = window.frame.translated(-this->stageMonitor.topLeft())};
		entry.radius = window.frame.contains(monitor) ? 0.0f : DwindleScene::cornerRadius(window.hwnd);
		auto* tracked = tracker->windowFor(window.hwnd);
		const auto itself = HyprBlur::wanted(tracked) && Scratchpad::blursItself(tracked);
		entry.blurred = itself || patched.contains(window.hwnd);
		entry.seesWindows = itself;
		if (itself) entry.veil = specialDimAlpha() / 255.0;
		auto opacity = DecorationManager::opacityOf(window.hwnd);
		if (show && tracked != nullptr && DecorationManager::instance()->fadesOpacity(window.hwnd)) {
			// The focus comes with it: its opacity goes there on the way.
			opacity = opacity.toward(static_cast<float>(DecorationManager::instance()->alphaFor(tracked, window.hwnd == focus)) / 255);
			if (opacity.start == 0) opacity.start = dimNowMs();
		}
		if (GetPropW(window.hwnd, L"qs.blur") == nullptr && tracked != nullptr) entry.alpha = opacity;
		else {
			// DWM's own blur puts the window's alpha into the copy: only what is missing is added.
			const auto alpha = static_cast<float>(thumbnailOpacity(window.hwnd, opacity.now(), 0)) / 255;
			entry.alpha = {.from = alpha, .to = alpha};
		}
		if (window.level.now() != 0 || window.level.to != 0) {
			entry.dim = window.level;
			if (entry.dim->start == 0) entry.dim->start = dimNowMs();
		}
		windows.push_back(entry);
	}
	this->stageWindows = std::move(windows);
	this->stageMotion = {.desktop = serial, .from = static_cast<double>(this->slideOffsetX), .to = static_cast<double>(this->slideOffsetX),
	                     .fromY = static_cast<double>(this->slideOffset), .toY = static_cast<double>(this->slideOffset),
	                     .alphaFrom = this->slideAlpha, .alphaTo = this->slideAlpha};
	this->cover = this->stageHost.window();
	this->coverOrigin = this->stageMonitor.topLeft();
	this->coverStaged.store(true);
	if (!this->syncCover()) {
		this->stageWindows.clear();
		this->coverStaged.store(false);
		this->cover = nullptr;
		return false;
	}
	auto* desktops = VirtualDesktops::instance();
	desktops->moveWindow(this->cover, desktops->currentIndex());
	this->placeCover();
	if (!show) return true;
	ShowWindow(this->cover, SW_SHOWNOACTIVATE);
	if (blur::cloaked(this->cover)) {
		qCWarning(logScratchpad) << "The special's stage stayed on another desktop; thumbnails this time";
		this->stageWindows.clear();
		this->outWindows.clear();
		this->coverStaged.store(false);
		this->cover = nullptr;
		this->stage.detach();
		this->stageHost.destroy();
		return false;
	}
	DwmFlush();
	return true;
}

bool Scratchpad::syncCover() {
	auto windows = this->outWindows;
	std::vector<SlideStage::Motion> motions;
	if (!this->outWindows.empty()) motions.push_back(this->outStageMotion);
	if (this->coverStaged.load()) {
		windows.insert(windows.end(), this->stageWindows.begin(), this->stageWindows.end());
		motions.push_back(this->stageMotion);
	}
	if (!motions.empty()) return this->stage.show(windows, motions);
	this->stageHost.hide();
	this->stage.clear();
	return true;
}

void Scratchpad::placeCover() {
	if (this->cover != nullptr) PanelStack::instance()->applyLayers(this->layerChain());
}

void Scratchpad::layoutCover(QPointF offset, float alpha) {
	layoutThumbs(this->coverThumbs, this->coverOrigin, offset, alpha);
	if (!this->xrayPatch.ready()) return;
	// The blurred wallpaper under each sliding copy, fading in and out with it.
	const auto origin = monitorRects(this->mMonitor).monitor.topLeft();
	const QPoint shift(static_cast<int>(std::lround(offset.x())), static_cast<int>(std::lround(offset.y())));
	std::vector<SlideBackdrop::Blur> blurs;
	for (const auto& thumb: this->coverThumbs) {
		if (!this->xrayBlurred.contains(thumb.hwnd)) continue;
		blurs.push_back({.window = thumb.hwnd, .rect = thumb.frame.translated(-origin).translated(shift), .opacity = alpha});
	}
	this->xrayPatch.setBlurs(blurs);
}

HyprWorkspaceMotion Scratchpad::specialMotion(bool in, double& ms, HyprBezier& curve) const {
	const auto& tree = LuaConfig::instance()->animations();
	const auto animation = tree.animation(in ? QStringLiteral("specialWorkspaceIn") : QStringLiteral("specialWorkspaceOut"));
	ms = animation.enabled ? animation.durationMs() : 0.0;
	curve = tree.bezier(animation.curve);
	const auto size = monitorRects(this->mMonitor).monitor.size();
	const auto gap = hypr::optionValue(QStringLiteral("general:gaps_workspaces")).toDouble();
	return hyprWorkspaceMotion(animation.style, QSizeF(size), gap, in, in, true);
}

void Scratchpad::layoutThumbs(const QList<CoverThumb>& thumbs, QPoint origin, QPointF offset, float alpha) {
	const auto shiftX = static_cast<int>(std::lround(offset.x()));
	const auto shift = static_cast<int>(std::lround(offset.y()));
	for (const auto& thumb: thumbs) {
		RECT window {};
		RECT bounds {};
		if (!GetWindowRect(thumb.hwnd, &window)
		    || FAILED(
		        DwmGetWindowAttribute(thumb.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))
		    ))
		{
			continue;
		}
		DWM_THUMBNAIL_PROPERTIES props {};
		props.dwFlags = DWM_TNP_RECTSOURCE | DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY
		              | DWM_TNP_SOURCECLIENTAREAONLY;
		props.rcSource = {
		    bounds.left - window.left,
		    bounds.top - window.top,
		    bounds.right - window.left,
		    bounds.bottom - window.top
		};
		auto dest = thumb.frame.translated(-origin).translated(shiftX, shift);
		props.rcDestination =
		    {dest.left(), dest.top(), dest.left() + dest.width(), dest.top() + dest.height()};
		// The window already carries its layered alpha into the thumbnail.
		props.opacity = thumbnailOpacity(thumb.hwnd, DecorationManager::opacityOf(thumb.hwnd).now() * alpha, 0);
		props.fVisible = TRUE;
		props.fSourceClientAreaOnly = FALSE;
		DwmUpdateThumbnailProperties(thumb.thumbnail, &props);
		if (thumb.shade == nullptr) continue;
		DWM_THUMBNAIL_PROPERTIES shade {};
		shade.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY;
		shade.opacity = static_cast<BYTE>(std::clamp(std::lround(thumb.level.now() * alpha * 255), 0L, 255L));
		shade.rcDestination = props.rcDestination;
		shade.fVisible = TRUE;
		DwmUpdateThumbnailProperties(thumb.shade, &shade);
	}
}

void Scratchpad::runSlide() {
	auto last = std::chrono::steady_clock::now();
	auto period = compositorRefreshMs();
	auto frames = 0;
	auto late = 0;
	double placing = 0;
	double worst = 0;
	while (!this->slideStop.load()) {
		do {
			waitForCompositorFrame();
		} while (!this->slideStop.load()
		         && std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - last)
		                    .count()
		                < period * 0.75);
		const auto now = std::chrono::steady_clock::now();
		if (frames++ > 0 && std::chrono::duration<double, std::milli>(now - last).count() > period * 1.5) ++late;
		last = now;

		auto lock = std::lock_guard(this->slideMutex);
		auto elapsed = std::chrono::duration<double, std::milli>(last - this->slideStart).count();
		auto progress = this->slideMs <= 0.0 ? 1.0 : std::clamp(elapsed / this->slideMs, 0.0, 1.0);
		auto eased = static_cast<double>(this->slideCurve.at(static_cast<float>(progress)));
		const auto offset = this->slideFrom + (this->slideTo - this->slideFrom) * eased;
		this->slideOffset = static_cast<int>(std::lround(offset.y()));
		this->slideOffsetX = static_cast<int>(std::lround(offset.x()));
		this->slideAlpha = static_cast<float>(this->slideAlphaFrom + (this->slideAlphaTo - this->slideAlphaFrom) * eased);
		if (!this->coverStaged.load()) this->layoutCover(offset, this->slideAlpha);
		if (this->dim != nullptr && this->slideSpan > 0) {
			this->dimAlpha = static_cast<int>(std::lround(specialDimAlpha() * std::clamp(this->slideAlpha, 0.F, 1.F)));
			SetLayeredWindowAttributes(this->dim, 0, static_cast<BYTE>(this->dimAlpha), LWA_ALPHA);
		}
		const auto spent = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - now).count();
		placing += spent;
		worst = std::max(worst, spent);

		if (progress >= 1.0 && !this->slideDoneSent) {
			this->slideDoneSent = true;
			qCInfo(logScratchpad).nospace() << "Special slid " << (this->slideIn ? "in" : "out") << (this->coverStaged.load() ? " on the stage: " : ": ")
			                                << frames << " frames, " << late << " late, placing " << placing / frames
			                                << " ms on average, worst " << worst << " ms";
			frames = 0;
			late = 0;
			placing = 0;
			worst = 0;
			QMetaObject::invokeMethod(this, &Scratchpad::onSlideDone, Qt::QueuedConnection);
		}
	}
}

void Scratchpad::onSlideDone() {
	bool in = false;
	{
		auto lock = std::lock_guard(this->slideMutex);
		if (!this->slideDoneSent) return;
		in = this->slideIn;
	}
	if (!in) {
		this->closeCover();
		if (this->dim != nullptr && this->dimTarget == 0) {
			this->dimAlpha = 0;
			elevated::showWindow(this->dim, SW_HIDE);
		}
		if (this->phase == ScratchpadPhase::Leaving) this->handle(ScratchpadEvent::Settled);
		return;
	}
	this->slideStop.store(true);
	if (this->slideWorker.joinable()) this->slideWorker.join();
	{
		auto lock = std::lock_guard(this->slideMutex);
		for (const auto& thumb: this->coverThumbs) {
			DWM_THUMBNAIL_PROPERTIES props {};
			props.dwFlags = DWM_TNP_VISIBLE;
			props.fVisible = FALSE;
			DwmUpdateThumbnailProperties(thumb.thumbnail, &props);
			if (thumb.shade != nullptr) DwmUpdateThumbnailProperties(thumb.shade, &props);
		}
	}
	this->jumpReal(0);
	{
		auto lock = std::lock_guard(this->slideMutex);
		this->slideOffset = 0;
		this->slideOffsetX = 0;
		this->slideAlpha = 1.F;
	}
	// The blur at rest is there before the stage, with its own, goes.
	if (this->coverStaged.load() && this->xrayPatch.ready()) this->placeXrayBlurs();
	if (this->coverStaged.load() && !this->stageStill) {
		this->landing = true;
		BlurLayer::instance()->settleNow();
		this->landing = false;
	}
	this->closeCover();
	this->handle(ScratchpadEvent::Settled);
	InactiveDim::instance()->comeBack();
}

void Scratchpad::startOutgoing() {
	this->finishOutgoing();
	if (TilingManager::active() == nullptr || this->entries.isEmpty()) return;
	if (!this->coverStaged.load()) {
		this->closeCover();
		this->openCover(false);
	}
	if (this->cover == nullptr) return;
	if (this->coverStaged.load()) {
		this->slideStop.store(true);
		if (this->slideWorker.joinable()) this->slideWorker.join();
		ShowWindow(this->cover, SW_SHOWNOACTIVATE);
		DwmFlush();
		const auto motion = this->specialMotion(false, this->outMs, this->outCurve);
		const auto p1 = this->outCurve.p1();
		const auto p2 = this->outCurve.p2();
		// It may be caught on its way in: it leaves from where it is.
		this->outStageMotion = {.desktop = this->stageMotion.desktop, .from = static_cast<double>(this->slideOffsetX), .to = motion.offsetTo.x(),
		                        .fromY = static_cast<double>(this->slideOffset), .toY = motion.offsetTo.y(),
		                        .alphaFrom = this->slideAlpha, .alphaTo = motion.alphaTo,
		                        .start = SlideStage::ticks(std::chrono::steady_clock::now()), .seconds = this->outMs / 1000.0,
		                        .curve = {.x1 = p1.x(), .y1 = p1.y(), .x2 = p2.x(), .y2 = p2.y()}};
		this->outWindows = std::exchange(this->stageWindows, {});
		this->slideDoneSent = false;
		this->coverStaged.store(false);
		this->cover = nullptr;
		this->syncCover();
		QTimer::singleShot(static_cast<int>(std::ceil(this->outMs)) + 1, this, [this, leaving = this->outStageMotion.desktop] {
			if (!this->outWindows.empty() && this->outStageMotion.desktop == leaving) this->finishOutgoing();
		});
		return;
	}
	{
		auto lock = std::lock_guard(this->slideMutex);
		this->outCover = std::exchange(this->cover, nullptr);
		this->outThumbs = std::exchange(this->coverThumbs, {});
		this->outOrigin = this->coverOrigin;
	}
	this->outMotion = this->specialMotion(false, this->outMs, this->outCurve);
	elevated::showWindow(this->outCover, SW_SHOWNOACTIVATE);
	DwmFlush();
	this->outStop.store(false);
	this->outWorker = std::thread(&Scratchpad::runOutgoing, this);
}

void Scratchpad::runOutgoing() {
	const auto start = std::chrono::steady_clock::now();
	auto last = start;
	const auto period = compositorRefreshMs();
	while (!this->outStop.load()) {
		do {
			waitForCompositorFrame();
		} while (!this->outStop.load()
		         && std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - last).count()
		                < period * 0.75);
		last = std::chrono::steady_clock::now();
		const auto elapsed = std::chrono::duration<double, std::milli>(last - start).count();
		const auto progress = this->outMs <= 0.0 ? 1.0 : std::clamp(elapsed / this->outMs, 0.0, 1.0);
		const auto eased = static_cast<double>(this->outCurve.at(static_cast<float>(progress)));
		const auto& motion = this->outMotion;
		layoutThumbs(
		    this->outThumbs,
		    this->outOrigin,
		    motion.offsetFrom + (motion.offsetTo - motion.offsetFrom) * eased,
		    static_cast<float>(motion.alphaFrom + (motion.alphaTo - motion.alphaFrom) * eased)
		);
		if (progress >= 1.0) {
			QMetaObject::invokeMethod(this, &Scratchpad::finishOutgoing, Qt::QueuedConnection);
			return;
		}
	}
}

void Scratchpad::finishOutgoing() {
	this->outStop.store(true);
	if (this->outWorker.joinable()) this->outWorker.join();
	for (const auto& thumb: this->outThumbs) {
		DwmUnregisterThumbnail(thumb.thumbnail);
		if (thumb.shade != nullptr) DwmUnregisterThumbnail(thumb.shade);
	}
	this->outThumbs.clear();
	if (!this->outWindows.empty()) {
		this->outWindows.clear();
		this->syncCover();
	}
	if (this->outCover != nullptr) {
		DestroyWindow(this->outCover);
		this->outCover = nullptr;
	}
}

void Scratchpad::closeCover() {
	this->slideStop.store(true);
	if (this->slideWorker.joinable()) this->slideWorker.join();
	auto lock = std::lock_guard(this->slideMutex);
	for (const auto& thumb: this->coverThumbs) {
		DwmUnregisterThumbnail(thumb.thumbnail);
		if (thumb.shade != nullptr) DwmUnregisterThumbnail(thumb.shade);
	}
	this->coverThumbs.clear();
	this->slideDoneSent = false;
	if (this->coverStaged.exchange(false)) {
		this->cover = nullptr;
		this->stageWindows.clear();
		this->syncCover();
		return;
	}
	if (this->cover != nullptr) {
		DestroyWindow(this->cover);
		this->cover = nullptr;
	}
}

void Scratchpad::finishHide() {
	// Their blur goes before the windows do.
	if (SlideStage::wanted()) BlurLayer::instance()->updateNow();
	this->hideXrayPatch();
	this->slideGeneration++;
	this->rememberFloating();
	this->closeCover();
	this->dimTimer.stop();
	this->dimTarget = 0;
	this->dimAlpha = 0;
	if (this->dim != nullptr) {
		SetLayeredWindowAttributes(this->dim, 0, 0, LWA_ALPHA);
		elevated::showWindow(this->dim, SW_HIDE);
	}
	this->openedDesktop = -1;
	this->orderTimer.stop();
	this->dropLifted();
	this->focusBelow();
	for (auto& entry: this->entries) this->park(entry);
	this->relayout();
	this->slideOffset = 0;
	this->slideOffsetX = 0;
	this->slideAlpha = 0.F;
	this->moveReal(0);
	emit this->shownChanged();
}

void Scratchpad::park(Entry& entry) {
	if (!IsWindow(entry.hwnd)) return;

	if (IsZoomed(entry.hwnd)) elevated::showWindowAsync(entry.hwnd, SW_SHOWNOACTIVATE);
	auto position = parkPosition();
	elevated::setWindowPos(
	    entry.hwnd,
	    HWND_NOTOPMOST,
	    position.x(),
	    position.y(),
	    0,
	    0,
	    SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS
	);
}

void Scratchpad::relayout() {
	auto* tiling = TilingManager::active();
	for (auto& entry: this->entries) {
		if (!IsWindow(entry.hwnd)) continue;
		if (this->shown()) {
			if (IsZoomed(entry.hwnd)) elevated::showWindowAsync(entry.hwnd, SW_SHOWNOACTIVATE);
		}
		if (tiling != nullptr) tiling->markWindow(entry.window);
	}

	if (tiling != nullptr) {
		this->order();
		return;
	}
	if (!this->shown()) return;
	auto work = monitorRects(this->mMonitor).work;
	auto size = QSize(work.width() * 4 / 5, work.height() * 17 / 20);
	auto rect = QRect(work.center() - QPoint(size.width() / 2, size.height() / 2), size);
	for (auto& entry: this->entries) {
		if (!IsWindow(entry.hwnd)) continue;
		placeAt(entry.hwnd, HWND_TOPMOST, rect);
	}
	this->order();
}

HWND Scratchpad::focusCandidate() const {
	if (auto* tiling = TilingManager::active()) {
		if (auto* fullscreen = tiling->specialFullscreenWindow()) return fullscreen->hwnd();
		if (auto* maximized = tiling->specialMaximizedWindow()) return maximized->hwnd();
	}
	return this->entries.isEmpty() ? nullptr : this->entries.last().hwnd;
}

void Scratchpad::showDim() {
	if (this->dim == nullptr) {
		static auto registered = false; // NOLINT
		auto* instance = GetModuleHandleW(nullptr);
		if (!registered) {
			WNDCLASSEXW cls {};
			cls.cbSize = sizeof(cls);
			cls.lpfnWndProc = &Scratchpad::dimProc;
			cls.hInstance = instance;
			cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
			cls.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
			cls.lpszClassName = DIM_CLASS;
			registered = RegisterClassExW(&cls) != 0;
		}
		this->dim = CreateWindowExW(
		    WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
		    DIM_CLASS,
		    L"",
		    WS_POPUP,
		    0,
		    0,
		    0,
		    0,
		    nullptr,
		    nullptr,
		    instance,
		    nullptr
		);
		if (this->dim == nullptr) {
			qCWarning(logScratchpad) << "Couldn't create the dim window:" << GetLastError();
			return;
		}
		SetLayeredWindowAttributes(this->dim, 0, 0, LWA_ALPHA);
	}

	auto* desktops = VirtualDesktops::instance();
	desktops->moveWindow(this->dim, desktops->currentIndex());
	this->placeDim();
	this->dimTarget = specialDimAlpha();
	if (this->slideDrivesDim()) this->dimTimer.stop();
	else this->dimTimer.start();
}

void Scratchpad::placeDim() {
	auto area = monitorRects(this->mMonitor).monitor;
	if (this->dim == nullptr || area.isEmpty()) return;

	elevated::setWindowPos(
	    this->dim,
	    nullptr,
	    area.x(),
	    area.y(),
	    area.width(),
	    area.height(),
	    SWP_NOZORDER | SWP_NOACTIVATE
	);
	auto chain = this->layerChain();
	if (!chain.contains(this->dim)) chain.append(this->dim);
	PanelStack::instance()->applyLayers(chain);
	elevated::showWindow(this->dim, SW_SHOWNOACTIVATE);
	this->order();
}

void Scratchpad::hideDim() {
	if (this->dim == nullptr) return;
	this->dimTarget = 0;
	if (this->slideDrivesDim()) this->dimTimer.stop();
	else this->dimTimer.start();
}

bool Scratchpad::slideDrivesDim() const {
	return TilingManager::active() != nullptr && !this->entries.isEmpty();
}

void Scratchpad::stepDim() {
	if (this->dim == nullptr) {
		this->dimTimer.stop();
		return;
	}

	if (this->dimAlpha < this->dimTarget) {
		this->dimAlpha = qMin(this->dimTarget, this->dimAlpha + DIM_STEP);
	} else {
		this->dimAlpha = qMax(this->dimTarget, this->dimAlpha - DIM_STEP);
	}
	SetLayeredWindowAttributes(this->dim, 0, static_cast<BYTE>(this->dimAlpha), LWA_ALPHA);
	InactiveDim::instance()->refreshSoon();

	if (this->dimAlpha == this->dimTarget) {
		this->dimTimer.stop();
		if (this->dimAlpha == 0) elevated::showWindow(this->dim, SW_HIDE);
	}
}

LRESULT CALLBACK Scratchpad::dimProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
	switch (msg) {
	case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
	case WM_LBUTTONDOWN:
	case WM_RBUTTONDOWN:
	case WM_MBUTTONDOWN:
		QMetaObject::invokeMethod(
		    Scratchpad::instance(),
		    [] { Scratchpad::instance()->handle(ScratchpadEvent::Hide, QStringLiteral("a click outside its windows")); },
		    Qt::QueuedConnection
		);
		return 0;
	default: return DefWindowProcW(hwnd, msg, wparam, lparam);
	}
}

void Scratchpad::onWindowAdded(TrackedWindow* window) {
	if (const auto rule = LuaConfig::instance()->workspaceRuleFor(window); !rule.isEmpty()) {
		Dispatcher::instance()->applyWorkspaceRule(window, window->preexisting() ? rule + QStringLiteral(" silent") : rule);
		return;
	}
	if (window->preexisting()) return;
	if (this->shown()) this->add(window, false, this->mActive);
}

void Scratchpad::onWindowRemoved(TrackedWindow* window) {
	this->removeStashed(window, false);
	for (auto i = this->entries.size() - 1; i >= 0; i--) {
		const auto& entry = this->entries[i];
		if (entry.window != window) continue;
		release(entry.hwnd, entry.rect);
		this->entries.removeAt(i);
	}
	this->prune();
	if (this->shown() && this->entries.isEmpty()) {
		this->handle(ScratchpadEvent::Hide, QStringLiteral("its last window closed"));
		return;
	}
	this->relayout();
	if (!this->shown()) return;

	this->shownAt = GetTickCount64();
	QTimer::singleShot(0, this, [this]() {
		if (!this->shown() || this->entries.isEmpty()) return;
		auto* active = WindowTracker::instance()->activeWindow();
		if (active != nullptr && this->contains(active)) return;
		if (auto* focus = this->focusCandidate()) forceForegroundWindow(focus);
	});
}

void Scratchpad::onActiveWindowChanged() {
	if (!this->shown() || GetTickCount64() - this->shownAt < FOCUS_GRACE_MS) return;
	auto* active = WindowTracker::instance()->activeWindow();
	if (active == nullptr || this->contains(active)) return;
	if ((GetWindowLongPtrW(active->hwnd(), GWL_EXSTYLE) & WS_EX_TOPMOST) != 0
	    && VirtualDesktops::instance()->isWindowPinned(active->hwnd()))
		return;
	POINT cursor {};
	GetCursorPos(&cursor);
	this->handle(
	    ScratchpadEvent::Hide,
	    QStringLiteral("the focus went to %1 %2, cursor at %3,%4")
	        .arg(reinterpret_cast<quintptr>(active->hwnd()), 0, 16)
	        .arg(active->appId())
	        .arg(cursor.x)
	        .arg(cursor.y)
	);
}

void Scratchpad::releaseAll() {
	this->dimTimer.stop();
	if (this->dim != nullptr) DestroyWindow(this->dim);
	this->dim = nullptr;

	for (auto& entry: this->entries) {
		if (!IsWindow(entry.hwnd)) continue;
		if (!entry.rect.isEmpty()) placeAt(entry.hwnd, HWND_NOTOPMOST, entry.rect);
		VirtualDesktops::instance()->pinWindow(entry.hwnd, false);
		forget(entry.hwnd);
	}
	this->entries.clear();
	for (auto& list: this->stashed) {
		for (auto& entry: list) {
			if (!IsWindow(entry.hwnd)) continue;
			if (!entry.rect.isEmpty()) placeAt(entry.hwnd, HWND_NOTOPMOST, entry.rect);
			VirtualDesktops::instance()->pinWindow(entry.hwnd, false);
			forget(entry.hwnd);
		}
	}
	this->stashed.clear();
}

void Scratchpad::prune() {
	for (auto i = this->entries.size() - 1; i >= 0; i--) {
		const auto& entry = this->entries[i];
		if (entry.window != nullptr && IsWindow(entry.hwnd)) continue;
		release(entry.hwnd, entry.rect);
		this->entries.removeAt(i);
	}
	for (auto& list: this->stashed) {
		for (auto i = list.size() - 1; i >= 0; i--) {
			const auto& entry = list[i];
			if (entry.window != nullptr && IsWindow(entry.hwnd)) continue;
			release(entry.hwnd, entry.rect);
			list.removeAt(i);
		}
	}
}

void Scratchpad::restoreForCrash() {
	for (auto& slot: gCrashSlots) {
		auto* hwnd = slot.hwnd.exchange(nullptr);
		if (hwnd == nullptr || !IsWindow(hwnd)) continue;
		auto rect = unpackRect(slot.rect.load());
		if (!rect.isEmpty()) placeAt(hwnd, HWND_NOTOPMOST, rect);
	}
}

}
