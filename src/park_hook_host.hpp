#pragma once

#include <windows.h>

#include <qhash.h>
#include <qobject.h>
#include <qset.h>
#include <qstringlist.h>
#include <qtimer.h>

namespace qs::windows {

class ParkHook: public QObject {
	Q_OBJECT;

public:
	static ParkHook* instance();

	void setAllowed(bool allowed);
	void setExcluded(const QStringList& excluded);
	void setParking(bool parking);
	void shutdown();
	[[nodiscard]] bool active() const { return this->installed; }
	void pushExcluded();

private:
	explicit ParkHook(QObject* parent = nullptr);

	void scanGames();
	void readGameBar();
	void apply();
	bool isGame(const QString& path) const;

	bool allowed = true;
	bool parking = false;
	bool gameRunning = false;
	bool installed = false;
	QStringList excluded;
	QSet<QString> gameBar;
	QHash<DWORD, bool> seen;
	QTimer gameTimer;
	QTimer gameBarTimer;
};

[[nodiscard]] bool parkHookActive();
[[nodiscard]] bool parkedByHook(HWND hwnd);
[[nodiscard]] RECT hookWanted(HWND hwnd);
void unmarkHook(HWND hwnd);

} // namespace qs::windows
