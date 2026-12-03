#pragma once

#include <qlist.h>
#include <qstring.h>
#include <qstringlist.h>

#include "keyboard_hook.hpp"

namespace qs::windows {

struct BindSpec {
	QString keys;
	QString global;
	QString submap;
	int function = -1;
	bool release = false;
	bool repeat = false;
	bool universal = false;
};

enum class BindPhase : uint8_t {
	Press,
	Repeat,
	Release,
	Tap,
};

struct BindAction {
	enum Kind : uint8_t {
		GlobalPress,
		GlobalRelease,
		Invoke,
	};
	Kind kind = Invoke;
	QString global;
	int function = -1;

	[[nodiscard]] bool operator==(const BindAction& other) const = default;
};

struct BindTrigger {
	enum class Via : uint8_t {
		None,
		Hotkey,
		Hook,
		Mouse,
	};
	hotkeys::HookTrigger::Kind kind = hotkeys::HookTrigger::Combo;
	hotkeys::KeyCombo combo;
	QList<qsizetype> binds;
	uint16_t mouse = 0;
	bool repeat = false;
	bool down = false;
	Via via = Via::None;
};

class BindTable {
public:
	qsizetype load(const QList<BindSpec>& specs, const QString& submap, QStringList* unbindable = nullptr);

	[[nodiscard]] const QList<BindSpec>& binds() const { return this->mBinds; }
	[[nodiscard]] const QList<BindTrigger>& triggers() const { return this->mTriggers; }
	[[nodiscard]] QList<BindTrigger>& triggers() { return this->mTriggers; }
	[[nodiscard]] QList<BindAction> fire(qsizetype trigger, BindPhase phase) const;

private:
	QList<BindSpec> mBinds;
	QList<BindTrigger> mTriggers;
};

} // namespace qs::windows
