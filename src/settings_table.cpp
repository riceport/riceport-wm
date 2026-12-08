#include "settings_table.hpp"

#include <qcolor.h>
#include <qlist.h>
#include <qobject.h>
#include <qstring.h>
#include <qstringlist.h>
#include <qvariant.h>

#include "desktop_trimmer.hpp"
#include "hypr_blur.hpp"
#include "inactive_dim.hpp"
#include "super_drag.hpp"
#include "tiling.hpp"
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

QVariant fromDoubles(const QList<double>& values) {
	QVariantList list;
	for (auto value: values) list.append(value);
	return list;
}

QList<double> toDoubles(const QVariant& value) {
	QList<double> list;
	for (const auto& item: value.toList()) list.append(item.toDouble());
	return list;
}

QVariant fromColor(const QColor& color) { return color.name(QColor::HexArgb); }

QList<SettingEntry> tilingEntries() {
	auto* t = TilingManager::instance();

	// clang-format off
	return {
	    {"tiling.enabled", [t] { return QVariant(t->enabled()); }, [t](const QVariant& v) { t->setEnabled(v.toBool()); }, on(t, &TilingManager::enabledChanged)},
	    {"tiling.suppressWindowShadows", [t] { return QVariant(t->suppressWindowShadows()); }, [t](const QVariant& v) { t->setSuppressWindowShadows(v.toBool()); }, on(t, &TilingManager::suppressWindowShadowsChanged)},
	    {"tiling.animateMoves", [t] { return QVariant(t->animateMoves()); }, [t](const QVariant& v) { t->setAnimateMoves(v.toBool()); }, on(t, &TilingManager::animateMovesChanged)},
	    {"tiling.environmentChanging", [t] { return QVariant(t->environmentChanging()); }, [t](const QVariant& v) { t->setEnvironmentChanging(v.toBool()); }, {}},
	    {"tiling.gapsIn", [t] { return QVariant(t->gapsIn()); }, [t](const QVariant& v) { t->setGapsIn(v.toInt()); }, on(t, &TilingManager::gapsInChanged)},
	    {"tiling.gapsOut", [t] { return QVariant(t->gapsOut()); }, [t](const QVariant& v) { t->setGapsOut(v.toInt()); }, on(t, &TilingManager::gapsOutChanged)},
	    {"tiling.preserveSplit", [t] { return QVariant(t->preserveSplit()); }, [t](const QVariant& v) { t->setPreserveSplit(v.toBool()); }, on(t, &TilingManager::preserveSplitChanged)},
	    {"tiling.excluded", [t] { return QVariant(t->excluded()); }, [t](const QVariant& v) { t->setExcluded(v.toStringList()); }, on(t, &TilingManager::excludedChanged)},
	    {"tiling.fullscreenScreens", [t] { return QVariant(t->fullscreenScreens()); }, {}, on(t, &TilingManager::fullscreenScreensChanged)},
	    {"tiling.layout", [t] { return QVariant(t->layout()); }, [t](const QVariant& v) { t->setLayout(v.toString()); }, on(t, &TilingManager::layoutChanged)},
	    {"tiling.smartSplit", [t] { return QVariant(t->smartSplit()); }, [t](const QVariant& v) { t->setSmartSplit(v.toBool()); }, on(t, &TilingManager::smartSplitChanged)},
	    {"tiling.forceSplit", [t] { return QVariant(t->forceSplit()); }, [t](const QVariant& v) { t->setForceSplit(v.toInt()); }, on(t, &TilingManager::forceSplitChanged)},
	    {"tiling.defaultSplitRatio", [t] { return QVariant(t->defaultSplitRatio()); }, [t](const QVariant& v) { t->setDefaultSplitRatio(v.toDouble()); }, on(t, &TilingManager::defaultSplitRatioChanged)},
	    {"tiling.masterNewStatus", [t] { return QVariant(t->masterNewStatus()); }, [t](const QVariant& v) { t->setMasterNewStatus(v.toString()); }, on(t, &TilingManager::masterNewStatusChanged)},
	    {"tiling.masterNewOnTop", [t] { return QVariant(t->masterNewOnTop()); }, [t](const QVariant& v) { t->setMasterNewOnTop(v.toBool()); }, on(t, &TilingManager::masterNewOnTopChanged)},
	    {"tiling.masterOrientation", [t] { return QVariant(t->masterOrientation()); }, [t](const QVariant& v) { t->setMasterOrientation(v.toString()); }, on(t, &TilingManager::masterOrientationChanged)},
	    {"tiling.masterFactor", [t] { return QVariant(t->masterFactor()); }, [t](const QVariant& v) { t->setMasterFactor(v.toDouble()); }, on(t, &TilingManager::masterFactorChanged)},
	    {"tiling.scrollingColumnWidth", [t] { return QVariant(t->scrollingColumnWidth()); }, [t](const QVariant& v) { t->setScrollingColumnWidth(v.toDouble()); }, on(t, &TilingManager::scrollingColumnWidthChanged)},
	    {"tiling.scrollingPresets", [t] { return fromDoubles(t->scrollingPresets()); }, [t](const QVariant& v) { t->setScrollingPresets(toDoubles(v)); }, on(t, &TilingManager::scrollingPresetsChanged)},
	    {"tiling.scrollingCenter", [t] { return QVariant(t->scrollingCenter()); }, [t](const QVariant& v) { t->setScrollingCenter(v.toString()); }, on(t, &TilingManager::scrollingCenterChanged)},
	};
	// clang-format on
}

