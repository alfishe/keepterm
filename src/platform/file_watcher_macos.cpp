// FileWatcher on macOS: one FSEvents stream with file-level events on a private serial
// dispatch queue. The stream is rebuilt when the folder set changes.
//
// FSEvents is recursive, the interface is not: the subfolders of the watched folders are excluded
// from the stream (FSEventStreamSetExclusionPaths, filtered by fseventsd, so the process is not
// even woken), and a new subfolder rebuilds the stream. keepterm's state folder (every host's
// journal and history) sits under its config folder, and without the exclusion every host and
// window paid for every other host's writes. The OS takes at most 8 exclusions per stream: past
// that the remaining subfolders still deliver, and deliver() drops their events.
//
// FSEvents reports canonical paths (/private/var/... for /var/...), so each folder is
// matched by its realpath. Flags of one event may be coalesced (created + modified +
// removed); the current existence of the file decides between changed and removed.
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdlib>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include "platform/file_watcher.h"

namespace kt::platform {
namespace {

struct Dir {
    std::filesystem::path user;  // as passed to add_dir
    std::string real;            // realpath, no trailing slash
};

std::string real_path(const std::filesystem::path& p) {
    char buf[PATH_MAX];
    if (::realpath(p.c_str(), buf)) return std::string(buf);
    return p.string();
}

class FsEventsWatcher final : public FileWatcher {
public:
    explicit FsEventsWatcher(Callback cb)
        : cb_(std::move(cb)), queue_(dispatch_queue_create("keepterm.file_watcher", DISPATCH_QUEUE_SERIAL)) {}

    ~FsEventsWatcher() override {
        {
            std::lock_guard lock(mu_);
            stop_stream();
        }
        dispatch_sync_f(queue_, nullptr, [](void*) {});  // drain callbacks already queued
        dispatch_release(queue_);
    }

    Result<void> add_dir(const std::filesystem::path& dir) override {
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) return make_error(Errc::invalid_argument, "not a folder");
        std::lock_guard lock(mu_);
        for (const auto& d : dirs_)
            if (d.user == dir) return {};
        dirs_.push_back({dir, real_path(dir)});
        return restart_stream();
    }

    void remove_dir(const std::filesystem::path& dir) override {
        std::lock_guard lock(mu_);
        std::erase_if(dirs_, [&](const Dir& d) { return d.user == dir; });
        [[maybe_unused]] auto r = restart_stream();
    }

private:
    static constexpr size_t kMaxExclusions = 8;  // FSEventStreamSetExclusionPaths limit

    static void on_events(ConstFSEventStreamRef, void* info, size_t n, void* paths,
                          const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
        auto* self = static_cast<FsEventsWatcher*>(info);
        self->count_os_events(n);
        if (n > 0 && ids[n - 1] > self->last_id_.load()) self->last_id_.store(ids[n - 1]);  // only queue_ writes
        self->deliver(n, static_cast<char**>(paths), flags);
    }

    void deliver(size_t n, char** paths, const FSEventStreamEventFlags flags[]) {
        std::vector<FsEvent> out;
        bool rebuild = false;
        {
            std::lock_guard lock(mu_);
            for (size_t i = 0; i < n; ++i) {
                const std::string p = paths[i];
                const FSEventStreamEventFlags f = flags[i];
                for (const auto& d : dirs_) {
                    if (f & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
                             kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagRootChanged)) {
                        if (p.starts_with(d.real)) out.push_back({FsEvent::Kind::overflow, d.user, {}});
                        continue;
                    }
                    if (p.size() <= d.real.size() + 1 || !p.starts_with(d.real) || p[d.real.size()] != '/') continue;
                    const std::string name = p.substr(d.real.size() + 1);
                    if (name.find('/') != std::string::npos) continue;  // not a direct child
                    if (f & kFSEventStreamEventFlagItemIsDir) {
                        // A subfolder appeared (or went): exclude it from now on.
                        if (f & (kFSEventStreamEventFlagItemCreated | kFSEventStreamEventFlagItemRenamed)) rebuild = true;
                        continue;
                    }
                    std::error_code ec;
                    const bool exists = std::filesystem::exists(p, ec);
                    out.push_back({exists ? FsEvent::Kind::changed : FsEvent::Kind::removed, d.user, name});
                }
            }
        }
        if (rebuild) {
            // Not from inside the stream's own callback: queued after it on the same queue.
            dispatch_async_f(queue_, this, [](void* self) {
                auto* w = static_cast<FsEventsWatcher*>(self);
                std::lock_guard lock(w->mu_);
                if (w->stream_) [[maybe_unused]] auto r = w->restart_stream();
            });
        }
        if (!out.empty()) cb_(out);
    }

