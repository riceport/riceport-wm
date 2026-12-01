#pragma once

#include <functional>

#include <qlist.h>
#include <qobject.h>
#include <qstring.h>
#include <qvariant.h>

namespace qs::windows {

struct SettingEntry {
	QString key;
	std::function<QVariant()> get;
	std::function<void(const QVariant&)> set;
	std::function<void(QObject* context, std::function<void()> changed)> watch;
};

[[nodiscard]] QList<SettingEntry> settingEntries(const QString& group);

} // namespace qs::windows
