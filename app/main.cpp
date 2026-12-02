#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <string>

#include "hub.hpp"
#include "pipes.hpp"
#include "state_channel.hpp"
#include "supervisor.hpp"
#include "wm_host.hpp"

namespace {

using namespace riceport::wm;

void attachConsole() {
	auto* output = GetStdHandle(STD_OUTPUT_HANDLE);
	if (output != nullptr && output != INVALID_HANDLE_VALUE) return;
	if (AttachConsole(ATTACH_PARENT_PROCESS)) {
		FILE* stream = nullptr;
		freopen_s(&stream, "CONOUT$", "w", stdout);
		freopen_s(&stream, "CONOUT$", "w", stderr);
	}
}

std::string toUtf8(const std::wstring& text) {
	if (text.empty()) return {};
	const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
	std::string result(size, '\0');
	WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr);
	return result;
}

int runMessage(int argc, wchar_t** argv) {
	std::wstring request;
	for (int i = 2; i < argc; ++i) {
		if (!request.empty()) request += L' ';
		request += argv[i];
	}
	auto* pipe = connectClientPipe(requestPipe(), 2000);
	if (pipe == INVALID_HANDLE_VALUE) {
		std::fputs("riceport-wm is not running\n", stderr);
		return 1;
	}
	writeAll(pipe, toUtf8(request));
	std::string reply;
	char buffer[4096];
	DWORD read = 0;
	while (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0) reply.append(buffer, read);
	CloseHandle(pipe);
	std::printf("%s\n", reply.c_str());
	return reply == "ok" ? 0 : 1;
}

int runEvents() {
	auto* pipe = connectClientPipe(eventPipe(), 2000, GENERIC_READ);
	if (pipe == INVALID_HANDLE_VALUE) {
		std::fputs("riceport-wm is not running\n", stderr);
		return 1;
	}
	std::string buffer;
	std::string line;
	while (readLine(pipe, buffer, line)) {
		std::printf("%s\n", line.c_str());
		std::fflush(stdout);
	}
	CloseHandle(pipe);
	return 0;
}

std::wstring shellCommandLine() {
	const std::wstring line = GetCommandLineW();
	const auto flag = line.find(L"--shell ");
	if (flag == std::wstring::npos) return {};
	return line.substr(flag + 8);
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
	int argc = 0;
	auto** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	const std::wstring mode = argc > 1 ? argv[1] : L"";
	if (mode == L"msg") {
		attachConsole();
		return runMessage(argc, argv);
	}
	if (mode == L"events") {
		attachConsole();
		return runEvents();
	}

	auto* instance = CreateMutexW(nullptr, TRUE, L"Local\\RiceportWindowManager");
	if (instance == nullptr || GetLastError() == ERROR_ALREADY_EXISTS) return 2;

	Hub hub;
	if (!hub.start()) return 3;

	const auto shell = shellCommandLine();
	if (riceport::state::outOfProcess()) return runWindowManager(shell);
	if (!shell.empty()) {
		superviseShell(shell);
		return 0;
	}
	for (;;) Sleep(INFINITE);
}
