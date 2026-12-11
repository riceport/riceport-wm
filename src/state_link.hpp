#pragma once

#include <functional>

#include <qbytearray.h>
#include <qcbormap.h>
#include <qhash.h>
#include <qset.h>
#include <qstring.h>

#include "settings_table.hpp"
#include <qobject.h>
#include <qtclasshelpermacros.h>
#include <qtmetamacros.h>

namespace qs::windows {

class TrackedWindow;

class StateLink: public QObject {
	Q_OBJECT;

public:
	using Sink = std::function<void(const QCborMap&)>;

	static StateLink* instance();
	static void restoreForCrash();

	void attach(Sink sink);
	void loadHyprlandConfig();
	void handle(const QCborMap& command);
	[[nodiscard]] QByteArray query(const QCborMap& command);
	void sendSliding(bool sliding);

private:
	StateLink() = default;
	Q_DISABLE_COPY_MOVE(StateLink);

	void send(const QCborMap& message) const;
	void sendSet(TrackedWindow* window, const QCborMap& fields) const;
	void watch(TrackedWindow* window);
	void sendAdd(TrackedWindow* window);
	void refreshTiling(TrackedWindow* window);
	void refreshAllTiling();
	void refreshSpecial();
	void refreshBlur(TrackedWindow* window);
	void sendShown();
	void sendDesktops();
	void sendBinds();
	// The dot's hl.layer_rule calls, for the shell's panels.
	void sendLayerRules(bool always);
	// The pictures of the blurred wallpaper the shell's panels draw under them.
	void sendWallpaperBlur(bool always);
	void watchSettings(const QString& group);
	void publishSetting(const QString& key, bool changed) const;

	Sink sink;
	QHash<TrackedWindow*, QCborMap> tilingSent;
	QHash<TrackedWindow*, bool> specialSent;
	QHash<TrackedWindow*, bool> blurSent;
	qsizetype shownSent = -2;
	bool slidingSent = false;
	QHash<QString, SettingEntry> settings;
	QSet<QString> settingGroups;
	bool touchpadWatched = false;
	QCborMap layerRulesSent;
	QCborMap wallpaperBlurSent;
	bool hyprlandConfig = false;
};

} // namespace qs::windows
