// The audit journal's file (kt_workspace_os): <state>/audit/audit-YYYY-MM.jsonl, append only.
//
// Durability: append() writes the line at once, on the caller's thread, with one write() on an
// O_APPEND descriptor (session::os::AppendFile), so the line is in the OS cache before append()
// returns and a crash or kill of keepterm loses nothing. A worker thread then syncs the file to
// the device (F_FULLFSYNC / fdatasync / FlushFileBuffers), coalescing bursts, so a power cut or a
// reboot loses at most the lines of the last few milliseconds; flush() (quit) syncs on the
// caller's thread. A line torn by a crash mid-write is ended with '\n' when the file is opened
// again, and readers skip it (parse_audit).
//
// Failures never reach the caller: a line that cannot be written waits in memory (up to
// `max_pending_bytes`, the oldest dropped beyond that and counted) and is retried with the next
// line, every few seconds and at flush(); when the file works again an audit_lost line says how
// many were dropped. Nothing is ever rewritten, truncated or deleted.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "workspace/audit.h"

namespace kt::session::os {
class AppendFile;
}

namespace kt::ws {

class AuditFile final : public IAuditSink {
public:
    // `retry`: how often lines that wait are tried again without a new line (and a failed sync).
    AuditFile(std::string dir, IClock& clock, std::size_t max_pending_bytes = 4u << 20,
              std::chrono::milliseconds retry = std::chrono::seconds(5));
    ~AuditFile() override;   // flush()
    AuditFile(const AuditFile&) = delete;
    AuditFile& operator=(const AuditFile&) = delete;

    void append(std::string line) override;
    // Writes what waits and syncs, on this thread. false: lines still wait (the file fails).
    bool flush();

    // Tests and diagnostics.
    std::uint64_t syncs() const;
    std::size_t pending() const;
    std::string last_error() const;

private:
    void write_pending_locked();
    void drop_excess_locked();
    void fail_locked(const std::string& what);
    void sync_loop();

    const std::string dir_;
    IClock& clock_;
    const std::size_t max_pending_;
    const std::chrono::milliseconds retry_;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::shared_ptr<session::os::AppendFile> file_;
    std::string file_name_;
    std::deque<std::string> pending_;
    std::size_t pending_bytes_ = 0;
    std::uint64_t lost_ = 0;
    bool failing_ = false;
    bool dirty_ = false;
    bool sync_failed_ = false;
    bool stop_ = false;
    std::uint64_t syncs_ = 0;
    std::string last_error_;
    std::thread syncer_;
};

}  // namespace kt::ws
