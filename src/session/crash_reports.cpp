#include "session/crash_reports.h"

#include <string>

#include "base/crash.h"
#include "session/os.h"

namespace kt::session {

void install_crash_reports(std::string_view role, const char* version) {
    auto p = os::paths();
    if (!p || p->logs.empty()) return;
    crash::Options o;
    o.dir = os::join(p->logs, "crashes");
    o.version = version ? version : "";
    o.role = std::string(role);
    (void)crash::install(o);
}

}  // namespace kt::session
