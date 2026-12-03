#pragma once

#include <cstdint>

#include <qlist.h>
#include <qstring.h>
#include <qtclasshelpermacros.h>
#include <qtimer.h>
#include <windows.h>

#include "bind_table.hpp"

namespace qs::windows {

class KeyBinds {
public:
	static KeyBinds* instance();
	~KeyBinds();
	Q_DISABLE_COPY_MOVE(KeyBinds);

	void load();
	[[nodiscard]] bool owning() const { return this->mOwning; }

private:
	KeyBinds();

	static LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
	void unregisterAll();
	void registerTriggers();
	void fire(qsizetype trigger, BindPhase phase);
	void onHotkey(int id);
	void onHook(hotkeys::HookEvent event, quint32 trigger, quint32 serial);
	void pollReleases();
	void checkLayout();

	HWND window = nullptr;
	BindTable table;
	quint32 serial = 0;
	bool hookRunning = false;
	bool mOwning = false;
	HKL layout = nullptr;
	QTimer releaseTimer;
};

} // namespace qs::windows
