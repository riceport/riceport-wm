#pragma once

#include <qobject.h>
#include <qset.h>
#include <qt_windows.h>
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
	// Whether the dot's blur settings and rules give this window a blur behind it.
	[[nodiscard]] static bool wanted(TrackedWindow* window);
	// Something else draws this window's blur (the special workspace's xray patch): DWM's is taken off.
	void setDrawnElsewhere(HWND hwnd, bool elsewhere);
	// Also true for windows whose blur at rest is drawn by the blur layer.
	[[nodiscard]] bool drawnElsewhere(HWND hwnd) const;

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
	QSet<HWND> elsewhere;
};

} // namespace qs::windows
