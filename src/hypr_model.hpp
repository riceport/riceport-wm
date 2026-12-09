#pragma once

#include <functional>
#include <optional>

#include <qbytearray.h>
#include <qhash.h>
#include <qjsonarray.h>
#include <qjsonobject.h>
#include <qlist.h>
#include <qobject.h>
#include <qpointer.h>
#include <qscreen.h>
#include <qset.h>
#include <qstring.h>
#include <qtclasshelpermacros.h>
#include <qtimer.h>
#include <qtmetamacros.h>

namespace qs::windows {

class TrackedWindow;

class HyprModel: public QObject {
	Q_OBJECT;

public:
	using Publish = std::function<void(const QByteArray& name, const QByteArray& data)>;
	struct Command {
		QString text;
		bool json = false;
	};

	explicit HyprModel(Publish publish, QObject* parent = nullptr);
	~HyprModel() override;
	Q_DISABLE_COPY_MOVE(HyprModel);

	[[nodiscard]] static HyprModel* current();

	[[nodiscard]] static QList<Command> split(const QString& request);
	[[nodiscard]] std::optional<QByteArray> answer(const Command& command);
	void publishEvent(const QByteArray& name, const QByteArray& data);

	[[nodiscard]] QJsonArray clients() const;
	[[nodiscard]] QJsonObject client(TrackedWindow* window) const;
	[[nodiscard]] QJsonArray workspaces() const;
	[[nodiscard]] QJsonObject workspace(qint32 id) const;
	[[nodiscard]] QJsonArray monitors() const;
	[[nodiscard]] QJsonObject monitor(QScreen* screen) const;
	[[nodiscard]] QJsonObject keyboard() const;

	[[nodiscard]] qint32 focusedWorkspace() const;
	[[nodiscard]] QScreen* focusedMonitor() const { return this->mFocusedMonitor; }
	[[nodiscard]] qint32 workspaceOf(TrackedWindow* window) const;
	[[nodiscard]] QString workspaceName(qint32 id) const;
	[[nodiscard]] QString workspaceAddress(qint32 id) const;
	[[nodiscard]] QJsonObject workspaceRef(qint32 id) const;
	void publishFocusedMonitor();

private:
	void watch(TrackedWindow* window);
	void onWindowAdded(TrackedWindow* window);
	void onWindowRemoved(TrackedWindow* window);
	void onActiveWindowChanged();
	void onCurrentDesktopChanged();
	void promiseFocus(qint32 id);
	void syncWorkspaces();
	void syncVisibleWorkspaces(bool announce);
	void syncMonitors(bool announce);
	void pollCursorMonitor();
	void setFocusedMonitor(QScreen* screen);
	void emitTitles();
	void scheduleGeometry(bool prompt);
	void sortFocusByStacking();
	void checkKeyboardLayout();
	[[nodiscard]] QByteArray monitorName(QScreen* screen) const;

	Publish publish;
	QList<TrackedWindow*> focusOrder;
	QHash<TrackedWindow*, qint32> lastWorkspace;
	QList<QPointer<TrackedWindow>> pendingTitles;
	QList<QString> names;
	QSet<qint32> visible;
	QList<QPointer<QScreen>> screens;
	QPointer<QScreen> mFocusedMonitor;
	qint32 lastFocusedWorkspace = -1;
	TrackedWindow* lastActive = nullptr;
	bool geometryAfterFlush = false;
	QTimer titleTimer;
	QTimer geometryTimer;
	QTimer cursorTimer;
	QTimer layoutTimer;
	QString lastLayout;
};

} // namespace qs::windows
