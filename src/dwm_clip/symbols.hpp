#pragma once

#include "protocol.hpp"
#include <string>

namespace qs::windows::dwmclip {

bool resolveSymbols(Configuration& config, std::wstring& error);

} // namespace qs::windows::dwmclip
