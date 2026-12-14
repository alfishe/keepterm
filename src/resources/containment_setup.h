// What the session host creates for its child before the spawn. Library
// kt_containment: the session host links it without the rest of kt_resources.
//
//   Windows  the job is created by the PTY backend; nothing to do here (None).
//   Linux    tier A/B: a session cgroup `keepterm-<profile>-<id>/{host,work}` inside a delegated
//            cgroup v2 subtree; the host moves itself into host/ and the child
//            joins work/ before exec. When the host's own cgroup is not delegated (a desktop
//            app scope) and systemd runs, step 2 first: the host asks the user manager for a
//            transient scope of its own with Delegate=yes (StartTransientUnit over D-Bus, through
//            busctl) and moves into it. Tier C: Subreaper when the host is one.
//   macOS    None: the PTY backend reports Tracked.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "resources/containment.h"

namespace kt::resources {

struct HostContainment {
    ContainmentKind kind = ContainmentKind::None;
    std::string handle;   // cgroup path relative to the cgroup2 mount
    int procs_fd = -1;    // work/cgroup.procs, open for writing (CLOEXEC)
    std::string note;     // what happened, for the host log
};

HostContainment setup_host_containment(std::string_view session_id, std::string_view profile, bool subreaper);
// Closes procs_fd after the spawn.
void release_host_containment(HostContainment&);

#ifdef __linux__
// The cgroup steps over an explicit environment, for tests on a fake tree.
struct CgroupEnv {
    std::string mount;          // cgroup2 mount point, "/sys/fs/cgroup"
    std::string self_cgroup;    // this process's cgroup path ("0::<path>" of /proc/self/cgroup)
    bool systemd = false;       // /run/systemd/system exists
    bool move_self = true;      // write our pid into host/cgroup.procs (false in tests)
    bool own_scope = false;     // self_cgroup is the scope step 2 created with Delegate=yes
};
// Whether `dir` (absolute) may be written into: owned by us, cgroup.procs and
// cgroup.subtree_control writable, and either marked delegated by systemd (user.delegate or
// trusted.delegate xattr), our own Delegate=yes scope (the user manager of systemd 255 sets no
// xattr on it), or no systemd at all.
bool cgroup_delegated(const std::string& dir, bool systemd, bool own_scope = false);
// Step 2. The scope's unit name, "keepterm-<profile>-<id>.scope" (characters a unit name does not
// take become '_'), and the busctl command that creates it around `pid`.
std::string own_scope_unit(std::string_view session_id, std::string_view profile);
std::vector<std::string> own_scope_command(std::string_view session_id, std::string_view profile, int pid);
// Runs the command and waits (at most 3 s) until /proc/self/cgroup names the scope. False, with
// the reason in `note`, when there is no user manager, busctl, or the call failed.
bool move_into_own_scope(std::string_view session_id, std::string_view profile, std::string& note);
// Step-2 scopes of this profile below `parent` (absolute) that never held a process (a host that
// died before systemd moved it in) and are older than `min_age`: systemd keeps such a scope
// active for good. Unit names. The age keeps a host that is moving in right now out of it.
std::vector<std::string> stale_own_scopes(const std::string& parent, std::string_view profile, int min_age_s = 60);
// Stops those units (busctl StopUnit, at most 3 s each). Best effort.
void stop_own_scopes(const std::vector<std::string>& units);
HostContainment setup_cgroup(const CgroupEnv&, std::string_view session_id, std::string_view profile);
// Removes empty session cgroups of earlier hosts of this profile below `parent`.
void sweep_session_cgroups(const std::string& parent, std::string_view profile);
// The "0::<path>" entry of /proc/self/cgroup text; empty for cgroup v1 only.
std::string unified_cgroup_path(std::string_view proc_self_cgroup);
#endif

}  // namespace kt::resources
