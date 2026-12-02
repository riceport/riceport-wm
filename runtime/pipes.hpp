#pragma once

#include <windows.h>

#include <string>

namespace riceport::wm {

std::wstring pipeBase();
std::wstring requestPipe();
std::wstring eventPipe();
std::wstring providerPipe();

HANDLE createServerPipe(const std::wstring& name, DWORD openMode);
HANDLE connectClientPipe(const std::wstring& name, DWORD timeoutMs, DWORD access = GENERIC_READ | GENERIC_WRITE);

bool writeAll(HANDLE pipe, const std::string& data);
bool readLine(HANDLE pipe, std::string& buffer, std::string& line);

} // namespace riceport::wm
