#pragma once

#include <cstdint>

#include <qbytearray.h>
#include <qhash.h>
#include <qlist.h>
#include <qset.h>
#include <qstring.h>
#include <qt_windows.h>
#include <qtclasshelpermacros.h>

namespace qs::windows {

class ShellBridge {
public:
	ShellBridge() = default;
	virtual ~ShellBridge() = default;
	Q_DISABLE_COPY_MOVE(ShellBridge);

	static ShellBridge* instance();
	static void install(ShellBridge* bridge);


	virtual void noteWindowExe(const QString& appId, const QString& exePath) = 0;
	virtual void noteWindowClass(const QString& /*linuxClass*/, const QString& /*appId*/, const QString& /*exePath*/) {}

	[[nodiscard]] virtual bool isShellWindow(HWND hwnd) = 0;
	virtual void triggerGlobal(const QString& name) = 0;
	virtual void globalKey(const QString& name, bool pressed) {
		if (pressed) this->triggerGlobal(name);
	}
	virtual void exec(const QString& commandLine) = 0;
	virtual void screenZoom(const QString& action) = 0;
	virtual void submap(const QString& name) = 0;
	virtual void publishEvent(const QByteArray& name, const QByteArray& data) = 0;
	virtual void spawn(const QString& command, const QHash<QString, QString>& environment, bool session) = 0;
	virtual int run(const QString& command, const QHash<QString, QString>& environment) = 0;
	[[nodiscard]] virtual QString environmentValue(const QString& name) = 0;
};

} // namespace qs::windows
