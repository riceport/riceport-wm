#pragma once

#include <qobject.h>
#include <qtmetamacros.h>
#include <qvariant.h>

namespace qs::windows {

class TrackedWindow;

class HyprBlur: public QObject {
	Q_OBJECT;

public:
	static HyprBlur* instance();

	[[nodiscard]] static QVariantMap options();
	[[nodiscard]] static bool behind(TrackedWindow* window);

	void notifyChanged();
	void sync(TrackedWindow* window);
	void syncAll();

signals:
	void changed();

private:
	HyprBlur() = default;
	void follow();

	bool pending = false;
	bool following = false;
};

} // namespace qs::windows
