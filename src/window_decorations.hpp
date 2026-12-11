#pragma once

#include <qt_windows.h>

#include <qcolor.h>
#include <qhash.h>
#include <qlist.h>
#include <qset.h>
#include <qtimer.h>
#include <qobject.h>
#include <qstring.h>
#include <qtclasshelpermacros.h>
#include <qtmetamacros.h>
#include <qtypes.h>

#include "inactive_dim.hpp"

namespace qs::windows {

class TrackedWindow;
class WindowTracker;

class DecorationManager: public QObject {
	Q_OBJECT;

public:
	static DecorationManager* instance();
	~DecorationManager() override;
	Q_DISABLE_COPY_MOVE(DecorationManager);

	[[nodiscard]] static bool supported();
	static void restoreForCrash();

	[[nodiscard]] QString borders() const { return this->mBorders; }
	void setBorders(const QString& borders);
	[[nodiscard]] QColor activeColor() const { return this->mActiveColor; }
	void setActiveColor(const QColor& color);
	[[nodiscard]] QColor inactiveColor() const { return this->mInactiveColor; }
	void setInactiveColor(const QColor& color);
	[[nodiscard]] QString corners() const { return this->mCorners; }
	void setCorners(const QString& corners);
	[[nodiscard]] int cornerRadius() const { return this->mCornerRadius; }
	void setCornerRadius(int radius);
	[[nodiscard]] int cornerRadiusOverride() const;
	[[nodiscard]] qreal activeOpacity() const { return this->mActiveOpacity; }
	void setActiveOpacity(qreal opacity);
	[[nodiscard]] qreal inactiveOpacity() const { return this->mInactiveOpacity; }
	void setInactiveOpacity(qreal opacity);
	[[nodiscard]] bool titleBars() const { return this->mTitleBars; }
	void setTitleBars(bool shown);
	[[nodiscard]] BYTE windowAlpha(HWND hwnd) const;
	[[nodiscard]] BYTE alphaFor(bool active) const;
	[[nodiscard]] BYTE alphaFor(TrackedWindow* window, bool active) const;
	[[nodiscard]] bool opacityOverriding() const;
	[[nodiscard]] bool fadesOpacity(HWND hwnd) const;
	void fadeTo(HWND hwnd, const DimLevel& level);
	[[nodiscard]] static DimLevel opacityOf(HWND hwnd);
	// Whether what should show through the window is painted over it (InactiveDim) and the window itself stays
	// opaque. Changing a real window's opacity makes DWM compose its corners, shadow and content again each time.
	[[nodiscard]] static bool painted(HWND hwnd);
	// The opacity a copy of the window needs to look like it.
	[[nodiscard]] static BYTE copyAlpha(HWND hwnd);
	void rulesChanged() { this->update(); }

signals:
	void bordersChanged();
	void activeColorChanged();
	void inactiveColorChanged();
	void cornersChanged();
	void cornerRadiusChanged();
	void activeOpacityChanged();
	void inactiveOpacityChanged();
	void titleBarsChanged();

private:
	explicit DecorationManager(QObject* parent);

	enum class BorderMode : quint8 { System, Colors, None };

	struct Applied {
		bool border = false;
		bool corner = false;
		bool opacity = false;
		bool addedLayered = false;
		bool foreign = false;
		bool denied = false;
		// How many times the app put its own alpha over ours.
		int lost = 0;
		bool title = false;
		bool painted = false;
		COLORREF color = 0;
		DWORD preference = 0;
		BYTE alpha = 255;
	};

	void fadeAlpha(HWND hwnd, Applied& state, BYTE alpha);
	[[nodiscard]] static bool canPaint(TrackedWindow* window);
	// Windows that joined or left the tiles, or a special workspace: their opacity changes hands.
	void recheckPainted();
	static void fadePainted(HWND hwnd, float goal);
	void stepFades();

	[[nodiscard]] BorderMode borderMode() const;
	[[nodiscard]] DWORD cornerPreference() const;
	[[nodiscard]] bool overriding() const;

	void update();
	void start();
	void stop();
	void applyAll();
	void apply(TrackedWindow* window);
	void watch(TrackedWindow* window);
	void forget(TrackedWindow* window);
	void restore(HWND hwnd, const Applied& state);
	static void restoreOpacity(HWND hwnd, Applied& state);
	static bool ownsAlpha(HWND hwnd, const Applied& state);
	void retryPending();
	void restoreAll();
	void onActiveWindowChanged();

	WindowTracker* tracker = nullptr;
	QList<QMetaObject::Connection> connections;
	QHash<HWND, Applied> applied;
	QHash<HWND, DimLevel> fades;
	QTimer fadeTimer;
	QHash<TrackedWindow*, QList<QMetaObject::Connection>> watched;
	QHash<HWND, Applied> pendingRestore;
	QTimer* pendingTimer = nullptr;
	HWND lastActive = nullptr;
	bool running = false;

	QString mBorders = QStringLiteral("system");
	QColor mActiveColor;
	QColor mInactiveColor;
	QString mCorners = QStringLiteral("environment");
	int mCornerRadius = 18;
	bool mRefreshCorners = false;
	void publishCornerRadius();
	qreal mActiveOpacity = 1;
	qreal mInactiveOpacity = 1;
	bool mTitleBars = false;
};

} // namespace qs::windows
