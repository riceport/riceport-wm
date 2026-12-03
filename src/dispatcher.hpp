#pragma once

#include <qhash.h>
#include <qset.h>
#include <qstring.h>
#include <qstringlist.h>
#include <qtypes.h>

#include "window_tracker.hpp"

namespace qs::windows {

class Dispatcher {
public:
	static Dispatcher* instance();

	void dispatch(const QString& request);

	struct LuaCall {
		QString function;
		QString scalar;
		QHash<QString, QString> table;
		QStringList positional;
		bool ok = false;
	};

	void dispatchLua(const LuaCall& call);
	void applyWorkspaceRule(TrackedWindow* window, const QString& rule);

private:
	static LuaCall parseLua(const QString& request);
	static QString unquote(QString value);

	void dispatchClassic(const QString& name, const QString& args);

	[[nodiscard]] qsizetype resolveWorkspace(const QString& arg, bool& create) const;
	[[nodiscard]] qsizetype existingWorkspace(qsizetype current, int delta) const;
	[[nodiscard]] TrackedWindow* resolveWindow(const QString& arg) const;

	void focusWorkspace(const QString& arg);
	void moveToWorkspace(TrackedWindow* window, const QString& arg, bool follow);
	void fullscreen(const QString& selector, int mode);
	void pin(TrackedWindow* window);
	void moveFocus(const QString& direction);
	void cycleFocus(bool backwards);
	void moveWindow(const QString& direction);
	void swapWindow(const QString& direction);
	void toggleFloating(TrackedWindow* window, const QString& action);
	void toggleSplit();
	void layoutMessage(const QString& message);
	void resizeActive(const QString& args);
	void centerWindow();
	void moveWindowPixel(TrackedWindow* window, const QString& x, const QString& y);
	void exec(const QString& command);

	void unknown(const QString& what);
	void unsupported(const QString& what);

	Dispatcher() = default;

	QSet<QString> warned;
};

} // namespace qs::windows
