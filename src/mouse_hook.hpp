#pragma once

#include <atomic>
#include <thread>

#include <qt_windows.h>
#include <qtclasshelpermacros.h>

namespace qs::windows {

class MouseHook {
public:
	static MouseHook* instance();

	void acquire();
	void release();
	[[nodiscard]] bool active() const { return this->running && !this->failed.load(); }
	void moveToFront();

private:
	MouseHook() = default;
	Q_DISABLE_COPY_MOVE(MouseHook);

	void start();
	void stop();
	void threadMain();
	static LRESULT CALLBACK hookProc(int code, WPARAM wParam, LPARAM lParam);

	int holders = 0;
	bool running = false;
	std::atomic<bool> failed = false;
	std::atomic<DWORD> threadId = 0;
	std::atomic<bool> stopRequested = false;
	std::thread thread;
};

} // namespace qs::windows
