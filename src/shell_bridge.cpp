#include "shell_bridge.hpp"

#include <qlogging.h>

namespace qs::windows {

namespace {

ShellBridge* installed = nullptr;

}

ShellBridge* ShellBridge::instance() {
	if (installed == nullptr) qFatal("The shell bridge is used before the shell installed it");
	return installed;
}

void ShellBridge::install(ShellBridge* bridge) { installed = bridge; }

} // namespace qs::windows
