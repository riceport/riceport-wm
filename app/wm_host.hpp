#pragma once

#include <string>

namespace riceport::wm {

class Hub;

int runWindowManager(Hub& hub, const std::wstring& shellCommandLine, bool session);

} // namespace riceport::wm
