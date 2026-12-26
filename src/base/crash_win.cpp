// Crash handler, Windows (base/crash.h). The unhandled-exception filter hands the report to a
// thread of its own (a stack overflow leaves the faulting thread without stack for it), which
// writes the text report and a minidump, then the process ends with the exception code.
#ifdef _WIN32

#include <windows.h>

#include <psapi.h>
#include <dbghelp.h>

#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>

#include "base/crash_internal.h"

namespace kt::crash::detail {

namespace {

// Our own codes for the faults the C runtime handles itself (abort, a bad CRT argument, a pure
// virtual call): raised as exceptions so that the filter reports them like the others.
constexpr DWORD kAbort = 0xE0000003;
constexpr DWORD kInvalidParameter = 0xE0000004;
constexpr DWORD kPureCall = 0xE0000005;
constexpr int kMaxFrames = 128;
constexpr int kMaxModules = 512;

wchar_t g_dir[1024] = L"";
volatile LONG g_busy = 0;

struct Work {
    EXCEPTION_POINTERS* ep = nullptr;
    DWORD tid = 0;
};

const char* exception_name(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "access violation";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "array bounds exceeded";
        case EXCEPTION_BREAKPOINT: return "breakpoint";
        case EXCEPTION_DATATYPE_MISALIGNMENT: return "misaligned data";
        case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "floating-point division by zero";
        case EXCEPTION_FLT_INVALID_OPERATION: return "invalid floating-point operation";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
        case EXCEPTION_IN_PAGE_ERROR: return "in-page error";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer division by zero";
        case EXCEPTION_INT_OVERFLOW: return "integer overflow";
        case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
        case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
        case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "noncontinuable exception";
        case 0xC0000409: return "stack buffer overrun / fast fail";
        case 0xE06D7363: return "uncaught C++ exception";
        case kAbort: return "abort";
        case kInvalidParameter: return "invalid argument to a C runtime function";
        case kPureCall: return "pure virtual function call";
        default: return "exception";
    }
}

// UTF-16 to UTF-8 into a fixed buffer.
void utf8(const wchar_t* w, char* out, int cap) {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, nullptr, nullptr);
    if (n <= 0) out[0] = 0;
}

void write_all(HANDLE h, const char* p, std::size_t n) {
    if (!h || h == INVALID_HANDLE_VALUE) return;
    while (n) {
        DWORD w = 0;
        if (!::WriteFile(h, p, static_cast<DWORD>(n), &w, nullptr) || !w) return;
        p += w;
        n -= w;
    }
}

struct Module {
    uintptr_t base = 0, end = 0;
    char name[MAX_PATH * 3] = "";
    unsigned char guid[16] = {};
    DWORD age = 0;
    bool has_pdb = false;
    char pdb[MAX_PATH] = "";
};
Module g_mods[kMaxModules];
int g_nmods = 0;

bool read_mem(uintptr_t addr, void* out, SIZE_T n) {
    SIZE_T got = 0;
    return ::ReadProcessMemory(::GetCurrentProcess(), reinterpret_cast<const void*>(addr), out, n, &got) && got == n;
}

// The CodeView record of a loaded image: the PDB's GUID, age and name.
void pdb_id(Module& m) {
    IMAGE_DOS_HEADER dos{};
    if (!read_mem(m.base, &dos, sizeof dos) || dos.e_magic != IMAGE_DOS_SIGNATURE) return;
    IMAGE_NT_HEADERS nt{};
    if (!read_mem(m.base + static_cast<uintptr_t>(dos.e_lfanew), &nt, sizeof nt) || nt.Signature != IMAGE_NT_SIGNATURE) return;
    const IMAGE_DATA_DIRECTORY& dd = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    const DWORD count = dd.Size / sizeof(IMAGE_DEBUG_DIRECTORY);
    for (DWORD i = 0; i < count && i < 16; ++i) {
        IMAGE_DEBUG_DIRECTORY d{};
        if (!read_mem(m.base + dd.VirtualAddress + i * sizeof d, &d, sizeof d)) return;
        if (d.Type != IMAGE_DEBUG_TYPE_CODEVIEW || d.SizeOfData < 24) continue;
        unsigned char cv[24 + MAX_PATH] = {};
        const SIZE_T n = d.SizeOfData < sizeof cv ? d.SizeOfData : sizeof cv - 1;
        if (!read_mem(m.base + d.AddressOfRawData, cv, n) || std::memcmp(cv, "RSDS", 4) != 0) continue;
        std::memcpy(m.guid, cv + 4, 16);
        std::memcpy(&m.age, cv + 20, 4);
        copy(m.pdb, sizeof m.pdb, reinterpret_cast<const char*>(cv + 24));
        m.has_pdb = true;
        return;
    }
}

