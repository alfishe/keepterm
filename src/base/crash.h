// Crash reports. A process that dies on a fault (a bad memory access, an illegal
// instruction, an abort, an uncaught exception, a stack overflow) writes a report before it ends:
//
//   <dir>/crash-<unix time>-<pid>.txt   version, role, OS, the signal or exception, the faulting
//                                       address, registers, the stack (module + offset per
//                                       frame) and the loaded modules with their base addresses
//                                       and build ids (GNU build id, Mach-O UUID, PDB GUID+age)
//   <dir>/crash-<unix time>-<pid>.dmp   Windows: a minidump beside it
//
// The same text goes to stderr. Release binaries are stripped; the symbols are a separate
// release asset (keepterm-<os>-<arch>-symbols), and tools/symbolicate.py turns the frames into
// functions and lines. Afterwards the process ends as it would have without the handler: the
// signal is raised again with the default action (core dumps keep working), on Windows the
// exception code is the exit code.
//
// POSIX: the handler runs on its own stack (a stack overflow is reported too) and only makes
// async-signal-safe calls apart from the unwinder and the module list (as every in-process
// reporter). Windows: the report is written by a thread of its own, so a fault on an exhausted
// stack can still be reported. Not installed in sanitizer builds (their own reports are better).
#pragma once

#include <string>

namespace kt::crash {

struct Options {
    std::string dir;       // where the reports go (created if missing); UTF-8
    std::string version;   // "0.4.3"
    std::string role;      // "gui", "session-host", ...: which keepterm process it was
};

// Installs the handlers for the whole process; later calls only update nothing. Returns false
// when they are not installed (sanitizer build, no folder).
bool install(const Options& o);
bool installed();

// The folder the reports of this process go to ("" before install).
const std::string& report_dir();

}  // namespace kt::crash
