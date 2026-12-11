#include "hypr_options.hpp"
#include "hypr_animations.hpp"
#include "hypr_blur.hpp"
#include "lua_config.hpp"

#include <functional>
#include <utility>

#include <qcolor.h>
#include <qhash.h>
#include <qjsondocument.h>
#include <qjsonobject.h>
#include <qstring.h>
#include <qstringlist.h>
#include <qvariant.h>

#include "inactive_dim.hpp"
#include "tiling.hpp"
#include "window_decorations.hpp"
#include "focus_shadow.hpp"

namespace qs::windows::hypr {

namespace {

enum class Kind : quint8 { Int, Float, String, Bool, Gaps, Color };

struct Option {
	Kind kind = Kind::Int;
	QVariant value;
	bool set = false;
	std::function<void(const QVariant&)> apply;
	std::function<QVariant()> current;
	QVariant original;
};

int& workspaceGap() {
	static int gap = 0;
	return gap;
}

double& specialDim() {
	static double dim = 0.2;
	return dim;
}

QHash<QString, Option>& options() {
	static QHash<QString, Option> table = [] {
		auto* t = TilingManager::instance();
		auto* d = DecorationManager::instance();
		QHash<QString, Option> o;
		auto add = [&o](const QString& name, Kind kind, QVariant value, std::function<void(const QVariant&)> apply = {},
		                std::function<QVariant()> current = {}) {
			o.insert(name, {.kind = kind, .value = std::move(value), .apply = std::move(apply), .current = std::move(current)});
		};

		add("general:layout", Kind::String, "dwindle", [t](const QVariant& v) { t->setLayout(v.toString()); }, [t] { return QVariant(t->layout()); });
		add("general:gaps_in", Kind::Gaps, 5, [t](const QVariant& v) { t->setGapsIn(v.toInt()); }, [t] { return QVariant(t->gapsIn()); });
		add("general:gaps_out", Kind::Gaps, 20, [t](const QVariant& v) { t->setGapsOut(v.toInt()); }, [t] { return QVariant(t->gapsOut()); });
		add("general:gaps_workspaces", Kind::Int, 0, [](const QVariant& v) { workspaceGap() = v.toInt(); }, [] { return QVariant(workspaceGap()); });
		add("general:border_size", Kind::Int, 1);
		add("general:col.active_border", Kind::Color, {}, [d](const QVariant& v) { d->setActiveColor(QColor(v.toString())); }, [d] { return QVariant(d->activeColor().name(QColor::HexArgb)); });
		add("general:col.inactive_border", Kind::Color, {}, [d](const QVariant& v) { d->setInactiveColor(QColor(v.toString())); }, [d] { return QVariant(d->inactiveColor().name(QColor::HexArgb)); });
		add("general:allow_tearing", Kind::Bool, false);
		add("general:resize_on_border", Kind::Bool, false);
		add("decoration:rounding", Kind::Int, 0, [d](const QVariant& v) { d->setCornerRadius(v.toInt()); }, [d] { return QVariant(d->cornerRadius()); });
		add("decoration:active_opacity", Kind::Float, 1.0, [d](const QVariant& v) { d->setActiveOpacity(v.toDouble()); }, [d] { return QVariant(d->activeOpacity()); });
		add("decoration:inactive_opacity", Kind::Float, 1.0, [d](const QVariant& v) { d->setInactiveOpacity(v.toDouble()); }, [d] { return QVariant(d->inactiveOpacity()); });
		add("decoration:dim_inactive", Kind::Bool, false, [](const QVariant& v) { InactiveDim::instance()->setEnabled(v.toBool()); }, [] { return QVariant(InactiveDim::instance()->enabled()); });
		add("decoration:dim_special", Kind::Float, 0.2, [](const QVariant& v) { specialDim() = v.toDouble(); }, [] { return QVariant(specialDim()); });
		add("decoration:dim_strength", Kind::Float, 0.5, [](const QVariant& v) { InactiveDim::instance()->setStrength(static_cast<float>(v.toDouble())); }, [] { return QVariant(InactiveDim::instance()->strength()); });
		add("render:expand_undersized_textures", Kind::Bool, true);
		auto blur = [](const QVariant&) { HyprBlur::instance()->notifyChanged(); };
		add("decoration:blur:enabled", Kind::Bool, true, blur);
		add("decoration:blur:size", Kind::Int, 8, blur);
		add("decoration:blur:passes", Kind::Int, 1, blur);
		add("decoration:blur:ignore_opacity", Kind::Bool, true, blur);
		add("decoration:blur:new_optimizations", Kind::Bool, true, blur);
		add("decoration:blur:xray", Kind::Bool, false, blur);
		add("decoration:blur:noise", Kind::Float, 0.0117, blur);
		add("decoration:blur:contrast", Kind::Float, 0.8916, blur);
		add("decoration:blur:brightness", Kind::Float, 1.0, blur);
		add("decoration:blur:vibrancy", Kind::Float, 0.1696, blur);
		add("decoration:blur:vibrancy_darkness", Kind::Float, 0.0, blur);
		add("decoration:blur:special", Kind::Bool, false, blur);
		add("decoration:blur:popups", Kind::Bool, false, blur);
		add("decoration:blur:popups_ignorealpha", Kind::Float, 0.2, blur);
		add("decoration:blur:input_methods", Kind::Bool, false, blur);
		add("decoration:blur:input_methods_ignorealpha", Kind::Float, 0.2, blur);
		add("decoration:shadow:enabled", Kind::Bool, true);
		add("animations:enabled", Kind::Bool, true, [t](const QVariant& v) {
			HyprAnimationTree::setAllEnabled(v.toBool());
			if (auto* lua = LuaConfig::instance()) lua->refreshAnimations();
			t->setAnimateMoves(v.toBool());
		}, [t] { return QVariant(t->animateMoves()); });
		add("dwindle:preserve_split", Kind::Bool, false, [t](const QVariant& v) { t->setPreserveSplit(v.toBool()); }, [t] { return QVariant(t->preserveSplit()); });
		add("dwindle:smart_split", Kind::Bool, false, [t](const QVariant& v) { t->setSmartSplit(v.toBool()); }, [t] { return QVariant(t->smartSplit()); });
		add("dwindle:force_split", Kind::Int, 0, [t](const QVariant& v) { t->setForceSplit(v.toInt()); }, [t] { return QVariant(t->forceSplit()); });
		add("dwindle:default_split_ratio", Kind::Float, 1.0, [t](const QVariant& v) { t->setDefaultSplitRatio(v.toDouble()); }, [t] { return QVariant(t->defaultSplitRatio()); });
		add("master:new_status", Kind::String, "slave", [t](const QVariant& v) { t->setMasterNewStatus(v.toString()); }, [t] { return QVariant(t->masterNewStatus()); });
		add("master:new_on_top", Kind::Bool, false, [t](const QVariant& v) { t->setMasterNewOnTop(v.toBool()); }, [t] { return QVariant(t->masterNewOnTop()); });
		add("master:orientation", Kind::String, "left", [t](const QVariant& v) { t->setMasterOrientation(v.toString()); }, [t] { return QVariant(t->masterOrientation()); });
		add("master:mfact", Kind::Float, 0.55, [t](const QVariant& v) { t->setMasterFactor(v.toDouble()); }, [t] { return QVariant(t->masterFactor()); });
		add("input:kb_layout", Kind::String, "us");
		auto focus = [](auto change) {
			return [change](const QVariant& v) {
				auto options = FocusShadow::instance()->options();
				change(options, v);
				FocusShadow::instance()->setOptions(options);
			};
		};
		add("input:follow_mouse", Kind::Int, 1, focus([](FocusOptions& o, const QVariant& v) { o.followMouse = v.toInt(); }));
		add("input:follow_mouse_threshold", Kind::Float, 0.0, focus([](FocusOptions& o, const QVariant& v) { o.followMouseThreshold = v.toDouble(); }));
		add("input:mouse_refocus", Kind::Bool, true, focus([](FocusOptions& o, const QVariant& v) { o.mouseRefocus = v.toBool(); }));
		add("input:float_switch_override_focus", Kind::Int, 1, focus([](FocusOptions& o, const QVariant& v) { o.floatSwitchOverrideFocus = v.toInt(); }));
		add("input:focus_on_close", Kind::Int, 0, focus([](FocusOptions& o, const QVariant& v) { o.focusOnClose = v.toInt(); }));
		add("input:special_fallthrough", Kind::Bool, false, focus([](FocusOptions& o, const QVariant& v) { o.specialFallthrough = v.toBool(); }));
		add("misc:focus_on_activate", Kind::Bool, false, focus([](FocusOptions& o, const QVariant& v) { o.focusOnActivate = v.toBool(); }));
		add("misc:on_focus_under_fullscreen", Kind::Int, 2, focus([](FocusOptions& o, const QVariant& v) { o.onFocusUnderFullscreen = v.toInt(); }));
		add("misc:vfr", Kind::Bool, true);
		add("misc:vrr", Kind::Int, 0);
		add("cursor:no_warps", Kind::Bool, false, focus([](FocusOptions& o, const QVariant& v) { o.noWarps = v.toBool(); }));
		add("binds:workspace_back_and_forth", Kind::Bool, false);
		add("binds:drag_center_window", Kind::Bool, true, [t](const QVariant& v) { t->setDragCenterWindow(v.toBool()); }, [t] { return QVariant(t->dragCenterWindow()); });
		return o;
	}();
	return table;
}

QVariant parseValue(Kind kind, const QString& text) {
	auto value = text.trimmed();
	bool ok = false;
	switch (kind) {
	case Kind::Int:
	case Kind::Gaps: {
		const auto number = value.split(' ', Qt::SkipEmptyParts).value(0).toInt(&ok);
		return ok ? QVariant(number) : QVariant();
	}
	case Kind::Float: {
		const auto number = value.toDouble(&ok);
		return ok ? QVariant(number) : QVariant();
	}
	case Kind::Bool:
		value = value.toLower();
		if (value == "1" || value == "true" || value == "yes" || value == "on") return true;
		if (value == "0" || value == "false" || value == "no" || value == "off") return false;
		return {};
	case Kind::Color: {
		auto color = value.split(' ', Qt::SkipEmptyParts).value(0);
		if (color.startsWith("rgba(") && color.endsWith(')')) {
			auto hex = color.mid(5, color.size() - 6);
			color = "#" + hex.right(2) + hex.left(6);
		}
		if (color.startsWith("rgb(") && color.endsWith(')')) color = "#" + color.mid(4, color.size() - 5);
		if (color.startsWith("0x")) color = "#" + color.mid(2);
		return QColor::isValidColorName(color) ? QVariant(color) : QVariant();
	}
	case Kind::String: return value;
	}
	return value;
}

QHash<QString, Option>::iterator findOption(const QString& name) {
	auto& table = options();
	auto found = table.find(name);
	for (qsizetype dot = name.indexOf('.'); found == table.end() && dot != -1; dot = name.indexOf('.', dot + 1)) {
		auto key = name;
		for (qsizetype i = 0; i <= dot; ++i) {
			if (key[i] == '.') key[i] = ':';
		}
		found = table.find(key);
	}
	return found;
}

} // namespace

QByteArray getOption(const QString& name, bool json) {
	auto& table = options();
	auto found = findOption(name);
	if (found == table.end()) return json ? QByteArray(R"({"error": "no such option"})") : QByteArray("no such option");

	auto value = found->current ? found->current() : found->value;
	QJsonObject object {{"option", name}, {"set", found->set}};
	QString text;
	switch (found->kind) {
	case Kind::Int:
		object.insert("int", value.toInt());
		text = "int: " + QString::number(value.toInt());
		break;
	case Kind::Bool:
		object.insert("int", value.toBool() ? 1 : 0);
		text = "int: " + QString::number(value.toBool() ? 1 : 0);
		break;
	case Kind::Float:
		object.insert("float", value.toDouble());
		text = "float: " + QString::number(value.toDouble(), 'f', 6);
		break;
	case Kind::String:
		object.insert("str", value.toString());
		text = "str: " + value.toString();
		break;
	case Kind::Gaps: {
		auto n = QString::number(value.toInt());
		object.insert("custom", n + " " + n + " " + n + " " + n);
		text = "custom type: " + n + " " + n + " " + n + " " + n;
		break;
	}
	case Kind::Color:
		object.insert("custom", value.toString());
		text = "custom type: " + value.toString();
		break;
	}
	if (json) return QJsonDocument(object).toJson(QJsonDocument::Compact);
	return (text + "\nset: " + (found->set ? "true" : "false")).toUtf8();
}

QByteArray keyword(const QString& name, const QString& value) {
	auto& table = options();
	auto found = findOption(name);
	if (found == table.end()) return "no such option";
	const auto parsed = parseValue(found->kind, value);
	if (!parsed.isValid()) return "invalid value";
	if (!found->set) found->original = found->current ? found->current() : found->value;
	found->value = parsed;
	found->set = true;
	if (found->apply) found->apply(found->value);
	return "ok";
}

QVariant optionValue(const QString& name) {
	auto& table = options();
	const auto found = table.constFind(name);
	if (found == table.cend()) return {};
	return found->current ? found->current() : found->value;
}

QByteArray reloadOptions() {
	for (auto& option: options()) {
		if (!option.set) continue;
		option.set = false;
		option.value = std::exchange(option.original, QVariant {});
		if (option.apply) option.apply(option.value);
	}
	return "ok";
}

} // namespace qs::windows::hypr
