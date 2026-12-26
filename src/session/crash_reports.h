// Crash reports of the keepterm processes (base/crash.h) go to <logs>/crashes of this profile.
#pragma once

#include <string_view>

namespace kt::session {

// Installs the crash handler for this process; role names it in the reports ("gui",
// "session-host", "mcp", ...). Without a logs folder nothing is installed.
void install_crash_reports(std::string_view role, const char* version);

}  // namespace kt::session
