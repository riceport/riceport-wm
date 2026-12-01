#pragma once

#include <functional>

#include <qcbormap.h>
#include <qhash.h>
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

	void attach(Sink sink);
	void handle(const QCborMap& command);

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
	void sendShown();

	Sink sink;
	QHash<TrackedWindow*, QCborMap> tilingSent;
	QHash<TrackedWindow*, bool> specialSent;
	qsizetype shownSent = -2;
};

} // namespace qs::windows
