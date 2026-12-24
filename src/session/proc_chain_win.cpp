// Process facts on Windows: per-process queries for a chain (parent and image), one Toolhelp
// snapshot for children and descendants, GetProcessTimes for creation times,
// the command line and the directory from the process's PEB (session/cwd.h), throttled: the
// command line is read once per process, the directory at most every 2 s per process.
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <chrono>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "session/cwd.h"
#include "session/proc_chain.h"

namespace kt::session {
namespace {

std::string narrow(const wchar_t* w) {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<std::size_t>(n - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

uint64_t creation_time(uint32_t pid) {
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    FILETIME c{}, e{}, k{}, u{};
    uint64_t t = 0;
    if (::GetProcessTimes(h, &c, &e, &k, &u)) t = (uint64_t{c.dwHighDateTime} << 32) | c.dwLowDateTime;
    ::CloseHandle(h);
    return t;
}

struct Row {
    uint32_t ppid = 0;
    std::string image;
};

using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);

NtQueryInformationProcessFn nt_query() {
    static const NtQueryInformationProcessFn f = [] {
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        FARPROC p = ntdll ? ::GetProcAddress(ntdll, "NtQueryInformationProcess") : nullptr;
        return reinterpret_cast<NtQueryInformationProcessFn>(reinterpret_cast<void*>(p));
    }();
    return f;
}

struct BasicInfo {   // PROCESS_BASIC_INFORMATION
    LONG_PTR exit_status;
    PVOID peb;
    ULONG_PTR affinity;
    LONG_PTR base_priority;
    ULONG_PTR pid;
    ULONG_PTR parent_pid;
};

// The parent id (as Toolhelp reports it: kept after the parent died) and the image of one process.
std::optional<Row> query_row(uint32_t pid) {
    const NtQueryInformationProcessFn q = nt_query();
    if (!q) return std::nullopt;
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return std::nullopt;
    std::optional<Row> row;
    BasicInfo bi{};
    ULONG got = 0;
    wchar_t path[MAX_PATH * 2];
    DWORD n = static_cast<DWORD>(std::size(path));
    if (q(h, 0 /* ProcessBasicInformation */, &bi, sizeof bi, &got) >= 0 && ::QueryFullProcessImageNameW(h, 0, path, &n)) {
        row = Row{static_cast<uint32_t>(bi.parent_pid), image_name(narrow(path))};
    }
    ::CloseHandle(h);
    return row;
}

}  // namespace

ProcReader make_proc_reader() {
    // Per process, not a Toolhelp snapshot: a snapshot gathers counters for every process and
    // thread of the machine (milliseconds with a few hundred processes, every second per host
    // while a program runs in the pane), and a chain needs two or three processes.
    auto rows = std::make_shared<std::unordered_map<uint32_t, std::optional<Row>>>();
    return [rows](uint32_t pid) -> std::optional<ProcFacts> {
        if (pid == 0) return std::nullopt;
        auto it = rows->find(pid);
        if (it == rows->end()) it = rows->emplace(pid, query_row(pid)).first;
        if (!it->second) return std::nullopt;
        ProcFacts f;
        f.ppid = it->second->ppid;
        f.image = it->second->image;
        f.start = creation_time(pid);
        // FILETIME: 100 ns since 1601-01-01.
        constexpr uint64_t kEpoch = 116444736000000000ull;
        if (f.start > kEpoch) f.start_unix_ns = (f.start - kEpoch) * 100ull;
        return f;
    };
}

namespace {

struct Cached {
    std::chrono::steady_clock::time_point cwd_at{};
    std::string cwd;
    bool have_argv = false;
    std::vector<std::string> argv;
};

std::mutex g_cache_mu;
std::map<std::pair<uint32_t, uint64_t>, Cached> g_cache;   // (pid, creation time)

Cached& cache_of(uint32_t pid) {
    const std::pair<uint32_t, uint64_t> key{pid, creation_time(pid)};
    if (g_cache.size() > 512) {
        for (auto it = g_cache.begin(); it != g_cache.end();) {
            it = creation_time(it->first.first) == it->first.second ? std::next(it) : g_cache.erase(it);
        }
        if (g_cache.size() > 512) g_cache.clear();
    }
    return g_cache[key];
}

std::vector<std::string> split_command_line(const std::string& utf8) {
    std::vector<std::string> out;
    if (utf8.empty()) return out;
    const int wn = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(wn), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), w.data(), wn);
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(w.c_str(), &argc);
    if (!argv) return out;
    for (int i = 0; i < argc; ++i) out.push_back(narrow(argv[i]));
    ::LocalFree(argv);
    return out;
}

}  // namespace

std::vector<ChildProc> child_processes(uint32_t pid) {
    std::vector<ChildProc> out;
    if (pid == 0) return out;
    const uint64_t parent_start = creation_time(pid);
    if (parent_start == 0) return out;
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    for (BOOL ok = ::Process32FirstW(snap, &pe); ok; ok = ::Process32NextW(snap, &pe)) {
        if (pe.th32ParentProcessID != pid || pe.th32ProcessID == pid) continue;
        // Windows keeps the parent id of a dead parent: a child that started first is no child.
        const uint64_t start = creation_time(pe.th32ProcessID);
        if (start == 0 || start < parent_start) continue;
        out.push_back({pe.th32ProcessID, image_name(narrow(pe.szExeFile))});
    }
    ::CloseHandle(snap);
    return out;
}

std::vector<ProcEntry> descendants(uint32_t root) {
    std::vector<ProcEntry> table;
    if (root == 0) return {};
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return {};
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    for (BOOL ok = ::Process32FirstW(snap, &pe); ok; ok = ::Process32NextW(snap, &pe)) {
        if (pe.th32ProcessID == 0) continue;
        // Windows keeps the parent id of a dead parent: the start-time rule of the walk drops
        // a process that started before the one now holding its parent's pid.
        const uint64_t start = creation_time(pe.th32ProcessID);
        if (start) table.push_back({pe.th32ProcessID, pe.th32ParentProcessID, start});
    }
    ::CloseHandle(snap);
    return descendants_in(root, table);
}

std::vector<std::string> process_argv(uint32_t pid) {
    if (pid == 0) return {};
    std::lock_guard lk(g_cache_mu);
    Cached& c = cache_of(pid);
    if (!c.have_argv) {
        c.have_argv = true;
        if (auto cl = query_process_command_line(pid)) c.argv = split_command_line(*cl);
    }
    return c.argv;
}

std::string process_cwd(uint32_t pid) {
    if (pid == 0) return {};
    std::lock_guard lk(g_cache_mu);
    Cached& c = cache_of(pid);
    const auto now = std::chrono::steady_clock::now();
    if (c.cwd_at == std::chrono::steady_clock::time_point{} || now - c.cwd_at >= std::chrono::seconds(2)) {
        c.cwd_at = now;
        if (auto d = query_process_cwd(pid)) c.cwd = *d;
    }
    return c.cwd;
}

}  // namespace kt::session
