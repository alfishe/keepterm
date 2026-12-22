// Internal entry points of the Windows backends (pty_win.cpp selects between them).
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "pty/pty.h"

namespace kt::pty::win {

bool conpty_available();
Result<std::unique_ptr<IPty>> spawn_conpty(const SpawnSpec&);
// keepterm-conhost.exe (the OpenConsole backend): KEEPTERM_CONHOST if set, else next to this exe.
std::optional<std::wstring> openconsole_path();
// Windows 8 or later: the console driver that ConPTY and OpenConsole need (not on Windows 7).
bool console_driver_available();
Result<std::unique_ptr<IPty>> spawn_openconsole(const SpawnSpec&, const std::wstring& conhost_exe);
Result<std::unique_ptr<IPty>> spawn_agent(const SpawnSpec&);

}  // namespace kt::pty::win
