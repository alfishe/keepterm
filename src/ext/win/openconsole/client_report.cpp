// keepterm-conhost: hands the client process to the session host (the OpenConsole backend).
//
// OpenConsole's self-launched mode (`--headless ... -- <command line>`) creates the client
// itself and closes its handle, so the host could not wait for it or read its exit code. The
// one local patch in third_party/openconsole (patches/0001-client-report.patch) calls the two
// functions below around that CreateProcessW.
//
// The host passes, in KEEPTERM_CONHOST_REPORT, two inherited handle values in hex: the write end
// of a pipe and a PROCESS_DUP_HANDLE handle to the host itself, and in KEEPTERM_CONHOST_CMDLINE
// the client's exact command line (OpenConsole splits and re-quotes what follows `--`, which
// changes what programs that parse their own command line, like cmd /c, see). After the client
// starts, its process handle is duplicated into the host and the record below is written to the
// pipe; if CreateProcessW fails, the record carries the error instead. Without the variables
// (OpenConsole started by hand) both functions do nothing and upstream behavior is unchanged.

#include <windows.h>

#include <cstdint>
#include <cwchar>
#include <string>

namespace {

constexpr wchar_t kVar[] = L"KEEPTERM_CONHOST_REPORT";
constexpr wchar_t kCmdVar[] = L"KEEPTERM_CONHOST_CMDLINE";

HANDLE g_pipe = nullptr;  // write end of the report pipe
HANDLE g_host = nullptr;  // the session host, PROCESS_DUP_HANDLE
std::wstring g_cmdline;   // the client's command line, exactly as the host built it

// Layout shared with src/pty/conpty_win.cpp (read_client_report).
struct Report {
    uint32_t magic;   // 'KTCR'
    uint32_t error;   // 0, or the Win32 error of CreateProcessW
    uint32_t pid;     // the client's process id
    uint32_t pad;
    uint64_t handle;  // the client's process handle, valid in the host
};
constexpr uint32_t kMagic = 0x5243544B;

}  // namespace

// Called before the client is created. Reads and removes both variables, so the client does not
// inherit them, and makes the two handles non-inheritable. Returns the command line to run as
// is (no %VAR% expansion, as with ConPTY), or null to keep upstream's.
extern "C" const wchar_t* kt_conhost_prepare_client() {
    wchar_t v[64];
    const DWORD n = ::GetEnvironmentVariableW(kVar, v, static_cast<DWORD>(std::size(v)));
    if (n == 0 || n >= std::size(v)) return nullptr;
    ::SetEnvironmentVariableW(kVar, nullptr);
    g_cmdline.resize(32768);
    const DWORD c = ::GetEnvironmentVariableW(kCmdVar, g_cmdline.data(), static_cast<DWORD>(g_cmdline.size()));
    ::SetEnvironmentVariableW(kCmdVar, nullptr);
    if (c == 0 || c >= g_cmdline.size()) return nullptr;
    g_cmdline.resize(c);
    wchar_t* end = nullptr;
    const unsigned long long pipe = std::wcstoull(v, &end, 16);
    const unsigned long long host = std::wcstoull(end, &end, 16);
    if (pipe == 0 || host == 0 || *end != L'\0') return nullptr;
    g_pipe = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(pipe));
    g_host = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(host));
    ::SetHandleInformation(g_pipe, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(g_host, HANDLE_FLAG_INHERIT, 0);
    return g_cmdline.c_str();
}

// Called right after CreateProcessW: `process` is the client's handle, or null with `error` set.
extern "C" void kt_conhost_client_started(HANDLE process, DWORD pid, DWORD error) {
    if (!g_pipe) return;
    Report r{kMagic, error, pid, 0, 0};
    if (process) {
        HANDLE dup = nullptr;
        if (::DuplicateHandle(::GetCurrentProcess(), process, g_host, &dup,
                              SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, 0)) {
            r.handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dup));
        } else {
            r.error = ::GetLastError();
        }
    }
    DWORD w = 0;
    ::WriteFile(g_pipe, &r, sizeof r, &w, nullptr);
    ::CloseHandle(g_pipe);
    ::CloseHandle(g_host);
    g_pipe = g_host = nullptr;
}
