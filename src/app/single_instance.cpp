#include "app/single_instance.h"

#include <thread>

#include "platform/paths.h"

namespace kt::app {

InstanceClaim claim_instance(const InstanceOptions& opts) {
    InstanceClaim c;
    using clock = std::chrono::steady_clock;
    const auto try_lock = [&]() -> bool {
        auto l = store::LockFile::try_acquire(opts.lock_file);
        if (!l) {
            c.outcome = InstanceClaim::Outcome::error;
            c.detail = l.error().what;
            return false;
        }
        if (!*l) return false;
        c.lock = std::move(*l);
        c.outcome = InstanceClaim::Outcome::first;
        return true;
    };
    c.outcome = InstanceClaim::Outcome::unreachable;
    if (try_lock()) return c;
    if (c.outcome == InstanceClaim::Outcome::error) return c;
    // keepterm restart: the old window lets go of the lock when it has saved and quit.
    for (const auto until = clock::now() + opts.wait_free; clock::now() < until;) {
        std::this_thread::sleep_for(opts.retry);
        if (try_lock()) return c;
        if (c.outcome == InstanceClaim::Outcome::error) return c;
    }
    // Another window holds it: it may still be starting (the lock comes before its control
    // endpoint), so ask until it answers. When it quits meanwhile, the lock is ours.
    const auto until = clock::now() + opts.wait_answer;
    for (;;) {
        if (opts.activate && opts.activate()) {
            c.outcome = InstanceClaim::Outcome::handed_over;
            c.detail = "keepterm already runs for this profile: its window was brought to the front";
            return c;
        }
        if (try_lock()) return c;
        if (c.outcome == InstanceClaim::Outcome::error) return c;
        if (clock::now() >= until) break;
        std::this_thread::sleep_for(opts.retry);
    }
    c.outcome = InstanceClaim::Outcome::unreachable;
    c.detail = "another keepterm holds " + platform::paths::to_utf8(opts.lock_file) +
               " and does not answer on its control endpoint; nothing was started";
    return c;
}

}  // namespace kt::app
