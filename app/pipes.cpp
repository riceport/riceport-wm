#include "pipes.hpp"

#include <sddl.h>

#include <memory>
#include <vector>

namespace riceport::wm {

namespace {

std::wstring userSid() {
	HANDLE token = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return L"unknown";
	DWORD size = 0;
	GetTokenInformation(token, TokenUser, nullptr, 0, &size);
	std::vector<BYTE> buffer(size);
	std::wstring result = L"unknown";
	if (size != 0 && GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
		LPWSTR text = nullptr;
		if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &text)) {
			result = text;
			LocalFree(text);
		}
	}
	CloseHandle(token);
	return result;
}

} // namespace

std::wstring pipeBase() {
	DWORD session = 0;
	ProcessIdToSessionId(GetCurrentProcessId(), &session);
	return L"\\\\.\\pipe\\riceport-wm." + userSid() + L"." + std::to_wstring(session);
}

std::wstring requestPipe() { return pipeBase() + L".socket"; }
std::wstring eventPipe() { return pipeBase() + L".socket2"; }
std::wstring providerPipe() { return pipeBase() + L".provider"; }

HANDLE createServerPipe(const std::wstring& name, DWORD openMode) {
	const auto sddl = L"D:P(A;;GA;;;" + userSid() + L")(A;;GA;;;SY)";
	PSECURITY_DESCRIPTOR descriptor = nullptr;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
	        sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr
	    ))
		return INVALID_HANDLE_VALUE;
	SECURITY_ATTRIBUTES attributes {sizeof(attributes), descriptor, FALSE};
	auto* pipe = CreateNamedPipeW(
	    name.c_str(),
	    openMode,
	    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
	    PIPE_UNLIMITED_INSTANCES,
	    64 * 1024,
	    64 * 1024,
	    0,
	    &attributes
	);
	LocalFree(descriptor);
	return pipe;
}

HANDLE connectClientPipe(const std::wstring& name, DWORD timeoutMs, DWORD access) {
	const auto deadline = GetTickCount64() + timeoutMs;
	for (;;) {
		auto* pipe = CreateFileW(name.c_str(), access, 0, nullptr, OPEN_EXISTING, 0, nullptr);
		if (pipe != INVALID_HANDLE_VALUE) return pipe;
		if (GetLastError() != ERROR_PIPE_BUSY) return INVALID_HANDLE_VALUE;
		const auto now = GetTickCount64();
		if (now >= deadline) return INVALID_HANDLE_VALUE;
		WaitNamedPipeW(name.c_str(), static_cast<DWORD>(deadline - now));
	}
}

bool writeAll(HANDLE pipe, const std::string& data) {
	size_t offset = 0;
	while (offset < data.size()) {
		DWORD written = 0;
		if (!WriteFile(pipe, data.data() + offset, static_cast<DWORD>(data.size() - offset), &written, nullptr))
			return false;
		offset += written;
	}
	return true;
}

bool readLine(HANDLE pipe, std::string& buffer, std::string& line) {
	for (;;) {
		const auto newline = buffer.find('\n');
		if (newline != std::string::npos) {
			line = buffer.substr(0, newline);
			buffer.erase(0, newline + 1);
			return true;
		}
		char chunk[4096];
		DWORD read = 0;
		if (!ReadFile(pipe, chunk, sizeof(chunk), &read, nullptr) || read == 0) return false;
		buffer.append(chunk, read);
	}
}

} // namespace riceport::wm
