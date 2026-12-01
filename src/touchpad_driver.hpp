#pragma once

#include <qelapsedtimer.h>
#include <qlist.h>
#include <qobject.h>
#include <qpair.h>
#include <qtclasshelpermacros.h>
#include <qtimer.h>
#include <qtmetamacros.h>

#include "touchpad_move.hpp"
#include "touchpad_reader.hpp"
#include "touchpad_swipe.hpp"

namespace qs::windows {

class TouchpadDriver: public QObject {
	Q_OBJECT;

public:
	static TouchpadDriver* instance();

	void setFingers(bool four, bool three);
	void simulateSwipe(double distance, int durationMs);

signals:
	void verticalSwiped();
	void pinched();

private:
	TouchpadDriver();
	Q_DISABLE_COPY_MOVE(TouchpadDriver);

	void step();
	void onFrame(const QList<TouchpadContact>& contacts, double timeMs);
	void scrollTape(double dx, double timeMs);
	void pushTape(double delta, double timeMs);
	[[nodiscard]] double tapeVelocity() const;
	void cancelSwipe();

	TouchpadReader reader;
	TouchpadSwipe swipe;
	TouchpadMove move;
	enum class MoveTarget : quint8 { None, Window, Tape, Ignored };
	MoveTarget moveTarget = MoveTarget::None;
	double tapeDx = 0;
	double tapeRaw = 0;
	QList<QPair<double, double>> tapeHistory;
	QTimer watchdog;

	QTimer simulation;
	QElapsedTimer clock;
	double distance = 0;
	double durationMs = 0;
};

} // namespace qs::windows
