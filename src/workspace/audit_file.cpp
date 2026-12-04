#include "workspace/audit_file.h"

#include <chrono>

#include "base/log.h"
#include "session/os.h"

namespace kt::ws {

AuditFile::AuditFile(std::string dir, IClock& clock, std::size_t max_pending_bytes, std::chrono::milliseconds retry)
    : dir_(std::move(dir)), clock_(clock), max_pending_(max_pending_bytes), retry_(retry) {
    syncer_ = std::thread([this] { sync_loop(); });
}

AuditFile::~AuditFile() {
    {
        std::lock_guard lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (syncer_.joinable()) syncer_.join();
    (void)flush();
}

void AuditFile::fail_locked(const std::string& what) {
    last_error_ = what;
    if (!failing_) kt::log::warn("audit", "the audit journal cannot be written: " + what);
    failing_ = true;
    drop_excess_locked();
}

void AuditFile::drop_excess_locked() {
    while (pending_bytes_ > max_pending_ && !pending_.empty()) {
        pending_bytes_ -= pending_.front().size();
        pending_.pop_front();
        ++lost_;
    }
}

void AuditFile::write_pending_locked() {
    if (pending_.empty() && lost_ == 0) return;
    const std::string name = audit_file_name(clock_.unix_ms());
    if (!file_ || name != file_name_) {
        if (file_) {
            (void)file_->sync();   // the old month's file: its last lines reach the disk too
            ++syncs_;
        }
        file_.reset();
        auto f = session::os::open_append_file(dir_ + "/" + name);
        if (!f) return fail_locked(f.error().what);
        file_ = std::shared_ptr<session::os::AppendFile>(std::move(*f));
        file_name_ = name;
    }
    if (lost_ > 0) {
        json::Value v = json::Value::object();
        v.set("v", json::Value::integer(kAuditVersion));
        v.set("event", json::Value::string("audit_lost"));
        v.set("time", json::Value::string(iso8601_ms(clock_.unix_ms())));
        v.set("lines", json::Value::integer(static_cast<std::int64_t>(lost_)));
        if (auto r = file_->append(v.dump(false) + "\n"); !r) {
            file_.reset();   // reopen next time: a torn tail gets its '\n' first
            return fail_locked(r.error().what);
        }
        lost_ = 0;
        dirty_ = true;
    }
    while (!pending_.empty()) {
        if (auto r = file_->append(pending_.front()); !r) {
            file_.reset();
            return fail_locked(r.error().what);
        }
        pending_bytes_ -= pending_.front().size();
        pending_.pop_front();
        dirty_ = true;
    }
    if (failing_) kt::log::info("audit", "the audit journal is written again");
    failing_ = false;
}

void AuditFile::append(std::string line) {
    {
        std::lock_guard lk(mu_);
        pending_bytes_ += line.size();
        pending_.push_back(std::move(line));
        write_pending_locked();
    }
    cv_.notify_all();
}

bool AuditFile::flush() {
    std::shared_ptr<session::os::AppendFile> f;
    bool ok = false;
    {
        std::lock_guard lk(mu_);
        write_pending_locked();
        f = file_;
        ok = pending_.empty();
        dirty_ = false;
    }
    if (f) {
        if (auto r = f->sync(); !r) {
            std::lock_guard lk(mu_);
            last_error_ = r.error().what;
            return false;
        }
        std::lock_guard lk(mu_);
        ++syncs_;
    }
    return ok;
}

void AuditFile::sync_loop() {
    std::unique_lock lk(mu_);
    while (!stop_) {
        cv_.wait_for(lk, retry_, [this] { return stop_ || dirty_; });
        if (stop_) break;
        if (!pending_.empty() || lost_ > 0) write_pending_locked();   // retry after a failure
        if (!dirty_ && !sync_failed_) continue;
        dirty_ = false;
        auto f = file_;
        lk.unlock();
        auto r = f ? f->sync() : Result<void>{};
        lk.lock();
        if (!r) {
            last_error_ = r.error().what;
            sync_failed_ = true;   // again at the next wake-up, within `retry_`
        } else {
            sync_failed_ = false;
            if (f) ++syncs_;
        }
    }
}

std::uint64_t AuditFile::syncs() const {
    std::lock_guard lk(mu_);
    return syncs_;
}

std::size_t AuditFile::pending() const {
    std::lock_guard lk(mu_);
    return pending_.size();
}

std::string AuditFile::last_error() const {
    std::lock_guard lk(mu_);
    return last_error_;
}

}  // namespace kt::ws
