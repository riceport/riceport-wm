#include "hypr_blur.hpp"

#include <array>

#include <qstring.h>
#include <qtimer.h>

#include "blur_layer.hpp"
#include "hypr_options.hpp"
#include "hypr_window_rules.hpp"
#include "lua_config.hpp"
#include "util.hpp"
#include "window_tracker.hpp"

namespace qs::windows {

namespace {

constexpr std::array KEYS {
    "enabled",
    "size",
    "passes",
    "noise",
    "contrast",
    "brightness",
    "vibrancy",
    "vibrancy_darkness",
    "xray",
    "ignore_opacity",
    "new_optimizations",
    "special",
    "popups",
    "popups_ignorealpha",
};

} // namespace

HyprBlur* HyprBlur::instance() {
	static auto* blur = new HyprBlur(); // NOLINT
	return blur;
}

QVariantMap HyprBlur::options() {
	QVariantMap map;
	for (const auto* key: KEYS) {
		map.insert(QString::fromLatin1(key), hypr::optionValue(QStringLiteral("decoration:blur:") + QString::fromLatin1(key)));
	}
	return map;
}

bool HyprBlur::behind(TrackedWindow* window) {
	return !hyprRuleEnabled(LuaConfig::instance()->ruleEffectFor(window, QStringLiteral("no_blur")));
}

bool HyprBlur::wanted(TrackedWindow* window) {
	return window != nullptr && hypr::optionValue(QStringLiteral("decoration:blur:enabled")).toBool()
	    && !window->fullscreen() && HyprBlur::behind(window);
}

bool HyprBlur::drawnElsewhere(HWND hwnd) const {
	if (this->elsewhere.contains(hwnd)) return true;
	auto* tracker = WindowTracker::instance();
	return tracker != nullptr && BlurLayer::draws(tracker->windowFor(hwnd));
}

void HyprBlur::setDrawnElsewhere(HWND hwnd, bool elsewhere) {
	if (elsewhere == this->elsewhere.contains(hwnd)) return;
	if (elsewhere) this->elsewhere.insert(hwnd);
	else this->elsewhere.remove(hwnd);
	if (auto* tracker = WindowTracker::instance()) this->sync(tracker->windowFor(hwnd));
}

void HyprBlur::notifyChanged() {
	if (this->pending) return;
	this->pending = true;
	QTimer::singleShot(0, this, [this] {
		this->pending = false;
		this->follow();
		this->syncAll();
		emit this->changed();
	});
}

void HyprBlur::follow() {
	auto* tracker = WindowTracker::instance();
	if (this->following || tracker == nullptr) return;
	this->following = true;
	auto watch = [this](TrackedWindow* window) {
		QObject::connect(window, &TrackedWindow::titleChanged, this, [this, window] { this->sync(window); });
		QObject::connect(window, &TrackedWindow::fullscreenChanged, this, [this, window] { this->sync(window); });
		this->sync(window);
	};
	QObject::connect(tracker, &WindowTracker::windowAdded, this, watch);
	for (auto* window: tracker->windows()) watch(window);
	BlurLayer::instance();
}

void HyprBlur::syncAll() {
	auto* tracker = WindowTracker::instance();
	if (tracker == nullptr) return;
	for (auto* window: tracker->windows()) this->sync(window);
}

void HyprBlur::sync(TrackedWindow* window) {
	if (window == nullptr) return;
	auto* hwnd = window->hwnd();
	if (!IsWindow(hwnd) || (isOwnProcessWindow(hwnd) && !isShellAppWindow(hwnd))) return;
	const auto wanted = HyprBlur::wanted(window) && !this->elsewhere.contains(hwnd) && !BlurLayer::draws(window);
	const auto marked = GetPropW(hwnd, L"qs.blur") != nullptr;
	if (wanted == marked) return;
	if (wanted) {
		if (!SetPropW(hwnd, L"qs.blur", reinterpret_cast<HANDLE>(1))) return;
	} else {
		RemovePropW(hwnd, L"qs.blur");
	}
	SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
	             SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE
	                 | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
}

} // namespace qs::windows
