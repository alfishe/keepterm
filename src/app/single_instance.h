// The one window process of a profile (tdd/10 §3.2.6, tdd/08 "Two GUI instances").
//
// A window process owns the profile's workspace file and attaches its sessions: a second one
// would write the same state and attach the same hosts. The GUI start takes an exclusive lock
// on <state>/gui.lock before anything else (before the workspace loads, a host is attached, the
// global hotkey is registered or a window opens) and holds it while the process lives. A start
// that finds the lock taken asks the running window to come to the front and exits; nothing of
// the profile is touched. Anything that starts the app (the Dock, a launcher's hotkey, `open`,
// a second click on the binary) lands in the running window.
#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "store/file_io.h"

namespace kt::app {

struct InstanceClaim {
    enum class Outcome {
        first,          // this process holds the lock: start the window
        handed_over,    // another window holds it and answered: exit 0
        unreachable,    // another window holds it and never answered: exit 1, start nothing
        error,          // the lock file could not be opened: exit 1, start nothing
    };
    Outcome outcome = Outcome::error;
    std::unique_ptr<store::LockFile> lock;   // held for the process's life (first only)
    std::string detail;                      // for the message on stderr
};

struct InstanceOptions {
    std::filesystem::path lock_file;                         // <state>/gui.lock
    // keepterm restart: the old window still saves and quits; wait this long for its lock.
    std::chrono::milliseconds wait_free{0};
    // How long to keep asking a running window that does not answer yet (it may be starting).
    std::chrono::milliseconds wait_answer{10000};
    std::chrono::milliseconds retry{100};
    // Asks the running window to come to the front; true when it answered.
    std::function<bool()> activate;
};

InstanceClaim claim_instance(const InstanceOptions& opts);

}  // namespace kt::app
