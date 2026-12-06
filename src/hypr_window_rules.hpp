#pragma once

#include <optional>

#include <qhash.h>
#include <qlist.h>
#include <qset.h>
#include <qstring.h>
#include <qstringlist.h>

namespace qs::windows {

struct HyprWindowRule {
	QList<std::pair<QString, QString>> match;
	QList<std::pair<QString, QString>> effects;
};

struct HyprWindowFacts {
	QString className;
	QStringList classStandIns;
	QString title;
	QString initialClass;
	QStringList initialClassStandIns;
	QString initialTitle;
	bool floating = false;
	bool fullscreen = false;
	bool pinned = false;
};

struct HyprRuleResult {
	QSet<QString> tags;
	QHash<QString, QString> effects;
};

struct HyprAlpha {
	float alpha = 1.F;
	bool overridden = false;

	[[nodiscard]] float applied(float global) const { return this->overridden ? this->alpha : this->alpha * global; }
};

struct HyprOpacityRule {
	HyprAlpha active;
	HyprAlpha inactive;
	HyprAlpha fullscreen;
};

[[nodiscard]] bool hyprRuleEnabled(const QString& value);
[[nodiscard]] std::optional<HyprOpacityRule> parseOpacityRule(const QString& raw);

[[nodiscard]] HyprRuleResult evaluateWindowRules(const QList<HyprWindowRule>& rules, const HyprWindowFacts& facts);

}