QList<SettingEntry> superDragEntries() {
	auto* s = SuperDragManager::instance();

	// clang-format off
	return {
	    {"superDrag.enabled", [s] { return QVariant(s->enabled()); }, [s](const QVariant& v) { s->setEnabled(v.toBool()); }, on(s, &SuperDragManager::enabledChanged)},
	    {"superDrag.focusFollowsMouse", [s] { return QVariant(s->focusFollowsMouse()); }, [s](const QVariant& v) { s->setFocusFollowsMouse(v.toBool()); }, on(s, &SuperDragManager::focusFollowsMouseChanged)},
	};
	// clang-format on
}

QList<SettingEntry> windowManagerEntries() {
	auto* d = DecorationManager::instance();
	auto* w = WorkspaceBehavior::instance();

	// clang-format off
	return {
	    {"wm.borders", [d] { return QVariant(d->borders()); }, [d](const QVariant& v) { d->setBorders(v.toString()); }, on(d, &DecorationManager::bordersChanged)},
	    {"wm.activeBorderColor", [d] { return fromColor(d->activeColor()); }, [d](const QVariant& v) { d->setActiveColor(QColor(v.toString())); }, on(d, &DecorationManager::activeColorChanged)},
	    {"wm.inactiveBorderColor", [d] { return fromColor(d->inactiveColor()); }, [d](const QVariant& v) { d->setInactiveColor(QColor(v.toString())); }, on(d, &DecorationManager::inactiveColorChanged)},
	    {"wm.corners", [d] { return QVariant(d->corners()); }, [d](const QVariant& v) { d->setCorners(v.toString()); }, on(d, &DecorationManager::cornersChanged)},
	    {"wm.cornerRadius", [d] { return QVariant(d->cornerRadius()); }, [d](const QVariant& v) { d->setCornerRadius(v.toInt()); }, on(d, &DecorationManager::cornerRadiusChanged)},
	    {"wm.activeOpacity", [d] { return QVariant(d->activeOpacity()); }, [d](const QVariant& v) { d->setActiveOpacity(v.toDouble()); }, on(d, &DecorationManager::activeOpacityChanged)},
	    {"wm.titleBars", [d] { return QVariant(d->titleBars()); }, [d](const QVariant& v) { d->setTitleBars(v.toBool()); }, on(d, &DecorationManager::titleBarsChanged)},
	    {"wm.inactiveOpacity", [d] { return QVariant(d->inactiveOpacity()); }, [d](const QVariant& v) { d->setInactiveOpacity(v.toDouble()); }, on(d, &DecorationManager::inactiveOpacityChanged)},
	    {"wm.workspaceBackAndForth", [w] { return QVariant(w->backAndForth()); }, [w](const QVariant& v) { w->setBackAndForth(v.toBool()); }, on(w, &WorkspaceBehavior::backAndForthChanged)},
	    {"wm.warpOnChangeWorkspace", [w] { return QVariant(w->warpOnChange()); }, [w](const QVariant& v) { w->setWarpOnChange(v.toInt()); }, on(w, &WorkspaceBehavior::warpOnChangeChanged)},
	    {"wm.hideDesktopPopup", [w] { return QVariant(w->hideSwitchPopup()); }, [w](const QVariant& v) { w->setHideSwitchPopup(v.toBool()); }, on(w, &WorkspaceBehavior::hideSwitchPopupChanged)},
	    {"wm.removeEmptyDesktops", [] { return QVariant(DesktopTrimmer::instance()->enabled()); }, [](const QVariant& v) { DesktopTrimmer::instance()->setEnabled(v.toBool()); }, on(DesktopTrimmer::instance(), &DesktopTrimmer::enabledChanged)},
	    {"wm.windowRules", [] { return QVariant(WindowRules::instance()->enabled()); }, [](const QVariant& v) { WindowRules::instance()->setEnabled(v.toBool()); }, on(WindowRules::instance(), &WindowRules::enabledChanged)},
	    {"wm.dimInactive", [] { return QVariant(InactiveDim::instance()->enabled()); }, [](const QVariant& v) { InactiveDim::instance()->setEnabled(v.toBool()); }, on(InactiveDim::instance(), &InactiveDim::enabledChanged)},
	};
	// clang-format on
}

} // namespace

QList<SettingEntry> settingEntries(const QString& group) {
	if (group == QStringLiteral("tiling")) return tilingEntries();
	if (group == QStringLiteral("superDrag")) return superDragEntries();
	if (group == QStringLiteral("wm")) return windowManagerEntries();
	if (group == QStringLiteral("blur")) {
		return {{"blur.options", [] { return QVariant(HyprBlur::options()); }, {}, on(HyprBlur::instance(), &HyprBlur::changed)}};
	}
	if (group == QStringLiteral("support")) {
		return {{"support.decorations", [] { return QVariant(DecorationManager::supported()); }, {}, {}}};
	}
	return {};
}

} // namespace qs::windows
