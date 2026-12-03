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
	if (key == QStringLiteral("class")) return regexMatches(value, facts.className);
	if (key == QStringLiteral("title")) return regexMatches(value, facts.title);
	if (key == QStringLiteral("initial_class")) return regexMatches(value, facts.initialClass);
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
