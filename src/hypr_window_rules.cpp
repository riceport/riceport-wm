#include "hypr_window_rules.hpp"

#include <qregularexpression.h>

namespace qs::windows {

namespace {

bool regexMatches(const QString& pattern, const QString& value) {
	auto negative = pattern.startsWith(QStringLiteral("negative:"));
	const QRegularExpression regex(QRegularExpression::anchoredPattern(negative ? pattern.mid(9) : pattern));
	if (!regex.isValid()) return false;
	return regex.match(value).hasMatch() != negative;
}

bool classMatches(const QString& pattern, const QString& value, const QStringList& standIns) {
	auto negative = pattern.startsWith(QStringLiteral("negative:"));
	const QRegularExpression regex(QRegularExpression::anchoredPattern(negative ? pattern.mid(9) : pattern));
	if (!regex.isValid()) return false;
	auto matched = regex.match(value).hasMatch();
	for (const auto& name: standIns) {
		if (matched) break;
		matched = regex.match(name).hasMatch();
	}
	return matched != negative;
}

bool truthy(const QString& value) {
	const auto v = value.trimmed().toLower();
	return v == QStringLiteral("true") || v == QStringLiteral("1") || v == QStringLiteral("yes") || v == QStringLiteral("on");
}

bool tagged(const QSet<QString>& tags, const QString& wanted) {
	const auto negative = wanted.startsWith(QStringLiteral("negative:"));
	const auto tag = negative ? wanted.mid(9) : wanted;
	return tags.contains(tag) != negative;
}

bool fieldMatches(const QString& key, const QString& value, const HyprWindowFacts& facts, const QSet<QString>& tags) {
	if (key == QStringLiteral("class")) return classMatches(value, facts.className, facts.classStandIns);
	if (key == QStringLiteral("title")) return regexMatches(value, facts.title);
	if (key == QStringLiteral("initial_class")) return classMatches(value, facts.initialClass, facts.initialClassStandIns);
	if (key == QStringLiteral("initial_title")) return regexMatches(value, facts.initialTitle);
	if (key == QStringLiteral("tag")) return tagged(tags, value);
	if (key == QStringLiteral("float") || key == QStringLiteral("floating")) return truthy(value) == facts.floating;
	if (key == QStringLiteral("fullscreen")) return truthy(value) == facts.fullscreen;
	if (key == QStringLiteral("pin") || key == QStringLiteral("pinned")) return truthy(value) == facts.pinned;
	if (key == QStringLiteral("xwayland")) return !truthy(value);
	return false;
}

void applyTag(QSet<QString>& tags, const QString& effect) {
	auto tag = effect;
	if (tag.startsWith('-')) {
		tags.remove(tag.mid(1));
		return;
	}
	if (tag.startsWith('+')) {
		tags.insert(tag.mid(1));
		return;
	}
	if (tags.contains(tag)) tags.remove(tag);
	else tags.insert(tag);
}

}

bool hyprRuleEnabled(const QString& value) { return truthy(value); }

std::optional<HyprOpacityRule> parseOpacityRule(const QString& raw) {
	HyprOpacityRule result;
	int index = 0;
	for (const auto& word: raw.split(' ')) {
		if (word == QStringLiteral("opacity")) continue;
		if (word == QStringLiteral("override")) {
			if (index == 1) result.active.overridden = true;
			else if (index == 2) result.inactive.overridden = true;
			else if (index == 3) result.fullscreen.overridden = true;
			continue;
		}
		bool ok = false;
		const auto alpha = word.toFloat(&ok);
		if (!ok || index > 2) return std::nullopt;
		if (index == 0) result.active.alpha = alpha;
		else if (index == 1) result.inactive.alpha = alpha;
		else result.fullscreen.alpha = alpha;
		++index;
	}
	if (index == 1) {
		result.inactive = result.active;
		result.fullscreen = result.active;
	}
	return result;
}

HyprRuleResult evaluateWindowRules(const QList<HyprWindowRule>& rules, const HyprWindowFacts& facts) {
	HyprRuleResult result;
	for (const auto& rule: rules) {
		auto matches = !rule.match.isEmpty();
		for (const auto& [key, value]: rule.match) {
			if (!fieldMatches(key, value, facts, result.tags)) {
				matches = false;
				break;
			}
		}
		if (!matches) continue;
		for (const auto& [key, value]: rule.effects) {
			if (key == QStringLiteral("tag")) applyTag(result.tags, value);
			else result.effects.insert(key, value);
		}
	}
	return result;
}

}
