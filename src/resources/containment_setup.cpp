#include "resources/containment_setup.h"

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <thread>
#include <fstream>
#include <sstream>
#include <vector>
#endif

#ifdef __linux__
extern char** environ;
#endif

namespace kt::resources {

#ifdef __linux__
namespace {

constexpr long kCgroup2Magic = 0x63677270;

std::string read_text(const std::string& path) {
    std::ifstream f(path);
    if (!f) return {};
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool write_text(const std::string& path, std::string_view text) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const ssize_t n = ::write(fd, text.data(), text.size());
    ::close(fd);
    return n == static_cast<ssize_t>(text.size());
}

bool has_word(std::string_view list, std::string_view word) {
    std::size_t p = 0;
    while (p < list.size()) {
        while (p < list.size() && (list[p] == ' ' || list[p] == '\n')) ++p;
        std::size_t e = p;
        while (e < list.size() && list[e] != ' ' && list[e] != '\n') ++e;
        if (list.substr(p, e - p) == word) return true;
        p = e;
    }
    return false;
}

std::string prefix_of(std::string_view profile) {
    return "keepterm-" + std::string(profile.empty() ? "default" : profile) + "-";
}

}  // namespace

std::string unified_cgroup_path(std::string_view text) {
    std::size_t p = 0;
    while (p < text.size()) {
        std::size_t e = text.find('\n', p);
        if (e == std::string_view::npos) e = text.size();
        const std::string_view line = text.substr(p, e - p);
        if (line.substr(0, 3) == "0::") return std::string(line.substr(3));
        p = e + 1;
    }
    return {};
}

bool cgroup_delegated(const std::string& dir, bool systemd, bool own_scope) {
    struct stat st{};
    if (::stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid()) return false;
    if (::access((dir + "/cgroup.procs").c_str(), W_OK) != 0) return false;
    if (::access((dir + "/cgroup.subtree_control").c_str(), W_OK) != 0) return false;
    if (!systemd || own_scope) return true;
    // systemd 251+ marks delegated subtrees; writing into a managed one would break its view.
    for (const char* name : {"trusted.delegate", "user.delegate"}) {
        if (::getxattr(dir.c_str(), name, nullptr, 0) >= 0) return true;
    }
    return false;
}

void sweep_session_cgroups(const std::string& parent, std::string_view profile) {
    const std::string prefix = prefix_of(profile);
    DIR* d = ::opendir(parent.c_str());
    if (!d) return;
    std::vector<std::string> names;
    while (dirent* e = ::readdir(d)) {
        if (std::strncmp(e->d_name, prefix.c_str(), prefix.size()) == 0) names.emplace_back(e->d_name);
    }
    ::closedir(d);
    for (const auto& n : names) {
        const std::string dir = parent + "/" + n;
        bool empty = true;
        for (const char* sub : {"/host", "/work"}) {
            const std::string procs = read_text(dir + sub + "/cgroup.procs");
            if (procs.find_first_not_of(" \n") != std::string::npos) empty = false;
        }
        if (read_text(dir + "/cgroup.procs").find_first_not_of(" \n") != std::string::npos) empty = false;
        if (!empty) continue;
        (void)::rmdir((dir + "/work").c_str());
        (void)::rmdir((dir + "/host").c_str());
        (void)::rmdir(dir.c_str());
    }
}

HostContainment setup_cgroup(const CgroupEnv& env, std::string_view session_id, std::string_view profile) {
    HostContainment c;
    if (env.self_cgroup.empty()) {
        c.note = "no cgroup v2 entry for this process";
        return c;
    }
    std::string rel = env.self_cgroup;
    if (rel == "/") rel.clear();
    const std::string parent = env.mount + rel;
    if (!cgroup_delegated(parent, env.systemd, env.own_scope)) {
        c.note = "cgroup " + env.self_cgroup + " is not delegated";
        return c;
    }
    sweep_session_cgroups(parent, profile);
    const std::string name = prefix_of(profile) + std::string(session_id);
    const std::string dir = parent + "/" + name;
    if (::mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) {
        c.note = "mkdir " + dir + ": " + std::strerror(errno);
        return c;
    }
    auto undo = [&] {
        (void)::rmdir((dir + "/work").c_str());
        (void)::rmdir((dir + "/host").c_str());
        (void)::rmdir(dir.c_str());
    };
    if ((::mkdir((dir + "/host").c_str(), 0755) != 0 && errno != EEXIST) ||
        (::mkdir((dir + "/work").c_str(), 0755) != 0 && errno != EEXIST)) {
        c.note = "mkdir in " + dir + ": " + std::strerror(errno);
        undo();
        return c;
    }
    // The host first moves into host/ (no internal processes in the session cgroup).
    if (env.move_self && !write_text(dir + "/host/cgroup.procs", std::to_string(::getpid()))) {
        c.note = "cannot move the host into " + dir + "/host: " + std::strerror(errno);
        undo();
        return c;
    }
    // memory and pids for host/ and work/: the parent must pass them down first. That fails when
    // the parent itself holds processes (the GUI); the session is then CgroupNoMemory.
    std::string avail = read_text(dir + "/cgroup.controllers");
    for (const char* ctl : {"memory", "pids"}) {
        if (!has_word(avail, ctl)) (void)write_text(parent + "/cgroup.subtree_control", std::string("+") + ctl);
    }
    avail = read_text(dir + "/cgroup.controllers");
    bool memory = false;
    for (const char* ctl : {"memory", "pids"}) {
        if (!has_word(avail, ctl)) continue;
        const bool ok = write_text(dir + "/cgroup.subtree_control", std::string("+") + ctl);
        if (ok && std::strcmp(ctl, "memory") == 0) memory = true;
    }
    c.procs_fd = ::open((dir + "/work/cgroup.procs").c_str(), O_WRONLY | O_CLOEXEC | (env.move_self ? 0 : O_CREAT), 0600);
    if (c.procs_fd < 0) {
        c.note = "cannot open " + dir + "/work/cgroup.procs: " + std::strerror(errno);
        if (env.move_self) (void)write_text(parent + "/cgroup.procs", std::to_string(::getpid()));
        undo();
        return c;
    }
    c.kind = memory ? ContainmentKind::Cgroup : ContainmentKind::CgroupNoMemory;
    c.handle = rel + "/" + name;
    c.note = std::string(memory ? "cgroup " : "cgroup without the memory controller ") + c.handle;
    return c;
}

namespace {
bool run_busctl(const std::vector<std::string>& cmd) {
    std::vector<char*> argv;
    for (const auto& a : cmd) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    for (int fd = 0; fd <= 2; ++fd) posix_spawn_file_actions_addopen(&fa, fd, "/dev/null", fd == 0 ? O_RDONLY : O_WRONLY, 0);
    pid_t child = -1;
    const int rc = ::posix_spawnp(&child, "busctl", &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) return false;
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    pid_t w = 0;
    while ((w = ::waitpid(child, &status, WNOHANG)) == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (w == 0) {
        (void)::kill(child, SIGKILL);
        (void)::waitpid(child, &status, 0);
        return false;
    }
    return w > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
}  // namespace

std::string own_scope_unit(std::string_view session_id, std::string_view profile) {
    std::string u = prefix_of(profile) + std::string(session_id);
    for (char& ch : u) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == ':' ||
                        ch == '_' || ch == '.' || ch == '-';
        if (!ok) ch = '_';
    }
    return u + ".scope";
}

std::vector<std::string> own_scope_command(std::string_view session_id, std::string_view profile, int pid) {
    // StartTransientUnit(name, mode, properties a(sv), aux a(sa(sv))): the scope takes `pid`;
    // Delegate=yes gives us its subtree; CollectMode drops it once empty, even after a failure.
    return {"busctl", "--user", "--quiet", "--timeout=3", "call", "org.freedesktop.systemd1",
            "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager", "StartTransientUnit", "ssa(sv)a(sa(sv))",
            own_scope_unit(session_id, profile), "fail", "6", "PIDs", "au", "1", std::to_string(pid), "Delegate", "b",
            "true", "MemoryAccounting", "b", "true", "TasksAccounting", "b", "true", "CollectMode", "s",
            "inactive-or-failed", "Description", "s", "keepterm session " + std::string(session_id), "0"};
}

bool move_into_own_scope(std::string_view session_id, std::string_view profile, std::string& note) {
    if (!run_busctl(own_scope_command(session_id, profile, static_cast<int>(::getpid())))) {
        note = "busctl StartTransientUnit failed (no busctl, no user manager on the bus, or a timeout)";
        return false;
    }
    // The start job moves the pid; wait until it is in.
    const std::string unit = "/" + own_scope_unit(session_id, profile);
    for (int i = 0; i < 300; ++i) {
        const std::string cg = unified_cgroup_path(read_text("/proc/self/cgroup"));
        if (cg.size() >= unit.size() && cg.compare(cg.size() - unit.size(), unit.size(), unit) == 0) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    note = "the scope " + unit.substr(1) + " did not take the host";
    return false;
}


std::vector<std::string> stale_own_scopes(const std::string& parent, std::string_view profile, int min_age_s) {
    std::vector<std::string> out;
    const std::string prefix = prefix_of(profile);
    DIR* d = ::opendir(parent.c_str());
    if (!d) return out;
    std::vector<std::string> names;
    while (dirent* e = ::readdir(d)) {
        const std::string n = e->d_name;
        if (n.size() > prefix.size() + 6 && n.compare(0, prefix.size(), prefix) == 0 && n.compare(n.size() - 6, 6, ".scope") == 0)
            names.push_back(n);
    }
    ::closedir(d);
    const auto now = std::chrono::system_clock::now();
    for (const auto& n : names) {
        const std::string dir = parent + "/" + n;
        // Never populated: no process now, none below, and nothing ever charged to it.
        if (read_text(dir + "/cgroup.events").find("populated 0") == std::string::npos) continue;
        struct stat st{};
        if (::stat(dir.c_str(), &st) != 0) continue;
        const auto made = std::chrono::system_clock::from_time_t(st.st_ctime);
        if (now - made < std::chrono::seconds(min_age_s)) continue;
        if (::access((dir + "/" + n.substr(0, n.size() - 6)).c_str(), F_OK) == 0) continue;   // a host made its session cgroup: it lived
        out.push_back(n);
    }
    return out;
}

void stop_own_scopes(const std::vector<std::string>& units) {
    for (const auto& u : units)
        (void)run_busctl({"busctl", "--user", "--quiet", "--timeout=3", "call", "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                          "org.freedesktop.systemd1.Manager", "StopUnit", "ss", u, "replace"});
}

HostContainment setup_host_containment(std::string_view session_id, std::string_view profile, bool subreaper) {
    CgroupEnv env;
    env.mount = "/sys/fs/cgroup";
    struct statfs sf{};
    HostContainment c;
    if (::statfs(env.mount.c_str(), &sf) == 0 && static_cast<long>(sf.f_type) == kCgroup2Magic) {
        env.self_cgroup = unified_cgroup_path(read_text("/proc/self/cgroup"));
        struct stat st{};
        env.systemd = ::stat("/run/systemd/system", &st) == 0;
        std::string step2;
        if (env.systemd && !env.self_cgroup.empty() &&
            !cgroup_delegated(env.mount + (env.self_cgroup == "/" ? std::string() : env.self_cgroup), true)) {
            if (move_into_own_scope(session_id, profile, step2)) {
                env.self_cgroup = unified_cgroup_path(read_text("/proc/self/cgroup"));
                env.own_scope = true;
                step2 = "own scope " + own_scope_unit(session_id, profile);
                // Scopes of hosts that died before they moved in stay active for good: stop them.
                const std::string scope_dir = env.mount + env.self_cgroup;
                const auto stale = stale_own_scopes(scope_dir.substr(0, scope_dir.rfind('/')), profile);
                stop_own_scopes(stale);
                if (!stale.empty()) step2 += "; stopped " + std::to_string(stale.size()) + " empty scopes";
            }
        }
        c = setup_cgroup(env, session_id, profile);
        if (!step2.empty()) c.note = step2 + "; " + c.note;
    } else {
        c.note = "no cgroup v2 at /sys/fs/cgroup";
    }
    if (c.kind == ContainmentKind::None && subreaper) {
        c.kind = ContainmentKind::Subreaper;
        c.note += c.note.empty() ? "subreaper" : "; subreaper";
    }
    return c;
}

void release_host_containment(HostContainment& c) {
    if (c.procs_fd >= 0) ::close(c.procs_fd);
    c.procs_fd = -1;
}

#else

HostContainment setup_host_containment(std::string_view, std::string_view, bool) { return {}; }
void release_host_containment(HostContainment&) {}

#endif

}  // namespace kt::resources