void collect_modules() {
    g_nmods = 0;
    HMODULE mods[kMaxModules];
    DWORD need = 0;
    if (!::K32EnumProcessModules(::GetCurrentProcess(), mods, sizeof mods, &need)) return;
    const int n = static_cast<int>(need / sizeof(HMODULE));
    for (int i = 0; i < n && i < kMaxModules; ++i) {
        Module& m = g_mods[g_nmods];
        m = Module{};
        MODULEINFO mi{};
        if (!::K32GetModuleInformation(::GetCurrentProcess(), mods[i], &mi, sizeof mi)) continue;
        m.base = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll);
        m.end = m.base + mi.SizeOfImage;
        wchar_t w[MAX_PATH * 2];
        const DWORD len = ::GetModuleFileNameW(mods[i], w, MAX_PATH * 2);
        w[len < MAX_PATH * 2 ? len : MAX_PATH * 2 - 1] = 0;
        utf8(w, m.name, sizeof m.name);
        pdb_id(m);
        ++g_nmods;
    }
}

const Module* module_of(uintptr_t pc) {
    for (int i = 0; i < g_nmods; ++i)
        if (pc >= g_mods[i].base && pc < g_mods[i].end) return &g_mods[i];
    return nullptr;
}

void frame(Report& r, int i, uintptr_t pc) {
    r.str("  #").dec(i).str(i < 10 ? "  " : " ").hex(pc, 12);
    if (const Module* m = module_of(pc)) r.str("  ").str(base_name(m->name)).str("+").hex(pc - m->base);
    r.chr('\n');
}

void registers(Report& r, const CONTEXT& c) {
    r.str("\nregisters:\n");
#if defined(_M_X64)
    r.reg("rax", c.Rax).reg("rbx", c.Rbx).reg("rcx", c.Rcx).reg("rdx", c.Rdx).chr('\n');
    r.reg("rsi", c.Rsi).reg("rdi", c.Rdi).reg("rbp", c.Rbp).reg("rsp", c.Rsp).chr('\n');
    r.reg("r8", c.R8).reg("r9", c.R9).reg("r10", c.R10).reg("r11", c.R11).chr('\n');
    r.reg("r12", c.R12).reg("r13", c.R13).reg("r14", c.R14).reg("r15", c.R15).chr('\n');
    r.reg("rip", c.Rip).reg("eflags", c.EFlags).chr('\n');
#elif defined(_M_ARM64)
    char name[4] = {'x', 0, 0, 0};
    for (int i = 0; i < 29; ++i) {
        name[1] = static_cast<char>(i < 10 ? '0' + i : '0' + i / 10);
        name[2] = static_cast<char>(i < 10 ? 0 : '0' + i % 10);
        r.reg(name, c.X[i]);
        if (i % 4 == 3) r.chr('\n');
    }
    r.reg("fp", c.Fp).reg("lr", c.Lr).reg("sp", c.Sp).chr('\n').reg("pc", c.Pc).reg("cpsr", c.Cpsr).chr('\n');
#else
    (void)c;
    r.str("  (not for this architecture)\n");
#endif
}

// The faulting thread's stack, from its context, with the unwind data of the images (no
// symbols needed).
void stack(Report& r, const CONTEXT& start) {
    r.str("\nstack:\n");
    CONTEXT c = start;
    for (int n = 0; n < kMaxFrames; ++n) {
#if defined(_M_X64)
        const DWORD64 pc = c.Rip;
#elif defined(_M_ARM64)
        const DWORD64 pc = c.Pc;
#else
        const DWORD64 pc = 0;
#endif
        if (!pc) break;
        frame(r, n, static_cast<uintptr_t>(pc));
#if defined(_M_X64) || defined(_M_ARM64)
        DWORD64 image = 0;
        PRUNTIME_FUNCTION fe = ::RtlLookupFunctionEntry(pc, &image, nullptr);
        if (fe) {
            void* data = nullptr;
            DWORD64 frame_base = 0;
            ::RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, pc, fe, &c, &data, &frame_base, nullptr);
        } else {
#if defined(_M_X64)
            // A leaf function: the return address is on top of the stack.
            DWORD64 ret = 0;
            if (!read_mem(static_cast<uintptr_t>(c.Rsp), &ret, sizeof ret)) break;
            c.Rip = ret;
            c.Rsp += 8;
#else
            c.Pc = c.Lr;
#endif
        }
#if defined(_M_X64)
        if (c.Rip == pc) break;
#else
        if (c.Pc == pc) break;
#endif
#else
        break;
#endif
    }
}

