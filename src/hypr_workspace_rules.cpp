#include "hypr_workspace_rules.hpp"

#include <optional>

#include <qregularexpression.h>

namespace qs::windows {

namespace {

std::optional<bool> parseBool(const QString& value) {
	const auto v = value.trimmed().toLower();
	if (v.startsWith(QStringLiteral("true")) || v.startsWith(QStringLiteral("yes")) || v.startsWith(QStringLiteral("on"))) return true;
	if (v.startsWith(QStringLiteral("false")) || v.startsWith(QStringLiteral("no")) || v.startsWith(QStringLiteral("off"))) return false;
	auto ok = false;
	const auto number = v.toLongLong(&ok);
	if (ok) return number != 0;
	return std::nullopt;
}

bool parseRange(const QString& value, int& from, int& to) {
	const auto parts = value.split('-');
	auto ok = false;
	if (parts.size() == 1) {
		from = to = parts.first().toInt(&ok);
		return ok;
	}
	if (parts.size() != 2) return false;
	auto ok2 = false;
	from = parts.at(0).toInt(&ok);
	to = parts.at(1).toInt(&ok2);
	return ok && ok2 && from >= 0 && to >= from;
}

bool statementMatches(QChar type, const QString& value, const HyprWorkspaceFacts& facts) {
	if (value.isEmpty()) return false;
	switch (type.unicode()) {
	case 'r': {
		int from = 0;
		int to = 0;
		return !facts.special && parseRange(value, from, to) && facts.id >= from && facts.id <= to;
	}
	case 's': {
		const auto wanted = parseBool(value);
		return wanted.has_value() && *wanted == facts.special;
	}
	case 'n': {
		if (value.startsWith(QStringLiteral("s:"))) return facts.name.startsWith(value.mid(2));
		if (value.startsWith(QStringLiteral("e:"))) return facts.name.endsWith(value.mid(2));
		const auto wanted = parseBool(value);
		const auto named = facts.special || facts.id <= 0;
		return wanted.has_value() && *wanted == named;
	}
	case 'm': return facts.monitor == value;
	case 'w': {
		auto tiled = false;
		auto floating = false;
		auto pinned = false;
		auto rest = value;
		while (!rest.isEmpty() && QStringLiteral("tfpgv").contains(rest.front())) {
			const auto flag = rest.front();
			if (flag == 't') tiled = true;
			else if (flag == 'f') floating = true;
			else if (flag == 'p') pinned = true;
			rest.remove(0, 1);
		}
		if (tiled && floating) return false;
		int from = 0;
		int to = 0;
		if (!parseRange(rest, from, to)) return false;
		auto count = tiled ? facts.tiled : floating ? facts.floating : facts.tiled + facts.floating;
		if (pinned) count = facts.pinned;
		return count >= from && count <= to;
	}
	case 'f': {
		auto ok = false;
		const auto state = value.toInt(&ok);
		return ok && state == facts.fullscreenState;
	}
	default: return false;
	}
}

}

bool workspaceSelectorMatches(const QString& selector, const HyprWorkspaceFacts& facts) {
	const auto filter = selector.trimmed();
	if (filter.isEmpty()) return false;
	if (filter.startsWith(QStringLiteral("name:"))) return !facts.special && facts.name == filter.mid(5);
	if (filter == QStringLiteral("special")) return facts.special && facts.name == QStringLiteral("special:special");
	if (filter.startsWith(QStringLiteral("special:"))) return facts.special && facts.name == filter;
	auto ok = false;
	const auto id = filter.toInt(&ok);
	if (ok) return !facts.special && id > 0 && facts.id == id;
	if (!filter.contains('[')) return !facts.special && facts.name == filter;

	auto matched = false;
	for (qsizetype i = 0; i < filter.size();) {
		if (filter.at(i).isSpace()) {
			i++;
			continue;
		}
		const auto type = filter.at(i);
		if (i + 1 >= filter.size() || filter.at(i + 1) != '[') return false;
		const auto closing = filter.indexOf(']', i + 2);
		if (closing < 0) return false;
		if (!statementMatches(type, filter.mid(i + 2, closing - i - 2), facts)) return false;
		matched = true;
		i = closing + 1;
	}
	return matched;
}

QHash<QString, QString> evaluateWorkspaceRules(const QList<HyprWorkspaceRule>& rules, const HyprWorkspaceFacts& facts) {
	QHash<QString, QString> effects;
	for (const auto& rule: rules) {
		if (!workspaceSelectorMatches(rule.selector, facts)) continue;
		for (const auto& [key, value]: rule.effects) effects.insert(key, value);
	}
	return effects;
}

int firstGap(const QString& value, int fallback) {
	static const QRegularExpression number(QStringLiteral(R"(-?\d+)"));
	const auto match = number.match(value);
	return match.hasMatch() ? match.captured().toInt() : fallback;
}

}