    // Direct subfolders of the watched folders (realpaths) that hold no watched folder, at most
    // kMaxExclusions.
    CFMutableArrayRef exclusions() const {
        CFMutableArrayRef arr = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        for (const auto& d : dirs_) {
            std::error_code ec;
            for (std::filesystem::directory_iterator it(d.real, ec), end; !ec && it != end; it.increment(ec)) {
                if (static_cast<size_t>(CFArrayGetCount(arr)) >= kMaxExclusions) return arr;
                std::error_code e2;
                if (!it->is_directory(e2) || it->is_symlink(e2)) continue;
                const std::string sub = d.real + "/" + it->path().filename().string() + "/";
                // Not a subfolder that is watched itself or holds a watched folder (an include in sub/).
                if (std::any_of(dirs_.begin(), dirs_.end(), [&](const Dir& o) { return (o.real + "/").starts_with(sub); }))
                    continue;
                CFStringRef s = CFStringCreateWithCString(nullptr, sub.c_str(), kCFStringEncodingUTF8);
                if (s) {
                    CFArrayAppendValue(arr, s);
                    CFRelease(s);
                }
            }
        }
        return arr;
    }

    void stop_stream() {
        if (!stream_) return;
        FSEventStreamStop(stream_);
        FSEventStreamInvalidate(stream_);
        FSEventStreamRelease(stream_);
        stream_ = nullptr;
    }

    Result<void> restart_stream() {
        stop_stream();
        if (dirs_.empty()) return {};
        CFMutableArrayRef arr = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        for (const auto& d : dirs_) {
            CFStringRef s = CFStringCreateWithCString(nullptr, d.real.c_str(), kCFStringEncodingUTF8);
            if (s) {
                CFArrayAppendValue(arr, s);
                CFRelease(s);
            }
        }
        FSEventStreamContext ctx{};
        ctx.info = this;
        stream_ = FSEventStreamCreate(nullptr, &FsEventsWatcher::on_events, &ctx, arr,
                                      // A rebuild resumes after the last event seen: nothing is lost in between.
                                      last_id_.load() ? last_id_.load() : kFSEventStreamEventIdSinceNow,
                                      0.03,
                                      kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
                                          kFSEventStreamCreateFlagWatchRoot);
        CFRelease(arr);
        if (!stream_) return make_error(Errc::os_error, "FSEventStreamCreate");
        CFMutableArrayRef excl = exclusions();
        if (CFArrayGetCount(excl) > 0) FSEventStreamSetExclusionPaths(stream_, excl);
        CFRelease(excl);
        FSEventStreamSetDispatchQueue(stream_, queue_);
        if (!FSEventStreamStart(stream_)) {
            FSEventStreamInvalidate(stream_);
            FSEventStreamRelease(stream_);
            stream_ = nullptr;
            return make_error(Errc::os_error, "FSEventStreamStart");
        }
        return {};
    }

    Callback cb_;
    dispatch_queue_t queue_;
    std::recursive_mutex mu_;
    std::vector<Dir> dirs_;
    FSEventStreamRef stream_ = nullptr;
    std::atomic<FSEventStreamEventId> last_id_{0};  // written on queue_ only
};

}  // namespace

Result<std::unique_ptr<FileWatcher>> FileWatcher::create(Callback cb) {
    return std::unique_ptr<FileWatcher>(new FsEventsWatcher(std::move(cb)));
}

}  // namespace kt::platform
