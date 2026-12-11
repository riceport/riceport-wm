#include "hypr_window_rules.hpp"

#include <qhash.h>
#include <qregularexpression.h>

namespace qs::windows {

namespace {

struct Pattern {
	QRegularExpression regex;
	bool negative = false;
	bool valid = false;
};

// Building an expression costs far more than matching it, and the same few dozen are asked about every window
// time and again. One table per thread: the questions do not come only from the main one.
Pattern patternFor(const QString& text) {
	constexpr qsizetype MOST = 1024;
	thread_local QHash<QString, Pattern> known;
	if (const auto found = known.constFind(text); found != known.cend()) return *found;
	if (known.size() >= MOST) known.clear();
	Pattern pattern;
	pattern.negative = text.startsWith(QStringLiteral("negative:"));
	pattern.regex.setPattern(QRegularExpression::anchoredPattern(pattern.negative ? text.mid(9) : text));
	pattern.valid = pattern.regex.isValid();
	if (pattern.valid) pattern.regex.optimize();
	known.insert(text, pattern);
	return pattern;
}

bool regexMatches(const QString& text, const QString& value) {
	const auto pattern = patternFor(text);
	return pattern.valid && pattern.regex.match(value).hasMatch() != pattern.negative;
}

bool classMatches(const QString& text, const QString& value, const QStringList& standIns) {
	const auto pattern = patternFor(text);
	if (!pattern.valid) return false;
	auto matched = pattern.regex.match(value).hasMatch();
	for (const auto& name: standIns) {
		if (matched) break;
		matched = pattern.regex.match(name).hasMatch();
	}
	return matched != pattern.negative;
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
