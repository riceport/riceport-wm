#pragma once

#include <qhash.h>
#include <qlist.h>
#include <qstring.h>

namespace qs::windows {

struct HyprWorkspaceRule {
	QString selector;
	QList<std::pair<QString, QString>> effects;
};

struct HyprWorkspaceFacts {
	qint32 id = 0;
	QString name;
	bool special = false;
	QString monitor;
	int tiled = 0;
	int floating = 0;
	int pinned = 0;
	int fullscreenState = -1;
};

[[nodiscard]] bool workspaceSelectorMatches(const QString& selector, const HyprWorkspaceFacts& facts);
[[nodiscard]] QHash<QString, QString> evaluateWorkspaceRules(const QList<HyprWorkspaceRule>& rules, const HyprWorkspaceFacts& facts);
[[nodiscard]] int firstGap(const QString& value, int fallback);

}
