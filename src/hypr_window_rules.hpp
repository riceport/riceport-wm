#pragma once

#include <qhash.h>
#include <qlist.h>
#include <qset.h>
#include <qstring.h>

namespace qs::windows {

struct HyprWindowRule {
	QList<std::pair<QString, QString>> match;
	QList<std::pair<QString, QString>> effects;
};

struct HyprWindowFacts {
	QString className;
	QString title;
	QString initialClass;
	QString initialTitle;
	bool floating = false;
	bool fullscreen = false;
	bool pinned = false;
};

struct HyprRuleResult {
	QSet<QString> tags;
	QHash<QString, QString> effects;
};

[[nodiscard]] HyprRuleResult evaluateWindowRules(const QList<HyprWindowRule>& rules, const HyprWindowFacts& facts);

}
