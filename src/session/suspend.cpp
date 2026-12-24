#include "session/suspend.h"

#include <algorithm>
#ifndef _WIN32
#include <signal.h>
#endif
#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include "base/log.h"
#include "session/client.h"
#include "session/proc_chain.h"
#include "session/registry.h"

namespace kt::session {

namespace {

using Clock = std::chrono::steady_clock;

struct Outcome {
    std::atomic<int> state{0};   // 0 running, 1 saved, 2 killed, 3 failed
};

// What run_batch waits past the deadline for an ending from outside to show.
constexpr std::chrono::milliseconds kBatchGrace{1000};
constexpr std::chrono::milliseconds kOutsideGrace{800};

}  // namespace

std::chrono::milliseconds ask_share(std::chrono::milliseconds left) {
    // The rest of the budget is kept for ending the host from outside: listing its programs
    // reads the process table, which takes hundreds of ms on a loaded machine.
    const auto keep = std::clamp(left / 10, std::chrono::milliseconds(600), std::chrono::milliseconds(3000));
    return std::max(left - keep, std::chrono::milliseconds(200));
}

namespace {

bool running(const RegistryRecord& r) { return r.host.pid && os::process_matches(r.host.pid, r.host.start_time); }

void wait_gone(const RegistryRecord& r, Clock::time_point until) {
    while (running(r) && Clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(25));
}

// The programs under a host (the shell and whatever it started, in any process group), listed
// while the host still runs: once it is ended its terminal closes, the shell dies of the hangup
// and its children go to init, out of reach of a walk from the host. One read of the process
// table each time (a walk per process reads the whole table per process: seconds on a machine
// with thousands of them, under valgrind more than the budget). POSIX stops what it found, then
// reads again for what was started meanwhile; a stopped program neither forks nor exits.
std::vector<ProcEntry> list_descendants(uint32_t root) {
    std::vector<ProcEntry> out;
    for (int pass = 0; pass < 2; ++pass) {
        bool fresh = false;
        for (const ProcEntry& p : descendants(root)) {
            const bool known = std::any_of(out.begin(), out.end(),
                                           [&](const ProcEntry& o) { return o.pid == p.pid && o.start == p.start; });
            if (known) continue;
            fresh = true;
#ifndef _WIN32
            if (os::process_matches(p.pid, p.start)) (void)::kill(static_cast<pid_t>(p.pid), SIGSTOP);
#endif
            out.push_back(p);
        }
        if (!fresh) break;
    }
    return out;
}

void end_one(const Registry& reg, const DiscoveredSession& d, Clock::time_point deadline, Outcome& out) {
    const RegistryRecord& r = d.record;
    // Unresponsive (no HELLO within the probe's moment) may just be slow on a loaded machine:
    // it is asked too, within its share of the budget, before it is ended from outside.
    if (d.state == HostState::Live || d.state == HostState::Unresponsive) {
        proto::Kill k;
        k.mode = proto::KillMode::Suspend;
        // Each host has its own thread: the answer may take the budget, less a moment for the
        // kill from outside. A loaded machine (or a sanitizer build) can be slow to answer.
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        auto res = request_kill(r.endpoint, k, static_cast<int>(ask_share(left).count()));
        if (res && res->ok) {
            wait_gone(r, deadline);
            if (running(r)) log::warn("session", "suspend: " + r.id.str() + " answered but did not end in time, ending it");
        } else {
            log::warn("session", "suspend: " + r.id.str() + " did not answer (" +
                                     (res ? res->detail : res.error().what) + "), ending it");
        }
    }
    if (!running(r)) {
        out.state = 1;
        return;
    }
#ifndef _WIN32
    if (running(r)) (void)::kill(static_cast<pid_t>(r.host.pid), SIGSTOP);
#endif
    const std::vector<ProcEntry> kids = list_descendants(r.host.pid);
    (void)os::kill_process(r.host.pid, r.host.start_time);
    for (const ProcEntry& k : kids) (void)os::kill_process(k.pid, k.start);
    // SIGKILL is certain, but a big process (a sanitizer build maps terabytes) takes a while to
    // go on a loaded machine: wait up to the batch's grace after the deadline.
    wait_gone(r, std::max(Clock::now() + std::chrono::milliseconds(500), deadline + kOutsideGrace));
    if (running(r)) {
        out.state = 3;
        return;
    }
    // Ended from outside: its record and socket file stay behind; the folder is kept.
    reg.remove(r.id);
#ifndef _WIN32
    (void)os::remove_file(os::endpoint_name(reg.paths(), r.id));
    (void)os::remove_file(os::endpoint_name(reg.paths(), r.id, true));
#endif
    out.state = 2;
}

}  // namespace

SuspendReport suspend_all_hosts(const os::Paths& paths, const std::string& last, std::chrono::milliseconds budget) {
    const auto start = Clock::now();
    Registry reg(paths);
    std::vector<DiscoveredSession> all = reg.discover();
    std::vector<DiscoveredSession> first, tail;
    for (auto& d : all) {
        if (d.state == HostState::Stale || !running(d.record)) continue;
        (d.record.id.str() == last ? tail : first).push_back(std::move(d));
    }
    SuspendReport rep;
    auto run_batch = [&](std::vector<DiscoveredSession>& batch, Clock::time_point deadline) {
        // One thread per host: a host that hangs costs its own budget only. The threads are
        // detached with shared state, so a stuck OS call cannot hold the caller past the budget.
        std::vector<std::shared_ptr<Outcome>> outs;
        for (auto& d : batch) {
            auto o = std::make_shared<Outcome>();
            outs.push_back(o);
            std::thread([reg, d, deadline, o] { end_one(reg, d, deadline, *o); }).detach();
        }
        const auto hard = deadline + kBatchGrace;
        for (;;) {
            bool done = true;
            for (auto& o : outs) done = done && o->state.load() != 0;
            if (done || Clock::now() >= hard) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        for (auto& o : outs) {
            switch (o->state.load()) {
                case 1: ++rep.saved; break;
                case 2: ++rep.killed; break;
                default: ++rep.failed; break;
            }
        }
    };
    const auto end = start + budget;
    run_batch(first, tail.empty() ? end : end - budget / 4);
    run_batch(tail, end);
    log::info("session", "suspend: " + std::to_string(rep.saved) + " saved, " + std::to_string(rep.killed) + " ended, " +
                             std::to_string(rep.failed) + " still running");
    return rep;
}

}  // namespace kt::session