void modules(Report& r) {
    r.str("\nmodules:\n");
    for (int i = 0; i < g_nmods; ++i) {
        const Module& m = g_mods[i];
        r.str("  ").hex(m.base, 12).str(" ").hex(m.base, 12).str("-").hex(m.end, 12).str("  ");
        if (m.has_pdb) {
            // The symbol server key: GUID (as stored: Data1-3 little endian) and age.
            const unsigned char* g = m.guid;
            const unsigned char k[16] = {g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6],
                                         g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]};
            r.bytes_hex(k, 16);
            char age[12];
            int a = 0;
            DWORD v = m.age;
            do {
                age[a++] = "0123456789abcdef"[v & 15];
                v >>= 4;
            } while (v && a < 11);
            while (a) r.chr(age[--a]);
            r.str(" ").str(base_name(m.pdb));
        } else {
            r.str("-");
        }
        r.str("  ").str(m.name).chr('\n');
    }
}

void path_for(wchar_t* out, std::size_t cap, unsigned long long t, DWORD pid, const wchar_t* ext) {
    std::size_t k = 0;
    auto put = [&](const wchar_t* s) {
        while (*s && k + 1 < cap) out[k++] = *s++;
    };
    auto num = [&](unsigned long long v) {
        wchar_t d[24];
        int i = 0;
        do {
            d[i++] = static_cast<wchar_t>(L'0' + v % 10);
            v /= 10;
        } while (v && i < 23);
        while (i && k + 1 < cap) out[k++] = d[--i];
    };
    put(g_dir);
    put(L"\\crash-");
    num(t);
    put(L"-");
    num(pid);
    put(ext);
    out[k] = 0;
}

// An uncaught C++ exception (0xE06D7363) reaches the filter directly (std::terminate is not
// called first): its type and what() from the MSVC throw information. Parameters: [1] the
// object, [2] the ThrowInfo, [3] the image base its RVAs are relative to (64-bit).
constexpr DWORD kCxxException = 0xE06D7363;

#pragma pack(push, 4)
struct CxxPmd {
    int mdisp, pdisp, vdisp;
};
struct CxxCatchableType {
    unsigned properties;
    int type_rva;
    CxxPmd this_displacement;
    int size;
    int copy_rva;
};
struct CxxThrowInfo {
    unsigned attributes;
    int unwind_rva;
    int forward_compat_rva;
    int catchable_types_rva;
};
#pragma pack(pop)

// what() of a std::exception that may be broken: a fault reads as no text.
bool safe_what(const std::exception* e, char* out, std::size_t cap) {
    __try {
        copy(out, cap, e->what());
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
        return false;
    }
}

