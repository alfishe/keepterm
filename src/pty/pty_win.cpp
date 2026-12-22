// Windows PTY backend selection. ConPty and OpenConsole (an extended feature): conpty_win.cpp;
// the console agent: agent_pty_win.cpp (host side) and agent/console_agent_win.cpp (the role).
//
// `auto` takes OpenConsole first when extended.openconsole is on (the default) and
// keepterm-conhost.exe is there, then ConPTY where it exists, then the agent. An OpenConsole
// spawn that fails before the program runs falls back the same way, and every later `auto` spawn
// in this process skips OpenConsole.

#include <atomic>
#include <mutex>

#include "base/log.h"
#include "pty/backends_win.h"
#include "pty/pty.h"

namespace kt::pty {
namespace {

std::atomic<bool> g_openconsole_failed{false};
std::mutex g_failure_mutex;
std::string g_failure;  // under g_failure_mutex

BackendKind fallback_kind() { return win::conpty_available() ? BackendKind::ConPty : BackendKind::ConsoleAgent; }

Result<std::unique_ptr<IPty>> spawn_kind(const SpawnSpec& spec, BackendKind kind, bool forced) {
    if (kind == BackendKind::ConPty) {
        auto r = win::spawn_conpty(spec);
        // CreatePseudoConsole failing under `auto` falls back to the agent once.
        if (!r && !forced && r.error().what.rfind("CreatePseudoConsole", 0) == 0) return win::spawn_agent(spec);
        return r;
    }
    return win::spawn_agent(spec);
}

}  // namespace

BackendKind resolve_backend(BackendChoice choice, const ExtendedOptions& ext) {
    switch (choice) {
        case BackendChoice::Agent: return BackendKind::ConsoleAgent;
        case BackendChoice::ConPty: return BackendKind::ConPty;
        default:
            // OpenConsole needs the setting, keepterm-conhost.exe and the console driver (Windows 8
            // or later); a failure in this process turns it off for the rest of the process. Then
            // feature detection: ConPTY's three functions must resolve.
            if (ext.openconsole && !g_openconsole_failed && win::console_driver_available() && win::openconsole_path())
                return BackendKind::OpenConsole;
            return fallback_kind();
    }
}

BackendCaps expected_caps(BackendKind k) {
    if (k == BackendKind::ConsoleAgent) return BackendCaps{16, false, false, false};
    return BackendCaps{0, true, true, true};
}

std::string openconsole_failure() {
    std::lock_guard l(g_failure_mutex);
    return g_failure;
}

Result<std::unique_ptr<IPty>> spawn(const SpawnSpec& spec, BackendChoice choice, const ExtendedOptions& ext) {
    if (choice == BackendChoice::Posix) return make_error(Errc::not_supported, "POSIX pty on Windows");
    if (spec.argv.empty()) return make_error(Errc::invalid_argument, "empty argv");
    const BackendKind kind = resolve_backend(choice, ext);
    if (kind == BackendKind::OpenConsole) {
        if (auto exe = win::openconsole_path()) {
            auto r = win::spawn_openconsole(spec, *exe);
            if (r) return r;
            // The program itself failing to start (it does not exist, ...) fails the same way on
            // every backend: no fallback. Every other error is the console host's.
            if (r.error().what.rfind("CreateProcessW", 0) == 0) return r;
            {
                std::lock_guard l(g_failure_mutex);
                g_failure = r.error().what;
            }
            g_openconsole_failed = true;
            log::warn("pty", "OpenConsole failed (" + r.error().what + "); using " +
                                 (fallback_kind() == BackendKind::ConPty ? "ConPTY" : "the console agent"));
        }
        return spawn_kind(spec, fallback_kind(), false);
    }
    return spawn_kind(spec, kind, choice == BackendChoice::ConPty);
}

}  // namespace kt::pty
