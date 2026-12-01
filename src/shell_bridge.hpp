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

	static constexpr uint8_t MOD_CTRL = 1 << 0;
	static constexpr uint8_t MOD_SUPER = 1 << 3;
	static constexpr uint8_t MASK_KEY = 0xE8;

	virtual bool sendKey(uint8_t vk) = 0;
	virtual bool sendChord(uint8_t mods, uint8_t vk, int times) = 0;
	virtual void noteSuperChord() = 0;

	virtual void acquireMouseHook() = 0;
	virtual void releaseMouseHook() = 0;
	[[nodiscard]] virtual bool mouseHookActive() = 0;
	[[nodiscard]] virtual DWORD lastPressTime() = 0;
	[[nodiscard]] virtual HWND lastPressForeground() = 0;

	virtual void noteWindowExe(const QString& appId, const QString& exePath) = 0;

	[[nodiscard]] virtual bool isShellWindow(HWND hwnd) = 0;
	virtual void triggerGlobal(const QString& name) = 0;
	virtual void exec(const QString& commandLine) = 0;
	virtual void screenZoom(const QString& action) = 0;
	virtual void submap(const QString& name) = 0;
	virtual void publishEvent(const QByteArray& name, const QByteArray& data) = 0;
};

} // namespace qs::windows
