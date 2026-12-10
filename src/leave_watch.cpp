#include "leave_watch.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include <qcoreapplication.h>
#include <qdatetime.h>
#include <qfile.h>
#include <qloggingcategory.h>
#include <qstring.h>

#include "park_hook/leave_rules.hpp"

namespace qs::windows {

namespace {

Q_LOGGING_CATEGORY(logLeaveWatch, "riceport.wm.leave", QtWarningMsg);

constexpr auto SINK_CLASS = L"Riceport.LeaveWatch";

std::function<void(HWND)>& preparer() {
	static auto* prepare = new std::function<void(HWND)>();
	return *prepare;
}

std::atomic<HWND> gSink = nullptr; // NOLINT

// One window on its way out. The main thread may get to it after the app has stopped waiting.
struct Leaving {
	std::mutex lock;
	std::condition_variable done;
	bool finished = false;
	bool late = false;
};

// Every close with its wait, next to the pacing of the desktop slides and only when those are measured.
void note(HWND window, double ms, bool finished) {
	qCInfo(logLeaveWatch).nospace() << "Closing " << window << ": its app waited " << ms << " ms, " << (finished ? "scene up" : "no answer in time");
	static const auto measure = qEnvironmentVariableIntValue("RICEPORT_SLIDE_FRAMES") == 1;
	if (!measure) return;
	QFile file(qEnvironmentVariable("LOCALAPPDATA") + QStringLiteral("/Riceport/logs/close-wait.log"));
	if (!file.open(QIODevice::Append | QIODevice::Text)) return;
	file.write(QStringLiteral("%1 ventana %2: la app esperó %3 ms, %4\n")
	               .arg(QTime::currentTime().toString(QStringLiteral("HH:mm:ss.zzz")))
	               .arg(reinterpret_cast<quintptr>(window), 0, 16)
	               .arg(ms, 0, 'f', 1)
	               .arg(finished ? QStringLiteral("escena lista") : QStringLiteral("sin respuesta a tiempo"))
	               .toUtf8());
}

void hold(HWND window) {
	const auto began = std::chrono::steady_clock::now();
	auto leaving = std::make_shared<Leaving>();
	// Through the event loop: never in the middle of something else the main thread is doing.
	QMetaObject::invokeMethod(
	    QCoreApplication::instance(),
	    [leaving, window] {
		    {
			    auto guard = std::lock_guard(leaving->lock);
			    if (leaving->late) return;
		    }
		    if (preparer()) preparer()(window);
		    auto guard = std::lock_guard(leaving->lock);
		    leaving->finished = true;
		    leaving->done.notify_one();
	    },
	    Qt::QueuedConnection
	);
	auto finished = false;
	{
		auto guard = std::unique_lock(leaving->lock);
		finished = leaving->done.wait_for(guard, std::chrono::milliseconds(leaving::HOLD_MS), [&] { return leaving->finished; });
		leaving->late = !finished;
	}
	note(window, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count(), finished);
}

LRESULT CALLBACK sinkProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
	static const UINT leaves = RegisterWindowMessageW(leaving::MESSAGE);
	if (msg == leaves) {
		hold(reinterpret_cast<HWND>(wParam)); // NOLINT
		return 1;
	}
	return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

void watchLeaving(std::function<void(HWND)> prepare) {
	preparer() = std::move(prepare);
	static auto started = false; // NOLINT
	if (std::exchange(started, true)) return;
	std::thread([] {
		WNDCLASSEXW cls {};
		cls.cbSize = sizeof(cls);
		cls.lpfnWndProc = &sinkProc;
		cls.hInstance = GetModuleHandleW(nullptr);
		cls.lpszClassName = SINK_CLASS;
		if (RegisterClassExW(&cls) == 0) return;
		auto* sink = CreateWindowExW(0, SINK_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, cls.hInstance, nullptr);
		if (sink == nullptr) return;
		ChangeWindowMessageFilterEx(sink, RegisterWindowMessageW(leaving::MESSAGE), MSGFLT_ALLOW, nullptr);
		gSink.store(sink);
		MSG msg {};
		while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
	}).detach();
}

void announcesLeaving(HWND window, bool announces) {
	auto* sink = gSink.load();
	if (announces && sink != nullptr) {
		if (GetPropW(window, leaving::PROP) != sink) SetPropW(window, leaving::PROP, sink);
	} else if (!announces && IsWindow(window)) {
		RemovePropW(window, leaving::PROP);
	}
}

} // namespace qs::windows
