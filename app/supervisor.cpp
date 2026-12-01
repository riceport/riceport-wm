#include "supervisor.hpp"

#include <windows.h>

#include <deque>
#include <vector>

namespace riceport::wm {

namespace {

constexpr ULONGLONG RESTART_WINDOW_MS = 60 * 1000;
constexpr size_t MAX_RESTARTS = 5;

} // namespace

void superviseShell(const std::wstring& commandLine) {
	std::deque<ULONGLONG> restarts;
	for (;;) {
		std::vector<wchar_t> mutableLine(commandLine.begin(), commandLine.end());
		mutableLine.push_back(L'\0');
		STARTUPINFOW startup {sizeof(startup)};
		PROCESS_INFORMATION process {};
		if (!CreateProcessW(nullptr, mutableLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
			return;
		CloseHandle(process.hThread);
		WaitForSingleObject(process.hProcess, INFINITE);
		DWORD exitCode = 0;
		GetExitCodeProcess(process.hProcess, &exitCode);
		CloseHandle(process.hProcess);
		if (exitCode == 0) return;

		const auto now = GetTickCount64();
		while (!restarts.empty() && now - restarts.front() > RESTART_WINDOW_MS) restarts.pop_front();
		if (restarts.size() >= MAX_RESTARTS) return;
		restarts.push_back(now);
		Sleep(static_cast<DWORD>(500 * restarts.size()));
	}
}

} // namespace riceport::wm
