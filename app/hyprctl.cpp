#include "pipes.hpp"

#include <cstdio>
#include <string>
#include <string_view>

namespace {

std::string toUtf8(const std::wstring& text) {
	const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
	std::string result(size, '\0');
	if (size != 0) WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr);
	return result;
}

int usage(FILE* output, int status) {
	std::fputs("Usage: hyprctl [-j] <command> [arguments...]\n"
	           "       hyprctl [-j] --batch '<command>; <command>'\n", output);
	return status;
}

bool requestFailed(std::string_view reply) {
	return reply == "shell not connected" || reply == "shell did not answer" || reply == "shell not ready"
	    || reply == "unknown request" || reply == "no such option" || reply == R"({"error": "no such option"})"
	    || reply.starts_with("invalid ") || reply.starts_with("missing ") || reply.starts_with("unknown hyprsunset")
	    || reply.starts_with("could not ");
}

}

int wmain(int argc, wchar_t** argv) {
	bool json = false;
	bool batch = false;
	bool parseOptions = true;
	std::wstring command;
	for (int i = 1; i < argc; ++i) {
		const std::wstring_view arg = argv[i];
		if (parseOptions && arg == L"--") {
			parseOptions = false;
		} else if (parseOptions && arg == L"-j") {
			json = true;
		} else if (parseOptions && arg == L"--batch") {
			batch = true;
		} else if (parseOptions && (arg == L"-h" || arg == L"--help")) {
			return usage(stdout, 0);
		} else {
			if (!command.empty()) command += L' ';
			command += arg;
		}
	}
	if (command.empty()) return usage(stderr, 1);
	if (batch) command.insert(0, L"[[BATCH]]");
	if (json) command.insert(0, L"j/");
	const auto request = toUtf8(command);
	if (request.size() > 8192) {
		std::fputs("hyprctl: request is too long\n", stderr);
		return 1;
	}

	auto* pipe = riceport::wm::connectClientPipe(riceport::wm::requestPipe(), 2000);
	if (pipe == INVALID_HANDLE_VALUE) {
		std::fputs("hyprctl: riceport-wm is not running\n", stderr);
		return 1;
	}
	if (!riceport::wm::writeAll(pipe, request)) {
		CloseHandle(pipe);
		std::fputs("hyprctl: could not write request\n", stderr);
		return 1;
	}

	std::string reply;
	char buffer[4096];
	DWORD bytes = 0;
	while (ReadFile(pipe, buffer, sizeof(buffer), &bytes, nullptr) && bytes > 0) reply.append(buffer, bytes);
	CloseHandle(pipe);
	if (!reply.empty()) {
		std::fwrite(reply.data(), 1, reply.size(), stdout);
		if (reply.back() != '\n') std::fputc('\n', stdout);
	}
	return requestFailed(reply) ? 1 : 0;
}