void describe_cxx(const EXCEPTION_RECORD& er, char* out, std::size_t cap) {
    out[0] = 0;
    if (er.NumberParameters < 3) return;
    const uintptr_t object = er.ExceptionInformation[1];
    const uintptr_t info = er.ExceptionInformation[2];
    const uintptr_t image = er.NumberParameters >= 4 ? er.ExceptionInformation[3] : 0;
    CxxThrowInfo ti{};
    if (!object || !info || !read_mem(info, &ti, sizeof ti)) return;
    int count = 0;
    const uintptr_t types = image + static_cast<uintptr_t>(ti.catchable_types_rva);
    if (!read_mem(types, &count, sizeof count) || count <= 0 || count > 64) return;
    char first[256] = "";
    const std::exception* as_std = nullptr;
    for (int i = 0; i < count; ++i) {
        int rva = 0;
        CxxCatchableType ct{};
        if (!read_mem(types + 4 + 4 * static_cast<uintptr_t>(i), &rva, sizeof rva) ||
            !read_mem(image + static_cast<uintptr_t>(rva), &ct, sizeof ct))
            return;
        // TypeDescriptor: vftable pointer, spare pointer, then the decorated name.
        char name[256] = {};
        if (!read_mem(image + static_cast<uintptr_t>(ct.type_rva) + 2 * sizeof(void*), name, sizeof name - 1)) return;
        if (i == 0) copy(first, sizeof first, name);
        if (std::strcmp(name, ".?AVexception@std@@") == 0)
            as_std = reinterpret_cast<const std::exception*>(object + static_cast<uintptr_t>(ct.this_displacement.mdisp));
    }
    // ".?AVruntime_error@std@@" -> "std::runtime_error"
    char type[256] = "";
    if (std::strncmp(first, ".?AV", 4) == 0 || std::strncmp(first, ".?AU", 4) == 0) {
        const char* parts[16];
        int n = 0;
        char* p = first + 4;
        while (*p && *p != '@' && n < 16) {
            parts[n++] = p;
            while (*p && *p != '@') ++p;
            if (*p) *p++ = 0;
        }
        std::size_t k = 0;
        for (int i = n - 1; i >= 0; --i) {
            for (const char* c = parts[i]; *c && k + 3 < sizeof type; ++c) type[k++] = *c;
            if (i && k + 3 < sizeof type) {
                type[k++] = ':';
                type[k++] = ':';
            }
        }
        type[k] = 0;
    } else {
        copy(type, sizeof type, first);
    }
    std::size_t k = 0;
    auto put = [&](const char* t) {
        while (*t && k + 1 < cap) out[k++] = *t++;
        out[k] = 0;
    };
    put("uncaught exception (");
    put(type[0] ? type : "unknown type");
    put(")");
    char what[700];
    if (as_std && safe_what(as_std, what, sizeof what)) {
        put(": ");
        put(what);
    }
}

using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);

