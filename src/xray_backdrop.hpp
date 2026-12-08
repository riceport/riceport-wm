#pragma once

#include <qobject.h>
#include <qtimer.h>

namespace qs::windows {

class XrayBackdrop: public QObject {
public:
	static void start();

private:
	XrayBackdrop();
	void sync();
	QTimer timer;
};

} // namespace qs::windows
