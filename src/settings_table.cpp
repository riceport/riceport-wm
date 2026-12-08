#include "settings_table.hpp"

#include <qcolor.h>
#include <qlist.h>
#include <qobject.h>
#include <qstring.h>
#include <qvariant.h>

#include "desktop_trimmer.hpp"
#include "hypr_blur.hpp"
#include "inactive_dim.hpp"
#include "window_decorations.hpp"
#include "window_manager.hpp"
#include "window_rules.hpp"

namespace qs::windows {

namespace {

template <typename Object, typename Signal>
std::function<void(QObject*, std::function<void()>)> on(Object* object, Signal signal) {
	return [object, signal](QObject* context, std::function<void()> changed) {
		QObject::connect(object, signal, context, std::move(changed));
	};
}

QVariant fromColor(const QColor& color) { return color.name(QColor::HexArgb); }

QList<SettingEntry> windowManagerEntries() {
	auto* d = DecorationManager::instance();
	auto* w = WorkspaceBehavior::instance();

	// clang-format off
	return {
	    {"wm.borders", [d] { return QVariant(d->borders()); }, on(d, &DecorationManager::bordersChanged)},
	    {"wm.activeBorderColor", [d] { return fromColor(d->activeColor()); }, on(d, &DecorationManager::activeColorChanged)},
	    {"wm.inactiveBorderColor", [d] { return fromColor(d->inactiveColor()); }, on(d, &DecorationManager::inactiveColorChanged)},
	    {"wm.corners", [d] { return QVariant(d->corners()); }, on(d, &DecorationManager::cornersChanged)},
	    {"wm.cornerRadius", [d] { return QVariant(d->cornerRadius()); }, on(d, &DecorationManager::cornerRadiusChanged)},
	    {"wm.activeOpacity", [d] { return QVariant(d->activeOpacity()); }, on(d, &DecorationManager::activeOpacityChanged)},
	    {"wm.titleBars", [d] { return QVariant(d->titleBars()); }, on(d, &DecorationManager::titleBarsChanged)},
	    {"wm.inactiveOpacity", [d] { return QVariant(d->inactiveOpacity()); }, on(d, &DecorationManager::inactiveOpacityChanged)},
	    {"wm.workspaceBackAndForth", [w] { return QVariant(w->backAndForth()); }, on(w, &WorkspaceBehavior::backAndForthChanged)},
	    {"wm.warpOnChangeWorkspace", [w] { return QVariant(w->warpOnChange()); }, on(w, &WorkspaceBehavior::warpOnChangeChanged)},
	    {"wm.hideDesktopPopup", [w] { return QVariant(w->hideSwitchPopup()); }, on(w, &WorkspaceBehavior::hideSwitchPopupChanged)},
	    {"wm.removeEmptyDesktops", [] { return QVariant(DesktopTrimmer::instance()->enabled()); }, on(DesktopTrimmer::instance(), &DesktopTrimmer::enabledChanged)},
	    {"wm.windowRules", [] { return QVariant(WindowRules::instance()->enabled()); }, on(WindowRules::instance(), &WindowRules::enabledChanged)},
	    {"wm.dimInactive", [] { return QVariant(InactiveDim::instance()->enabled()); }, on(InactiveDim::instance(), &InactiveDim::enabledChanged)},
	};
	// clang-format on
}

} // namespace

QList<SettingEntry> settingEntries(const QString& group) {
	if (group == QStringLiteral("wm")) return windowManagerEntries();
	if (group == QStringLiteral("blur")) {
		return {{"blur.options", [] { return QVariant(HyprBlur::options()); }, on(HyprBlur::instance(), &HyprBlur::changed)}};
	}
	return {};
}

} // namespace qs::windows