DWORD WINAPI worker(void* p) {
    const Work& w = *static_cast<Work*>(p);
    const EXCEPTION_RECORD& er = *w.ep->ExceptionRecord;
    State& s = state();
    Report& r = report();
    r.clear();
    FILETIME ft{};
    ::GetSystemTimeAsFileTime(&ft);
    const unsigned long long t =
        ((static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10000000ull - 11644473600ull;
    const DWORD pid = ::GetCurrentProcessId();
    r.str("keepterm crash report\n");
    r.str("version: ").str(s.version).chr('\n');
    r.str("role: ").str(s.role).chr('\n');
    r.str("os: ").str(s.os).chr('\n');
    r.str("executable: ").str(s.exe).chr('\n');
    r.str("time: ").dec(static_cast<long long>(t)).chr('\n');
    r.str("pid: ").dec(pid).str("  thread: ").dec(w.tid).chr('\n');
    r.str("exception: ").hex(er.ExceptionCode, 8).str(" (").str(exception_name(er.ExceptionCode)).str(")\n");
    r.str("address: ").hex(reinterpret_cast<uintptr_t>(er.ExceptionAddress), 12).chr('\n');
    if (er.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er.NumberParameters >= 2) {
        const ULONG_PTR how = er.ExceptionInformation[0];
        r.str("access: ").str(how == 0 ? "read" : how == 1 ? "write" : how == 8 ? "execute" : "?").str(" at ");
        r.hex(er.ExceptionInformation[1], 12).chr('\n');
    }
    if (er.ExceptionCode == kCxxException && !s.reason[0]) describe_cxx(er, s.reason, sizeof s.reason);
    if (s.reason[0]) r.str("reason: ").str(s.reason).chr('\n');
    collect_modules();
    registers(r, *w.ep->ContextRecord);
    stack(r, *w.ep->ContextRecord);
    modules(r);

    wchar_t txt[1100], dmp[1100];
    path_for(txt, 1100, t, pid, L".txt");
    path_for(dmp, 1100, t, pid, L".dmp");
    HANDLE f = ::CreateFileW(txt, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        write_all(f, r.data(), r.size());
        ::CloseHandle(f);
    }
    // The minidump: dbghelp of the system, opened now (not a load-time dependency).
    wchar_t sys[MAX_PATH];
    const UINT sl = ::GetSystemDirectoryW(sys, MAX_PATH);
    bool dumped = false;
    if (sl && sl < MAX_PATH - 16) {
        const wchar_t leaf[] = L"\\dbghelp.dll";
        for (std::size_t i = 0; i < sizeof leaf / sizeof leaf[0]; ++i) sys[sl + i] = leaf[i];
        if (HMODULE dh = ::LoadLibraryW(sys)) {
            auto write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(reinterpret_cast<void*>(::GetProcAddress(dh, "MiniDumpWriteDump")));
            HANDLE df = ::CreateFileW(dmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (write_dump && df != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei{};
                mei.ThreadId = w.tid;
                mei.ExceptionPointers = w.ep;
                mei.ClientPointers = FALSE;
                dumped = write_dump(::GetCurrentProcess(), pid, df,
                                    static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
                                                               MiniDumpWithIndirectlyReferencedMemory),
                                    &mei, nullptr, nullptr) != FALSE;
            }
            if (df != INVALID_HANDLE_VALUE) ::CloseHandle(df);
            if (!dumped) ::DeleteFileW(dmp);
        }
    }
    HANDLE err = ::GetStdHandle(STD_ERROR_HANDLE);
    static const char banner[] = "\r\n*** keepterm crashed ***\r\n";
    write_all(err, banner, sizeof banner - 1);
    write_all(err, r.data(), r.size());
    char p8[3300];
    utf8(txt, p8, sizeof p8);
    write_all(err, "report: ", 8);
    write_all(err, p8, std::strlen(p8));
    write_all(err, "\r\n", 2);
    ::OutputDebugStringA(r.data());
    return 0;
}

LONG WINAPI filter(EXCEPTION_POINTERS* ep) {
    if (::InterlockedExchange(&g_busy, 1)) return EXCEPTION_CONTINUE_SEARCH;
    Work w;
    w.ep = ep;
    w.tid = ::GetCurrentThreadId();
    HANDLE t = ::CreateThread(nullptr, 512 * 1024, worker, &w, 0, nullptr);
    if (t) {
        ::WaitForSingleObject(t, 60000);
        ::CloseHandle(t);
    } else {
        worker(&w);
    }
    // Ends the process with the exception code as its exit code (and no error dialog).
    return EXCEPTION_EXECUTE_HANDLER;
}

void on_abort(int) { ::RaiseException(kAbort, EXCEPTION_NONCONTINUABLE, 0, nullptr); }

void on_invalid_parameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    ::RaiseException(kInvalidParameter, EXCEPTION_NONCONTINUABLE, 0, nullptr);
}

void on_purecall() { ::RaiseException(kPureCall, EXCEPTION_NONCONTINUABLE, 0, nullptr); }

}  // namespace

bool install_platform() {
    State& s = state();
    if (::MultiByteToWideChar(CP_UTF8, 0, s.dir, -1, g_dir, 1024) <= 0) return false;
    for (wchar_t* p = g_dir; *p; ++p)
        if (*p == L'/') *p = L'\\';
    wchar_t exe[MAX_PATH * 2];
    const DWORD n = ::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    exe[n < MAX_PATH * 2 ? n : MAX_PATH * 2 - 1] = 0;
    utf8(exe, s.exe, sizeof s.exe);
    // The real version (GetVersionEx lies to unmanifested callers).
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof v;
    if (HMODULE nt = ::GetModuleHandleW(L"ntdll.dll"))
        if (auto f = reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void*>(::GetProcAddress(nt, "RtlGetVersion")))) f(&v);
    Report& r = report();
    r.clear();
    r.str("Windows ").dec(v.dwMajorVersion).chr('.').dec(v.dwMinorVersion).chr('.').dec(v.dwBuildNumber);
#if defined(_M_X64)
    r.str(" x86_64");
#elif defined(_M_ARM64)
    r.str(" arm64");
#endif
    r.chr(0);
    copy(s.os, sizeof s.os, r.data());
    r.clear();
    // Room for the filter itself on an exhausted stack (it only starts the reporting thread).
    ULONG guarantee = 64 * 1024;
    ::SetThreadStackGuarantee(&guarantee);
    ::SetUnhandledExceptionFilter(filter);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    std::signal(SIGABRT, on_abort);
    _set_invalid_parameter_handler(on_invalid_parameter);
    _set_purecall_handler(on_purecall);
    return true;
}

}  // namespace kt::crash::detail

#endif  // _WIN32
