// OS services of the session module (system layer): folders, files, processes, detached start.
// Paths are UTF-8. The Windows implementation is os_win.cpp, the POSIX one os_posix.cpp.
//
// The platform layer is the home of spawn_detached and the folder layout; until kt_platform_core
// grows them, the session module carries the small subset it needs here.
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "base/error.h"
#include "session/ids.h"
#include "session/journal.h"

namespace kt::session::os {

// ------------------------------------------------------------------------------ folders

struct Paths {
    std::string runtime;          // sockets and registry
    std::string run_sessions;     // <runtime>/sessions: <id>.json, <id>.sock
    std::string state;            // survives a reboot
    std::string state_sessions;   // <state>/sessions/<id>/: journal, checkpoints, record.json
    std::string logs;
};

// The per-user folders, created and checked (0700, owned by the user, not a symlink). Test
// overrides: KEEPTERM_RUNTIME_DIR and KEEPTERM_STATE_DIR. KEEPTERM_PROFILE=<name> selects
// separate folders and endpoints (--profile).
Result<Paths> paths();
std::string profile();

// Session endpoint: a socket path on POSIX, a pipe name on Windows.
std::string endpoint_name(const Paths&, const SessionId&, bool integration = false);
#ifndef _WIN32
// The socket folder when KEEPTERM_RUNTIME_DIR is not set: the first candidate under which a
// session socket (<dir>/sessions/<id>.int.sock) fits sun_path, else the last one. A long
// XDG_RUNTIME_DIR (or TMPDIR on macOS) left no session able to start.
std::string pick_runtime_dir(const std::vector<std::string>& candidates);
#endif
// The running GUI's control endpoint: <runtime>/control.sock, or the user's pipe
// prefix + "control" on Windows.
std::string control_endpoint_name(const Paths&);
// Session ids that have an endpoint (socket file or pipe), integration endpoints skipped.
std::vector<SessionId> list_endpoints(const Paths&);

// ------------------------------------------------------------------------------ files

std::string join(std::string_view a, std::string_view b);
bool exists(const std::string& path);
bool is_dir(const std::string& path);
Result<std::string> read_file(const std::string& path, std::size_t max_bytes = 64u << 20);
// Temp file + fsync + rename; user-only permissions.
Result<void> write_file_atomic(const std::string& path, std::string_view data);
Result<void> make_private_dir(const std::string& path);   // mkdir -p, 0700 / protected DACL
std::vector<std::string> list_dir(const std::string& path);   // names, no "." / ".."
Result<void> remove_file(const std::string& path);
Result<void> rename_file(const std::string& from, const std::string& to);
Result<void> remove_tree(const std::string& path);
Result<void> fsync_dir(const std::string& path);           // POSIX; no-op on Windows

// An append-only file for records that must outlive a crash of the process or of the machine.
// append() is one write() on an O_APPEND descriptor (FILE_APPEND_DATA on Windows): the bytes reach
// the OS cache whole before it returns, so a killed process loses nothing it appended, and
// concurrent writers never interleave inside one append. sync() pushes everything appended so far
// to the device (F_FULLFSYNC on macOS, fdatasync on Linux, FlushFileBuffers on Windows); after it
// returns the data survives a power cut. open() creates the file (0600) and its folder, fsyncs the
// folder when it created the file, and when the file does not end with '\n' (a writer died in the
// middle of a line) appends one, so the torn line stays alone and the next one starts clean.
// append() and sync() may run on different threads.
class AppendFile {
public:
    virtual ~AppendFile() = default;
    virtual Result<void> append(std::string_view data) = 0;
    virtual Result<void> sync() = 0;
};
Result<std::unique_ptr<AppendFile>> open_append_file(const std::string& path);
uint64_t unix_ms();
std::string home_dir();

// Journal storage: the file is allocated to `total` bytes up front. The mapped
// store is used unless `force_fallback`, the folder is on a network or FUSE file system, or the
// mapping fails; then the buffered fallback.
Result<std::unique_ptr<journal::JournalStore>> open_journal_store(const std::string& path, std::size_t total,
                                                                  bool force_fallback, std::string* why_fallback);

// ------------------------------------------------------------------------------ processes

uint32_t current_pid();
// Windows: creation FILETIME; Linux: starttime ticks since boot; macOS: start in microseconds
// since the epoch. 0 when the process does not exist or cannot be queried.
uint64_t process_start_time(uint32_t pid);
bool process_matches(uint32_t pid, uint64_t start_time);
// Start-time-checked SIGKILL / TerminateProcess.
Result<void> kill_process(uint32_t pid, uint64_t start_time);
// Ends a program politely, then for sure: POSIX SIGTERM to it (to its process group when it leads
// one, so the helpers it started go too), SIGKILL after `grace`; Windows TerminateProcess.
// Returns once the process is gone, or an error when it would not go.
Result<void> end_process(uint32_t pid, uint64_t start_time, std::chrono::milliseconds grace);

// Tests (macOS): with KEEPTERM_LEAKS_DIR set, runs `leaks <own pid>` and writes its report to
// <dir>/keepterm-<pid>.leaks, ending with a line "leaks exit <status>" (0: none, 1: leaks). Called
// by the session host once its Host is gone; `leaks --atExit` cannot be used on the tests because
// it stops the middle process of the host's double fork. Elsewhere it does nothing.
void leak_report_at_exit();
// Ends this process at once with `code`: no atexit handlers, no destructors. On Windows without
// ExitProcess: it runs every DLL's (and the exe's TLS) process-detach code after it has killed the
// other threads, and a lock one of them held (the heap's, a sanitizer runtime's, the loader's)
// leaves the process hanging there for good, its files (the history's writer.lock) still open.
[[noreturn]] void exit_now(int code);

struct BootId {
    std::array<uint8_t, 16> bytes{};
    bool exact = false;   // Linux boot_id: a mismatch is final
};
BootId boot_id();
std::string hex(std::span<const uint8_t> bytes);

std::string self_exe();

// spawn_detached for the session host: `args` is the full argv (args[0] = the
// program); "{ready}" in it is replaced by the inherited ready fd or handle value. Waits up to
// `timeout` for the child's ready line and returns it ("OK <pid>" or "ERR ..."). Without
// "{ready}" in `args` it starts a plain background process and returns at once.
// The spawner alone decides whether the child is taken: a child that reported ready but was not
// taken in time ends (POSIX: the spawner acknowledges the line it takes and closes the channel
// unacknowledged on a timeout; Windows: the spawner ends the child on a timeout). A child written
// off never lives on unseen. `before_wait` (tests) runs once the child is started, before the
// spawner reads the channel.
struct Spawned {
    uint32_t pid = 0;
    std::string ready_line;
    bool may_end_with_gui = false;   // Windows: inside a job that forbids breakaway
};
Result<Spawned> spawn_detached(const std::vector<std::string>& args, std::chrono::milliseconds timeout,
                               const std::function<void()>& before_wait = {});

// Host side of the ready channel: writes `line` + "\n" and closes the handle. Idempotent.
// False when the spawner did not take the line: it gave up waiting (timeout) and nobody will use
// this host. POSIX: waits for the spawner's acknowledgement (two minutes at most).
bool signal_ready(int64_t handle, std::string_view line);

// The environment a detached child gets: `env` (NAME=value entries), and on macOS for a session
// host (args[1] == "--session-host") the allocator's space-efficient mode, MallocSpaceEfficient=1,
// with the marker KEEPTERM_HOST_MALLOC=1, unless MallocSpaceEfficient is set already. The default
// macOS 27 allocator kept a flooded host's emptied regions dirty, about twice its live heap.
std::vector<std::string> detached_environment(const std::vector<std::string>& args, std::vector<std::string> env);

// Host process setup: no console, stdio to the null device (or to KEEPTERM_HOST_LOG), umask
// 077, SIGPIPE ignored, Linux subreaper (basic containment); the allocator setting that
// detached_environment added is taken out of the environment again (the allocator read it at
// start), so the shell and its children do not inherit it. Returns true when the subreaper is
// set.
bool host_process_setup();

// Gives the free memory the allocator keeps back to the OS (macOS malloc pressure relief, glibc
// malloc_trim, the Windows CRT heap); a no-op where there is no such call. The host calls it once
// after a flood has ended, so its footprint returns to what it holds.
void release_free_memory();
// Bytes the allocator has handed out and not got back (macOS: every malloc zone; glibc:
// mallinfo2; Windows: the process heap's HeapSummary); 0 where there is no such call.
uint64_t heap_in_use();

// Pushes the memory of a session's programs out to swap or the compression store, so an idle
// session costs little until it is used again (its pages then come back on demand, the first
// touch a little slower). Linux: memory.reclaim of the session cgroup's work/ (`cgroup` is the
// containment handle, relative to the cgroup2 mount; empty: no cgroup, nothing to do; without a
// memory controller the write fails and nothing happens). Windows: the working set of each of
// `pids`. macOS has no call for another process: a no-op. Best effort and silent: whatever fails
// is skipped, nothing is reported or thrown. It may take seconds (the kernel writes to swap):
// call it off any thread that serves clients.
void reclaim_memory(const std::string& cgroup, const std::vector<uint32_t>& pids) noexcept;
#ifdef __linux__
// The cgroup directory whose memory reclaim_memory asks for: the session cgroup's work/ (the
// programs; host/ keeps the host, whose pages serve its clients).
std::string reclaim_cgroup_dir(const std::string& cgroup);
// The cgroup step over an explicit cgroup directory (tests: a fake tree): asks memory.reclaim for
// what memory.current says the group holds. False when nothing could be asked.
bool reclaim_cgroup(const std::string& dir) noexcept;
#endif

// Calls `cb` on its own thread when the host should save its history: SIGTERM, SIGHUP, SIGINT
// and SIGQUIT on POSIX (`final` = true; the host then ends), WM_QUERYENDSESSION (`final` =
// false) and WM_ENDSESSION (`final` = true) on Windows. POSIX: call it before any
// other thread starts, it blocks those signals in the calling thread.
void watch_shutdown(std::function<void(bool final)> cb);

std::string getenv_utf8(const char* name);

// Anonymous read-write memory straight from the OS, outside the heap: a page costs memory only
// once it is written, so a buffer sized for the worst case costs what is used. One mapping for
// the buffer's lifetime: no reallocation, no heap fragmentation. Move-only.
class LazyPages {
public:
    LazyPages() = default;
    explicit LazyPages(std::size_t bytes);  // rounded up to whole pages; throws std::bad_alloc
    LazyPages(LazyPages&& o) noexcept : p_(o.p_), n_(o.n_) {
        o.p_ = nullptr;
        o.n_ = 0;
    }
    LazyPages& operator=(LazyPages&& o) noexcept;
    LazyPages(const LazyPages&) = delete;
    LazyPages& operator=(const LazyPages&) = delete;
    ~LazyPages();

    std::byte* data() const { return p_; }
    std::size_t size() const { return n_; }
    // Gives the whole pages inside [off, off + len) back to the OS; their contents are lost
    // (POSIX: they read as zero, Windows: undefined) and the next write takes a fresh page.
    void discard(std::size_t off, std::size_t len);
    // Bytes of the buffer in physical memory now (mincore, QueryWorkingSetEx); for tests.
    std::size_t resident_bytes() const;

    static std::size_t page_size();

private:
    std::byte* p_ = nullptr;
    std::size_t n_ = 0;
};

}  // namespace kt::session::os
