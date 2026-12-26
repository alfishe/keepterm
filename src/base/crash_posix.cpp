// Crash handler, Linux and macOS (base/crash.h).
#ifndef _WIN32

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>

#include "base/crash_internal.h"

#ifdef __APPLE__
#include <execinfo.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#else
#include <elf.h>
#include <execinfo.h>
#include <link.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#endif

namespace kt::crash::detail {

namespace {

constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP};
constexpr int kMaxFrames = 128;
constexpr int kMaxModules = 512;
// The handler's own stack: room for the unwinder, which needs more than SIGSTKSZ.
constexpr std::size_t kAltStack = 256 * 1024;

volatile sig_atomic_t g_busy = 0;
#ifndef __APPLE__
void* g_frames[kMaxFrames];
#endif

struct Module {
    uintptr_t base = 0;     // Linux: the load bias (dlpi_addr); macOS: the Mach header
    uintptr_t lo = 0, hi = 0;
    const char* name = nullptr;
    unsigned char id[20] = {};
    std::size_t id_len = 0;
};
Module g_mods[kMaxModules];
int g_nmods = 0;

void write_all(int fd, const char* p, std::size_t n) {
    while (n) {
        const ssize_t w = ::write(fd, p, n);
        if (w <= 0) return;
        p += w;
        n -= static_cast<std::size_t>(w);
    }
}

const char* signal_name(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV (segmentation fault)";
        case SIGBUS: return "SIGBUS (bus error)";
        case SIGILL: return "SIGILL (illegal instruction)";
        case SIGFPE: return "SIGFPE (arithmetic exception)";
        case SIGABRT: return "SIGABRT (abort)";
        case SIGTRAP: return "SIGTRAP (trap)";
        default: return "signal";
    }
}

const char* code_name(int sig, int code) {
    if (code == SI_USER) return "sent by a process";
    switch (sig) {
        case SIGSEGV:
            if (code == SEGV_MAPERR) return "address not mapped";
            if (code == SEGV_ACCERR) return "no permission for the access";
            break;
        case SIGBUS:
            if (code == BUS_ADRALN) return "misaligned address";
            if (code == BUS_ADRERR) return "address does not exist";
            if (code == BUS_OBJERR) return "hardware error";
            break;
        case SIGFPE:
            if (code == FPE_INTDIV) return "integer division by zero";
            if (code == FPE_INTOVF) return "integer overflow";
            if (code == FPE_FLTDIV) return "floating-point division by zero";
            if (code == FPE_FLTINV) return "invalid floating-point operation";
            break;
        case SIGILL:
            if (code == ILL_ILLOPC) return "illegal opcode";
            if (code == ILL_PRVOPC) return "privileged opcode";
            break;
        default: break;
    }
    return "";
}

unsigned long long thread_id() {
#ifdef __APPLE__
    uint64_t t = 0;
    pthread_threadid_np(nullptr, &t);
    return t;
#else
    return static_cast<unsigned long long>(::syscall(SYS_gettid));
#endif
}

// The faulting pc and the frame pointer from the signal context.
void context_pc_fp(void* ctx, uintptr_t& pc, uintptr_t& fp, uintptr_t& lr) {
    pc = fp = lr = 0;
    if (!ctx) return;
    auto* uc = static_cast<ucontext_t*>(ctx);
#if defined(__APPLE__) && defined(__aarch64__)
    pc = static_cast<uintptr_t>(uc->uc_mcontext->__ss.__pc);
    fp = static_cast<uintptr_t>(uc->uc_mcontext->__ss.__fp);
    lr = static_cast<uintptr_t>(uc->uc_mcontext->__ss.__lr);
#elif defined(__APPLE__) && defined(__x86_64__)
    pc = static_cast<uintptr_t>(uc->uc_mcontext->__ss.__rip);
    fp = static_cast<uintptr_t>(uc->uc_mcontext->__ss.__rbp);
#elif defined(__linux__) && defined(__x86_64__)
    pc = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
    fp = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RBP]);
#elif defined(__linux__) && defined(__aarch64__)
    pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
    fp = static_cast<uintptr_t>(uc->uc_mcontext.regs[29]);
    lr = static_cast<uintptr_t>(uc->uc_mcontext.regs[30]);
#endif
}

void registers(Report& r, void* ctx) {
    if (!ctx) return;
    auto* uc = static_cast<ucontext_t*>(ctx);
    r.str("\nregisters:\n");
#if defined(__APPLE__) && defined(__aarch64__)
    const auto& s = uc->uc_mcontext->__ss;
    char name[4] = {'x', 0, 0, 0};
    for (int i = 0; i < 29; ++i) {
        name[1] = static_cast<char>(i < 10 ? '0' + i : '0' + i / 10);
        name[2] = static_cast<char>(i < 10 ? 0 : '0' + i % 10);
        r.reg(name, s.__x[i]);
        if (i % 4 == 3) r.chr('\n');
    }
    r.reg("fp", s.__fp).reg("lr", s.__lr).reg("sp", s.__sp).chr('\n').reg("pc", s.__pc).reg("cpsr", s.__cpsr);
    r.reg("far", uc->uc_mcontext->__es.__far).reg("esr", uc->uc_mcontext->__es.__esr).chr('\n');
#elif defined(__APPLE__) && defined(__x86_64__)
    const auto& s = uc->uc_mcontext->__ss;
    r.reg("rax", s.__rax).reg("rbx", s.__rbx).reg("rcx", s.__rcx).reg("rdx", s.__rdx).chr('\n');
    r.reg("rsi", s.__rsi).reg("rdi", s.__rdi).reg("rbp", s.__rbp).reg("rsp", s.__rsp).chr('\n');
    r.reg("r8", s.__r8).reg("r9", s.__r9).reg("r10", s.__r10).reg("r11", s.__r11).chr('\n');
    r.reg("r12", s.__r12).reg("r13", s.__r13).reg("r14", s.__r14).reg("r15", s.__r15).chr('\n');
    r.reg("rip", s.__rip).reg("rflags", s.__rflags).chr('\n');
#elif defined(__linux__) && defined(__x86_64__)
    const greg_t* g = uc->uc_mcontext.gregs;
    auto u = [&](int i) { return static_cast<unsigned long long>(g[i]); };
    r.reg("rax", u(REG_RAX)).reg("rbx", u(REG_RBX)).reg("rcx", u(REG_RCX)).reg("rdx", u(REG_RDX)).chr('\n');
    r.reg("rsi", u(REG_RSI)).reg("rdi", u(REG_RDI)).reg("rbp", u(REG_RBP)).reg("rsp", u(REG_RSP)).chr('\n');
    r.reg("r8", u(REG_R8)).reg("r9", u(REG_R9)).reg("r10", u(REG_R10)).reg("r11", u(REG_R11)).chr('\n');
    r.reg("r12", u(REG_R12)).reg("r13", u(REG_R13)).reg("r14", u(REG_R14)).reg("r15", u(REG_R15)).chr('\n');
    r.reg("rip", u(REG_RIP)).reg("eflags", u(REG_EFL)).chr('\n');
#elif defined(__linux__) && defined(__aarch64__)
    const auto& m = uc->uc_mcontext;
    char name[4] = {'x', 0, 0, 0};
    for (int i = 0; i < 31; ++i) {
        name[1] = static_cast<char>(i < 10 ? '0' + i : '0' + i / 10);
        name[2] = static_cast<char>(i < 10 ? 0 : '0' + i % 10);
        r.reg(name, m.regs[i]);
        if (i % 4 == 3) r.chr('\n');
    }
    r.reg("sp", m.sp).reg("pc", m.pc).reg("pstate", m.pstate).chr('\n').reg("fault", m.fault_address).chr('\n');
#else
    (void)uc;
    r.str("  (not for this architecture)\n");
#endif
}

#ifdef __APPLE__
void collect_modules() {
    g_nmods = 0;
    const uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n && g_nmods < kMaxModules; ++i) {
        const auto* h = reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(i));
        if (!h || h->magic != MH_MAGIC_64) continue;
        const intptr_t slide = _dyld_get_image_vmaddr_slide(i);
        Module& m = g_mods[g_nmods];
        m = Module{};
        m.base = reinterpret_cast<uintptr_t>(h);
        m.name = _dyld_get_image_name(i);
        const auto* lc = reinterpret_cast<const load_command*>(h + 1);
        for (uint32_t c = 0; c < h->ncmds; ++c) {
            if (lc->cmd == LC_SEGMENT_64) {
                const auto* sg = reinterpret_cast<const segment_command_64*>(lc);
                // Code is in __TEXT; the other segments of the shared cache's images overlap.
                if (std::strcmp(sg->segname, "__TEXT") == 0 && sg->vmsize) {
                    const uintptr_t lo = static_cast<uintptr_t>(sg->vmaddr + static_cast<uint64_t>(slide));
                    const uintptr_t hi = lo + static_cast<uintptr_t>(sg->vmsize);
                    if (!m.lo || lo < m.lo) m.lo = lo;
                    if (hi > m.hi) m.hi = hi;
                }
            } else if (lc->cmd == LC_UUID) {
                const auto* u = reinterpret_cast<const uuid_command*>(lc);
                std::memcpy(m.id, u->uuid, 16);
                m.id_len = 16;
            }
            lc = reinterpret_cast<const load_command*>(reinterpret_cast<const char*>(lc) + lc->cmdsize);
        }
        ++g_nmods;
    }
}
#else
int module_cb(dl_phdr_info* info, size_t, void*) {
    if (g_nmods >= kMaxModules) return 1;
    Module& m = g_mods[g_nmods];
    m = Module{};
    m.base = static_cast<uintptr_t>(info->dlpi_addr);
    m.name = info->dlpi_name && info->dlpi_name[0] ? info->dlpi_name : state().exe;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD) {
            const uintptr_t lo = m.base + ph.p_vaddr, hi = lo + ph.p_memsz;
            if (!m.lo || lo < m.lo) m.lo = lo;
            if (hi > m.hi) m.hi = hi;
        } else if (ph.p_type == PT_NOTE && !m.id_len) {
            const char* p = reinterpret_cast<const char*>(m.base + ph.p_vaddr);
            const char* end = p + ph.p_memsz;
            while (p + sizeof(ElfW(Nhdr)) <= end) {
                const auto* nh = reinterpret_cast<const ElfW(Nhdr)*>(p);
                const char* name = p + sizeof(ElfW(Nhdr));
                const char* desc = name + ((nh->n_namesz + 3u) & ~3u);
                if (desc + nh->n_descsz > end) break;
                if (nh->n_type == NT_GNU_BUILD_ID && nh->n_namesz == 4 && std::memcmp(name, "GNU", 4) == 0) {
                    m.id_len = nh->n_descsz < sizeof m.id ? nh->n_descsz : sizeof m.id;
                    std::memcpy(m.id, desc, m.id_len);
                    break;
                }
                p = desc + ((nh->n_descsz + 3u) & ~3u);
            }
        }
    }
    ++g_nmods;
    return 0;
}

void collect_modules() {
    g_nmods = 0;
    dl_iterate_phdr(module_cb, nullptr);
}
#endif

const Module* module_of(uintptr_t pc) {
    for (int i = 0; i < g_nmods; ++i)
        if (pc >= g_mods[i].lo && pc < g_mods[i].hi) return &g_mods[i];
    return nullptr;
}

void frame(Report& r, int i, uintptr_t pc) {
    r.str("  #").dec(i).str(i < 10 ? "  " : " ").hex(pc, 12);
    if (const Module* m = module_of(pc)) r.str("  ").str(base_name(m->name)).str("+").hex(pc - m->base);
    r.chr('\n');
}

int stack(Report& r, void* ctx) {
    uintptr_t pc, fp, lr;
    context_pc_fp(ctx, pc, fp, lr);
    r.str("\nstack:\n");
    int n = 0;
#ifdef __APPLE__
    // Apple code keeps frame pointers: walk them from the fault (backtrace() from the handler
    // would start in the handler and skip the faulting function).
    if (pc) frame(r, n++, pc);
    pthread_t self = pthread_self();
    const uintptr_t top = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(self));
    const uintptr_t bottom = top - pthread_get_stacksize_np(self);
    uintptr_t prev = 0;
    while (fp && n < kMaxFrames && fp >= bottom && fp + 2 * sizeof(uintptr_t) <= top && fp > prev &&
           (fp & (sizeof(uintptr_t) - 1)) == 0) {
        const auto* f = reinterpret_cast<const uintptr_t*>(fp);
        uintptr_t ret = f[1];
#ifdef __aarch64__
        ret &= 0x00007fffffffffffull;   // pointer authentication bits above the 47-bit address
#endif
        if (!ret) break;
        frame(r, n++, ret);
        prev = fp;
        fp = f[0];
    }
    (void)lr;
#else
    // Unwind tables (frame pointers are not kept): the unwinder passes the signal frame, and the
    // trace starts at the faulting pc.
    const int got = ::backtrace(g_frames, kMaxFrames);
    int first = 0;
    for (int i = 0; i < got; ++i)
        if (reinterpret_cast<uintptr_t>(g_frames[i]) == pc) {
            first = i;
            break;
        }
    for (int i = first; i < got; ++i) frame(r, n++, reinterpret_cast<uintptr_t>(g_frames[i]));
    (void)fp;
    (void)lr;
#endif
    return n;
}

void modules(Report& r) {
    r.str("\nmodules:\n");
    for (int i = 0; i < g_nmods; ++i) {
        const Module& m = g_mods[i];
        r.str("  ").hex(m.base, 12).str(" ").hex(m.lo, 12).str("-").hex(m.hi, 12).str("  ");
        r.str(m.id_len ? "" : "-");
        r.bytes_hex(m.id, m.id_len);
        r.str("  ").str(m.name).chr('\n');
    }
}

void handler(int sig, siginfo_t* info, void* ctx) {
    if (g_busy) {   // a fault while reporting: end now
        ::signal(sig, SIG_DFL);
        ::raise(sig);
        return;
    }
    g_busy = 1;
    const int saved_errno = errno;
    State& s = state();
    Report& r = report();
    r.clear();
    timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    r.str("keepterm crash report\n");
    r.str("version: ").str(s.version).chr('\n');
    r.str("role: ").str(s.role).chr('\n');
    r.str("os: ").str(s.os).chr('\n');
    r.str("executable: ").str(s.exe).chr('\n');
    r.str("time: ").dec(static_cast<long long>(now.tv_sec)).chr('\n');
    r.str("pid: ").dec(::getpid()).str("  thread: ").dec(static_cast<long long>(thread_id())).chr('\n');
    r.str("signal: ").dec(sig).str(" ").str(signal_name(sig)).chr('\n');
    if (info) {
        r.str("code: ").dec(info->si_code);
        const char* cn = code_name(sig, info->si_code);
        if (*cn) r.str(" (").str(cn).str(")");
        if (info->si_code == SI_USER) r.str(", pid ").dec(info->si_pid);
        r.chr('\n');
        // The faulting address, for faults the kernel raised (si_code > 0; kill/raise have none).
        if (info->si_code > 0) r.str("address: ").hex(reinterpret_cast<uintptr_t>(info->si_addr), 12).chr('\n');
    }
    if (s.reason[0]) r.str("reason: ").str(s.reason).chr('\n');
    collect_modules();
    registers(r, ctx);
    stack(r, ctx);
    modules(r);

    // The report file: crash-<time>-<pid>.txt in the folder install() made.
    char path[sizeof s.dir + 64];
    std::size_t k = 0;
    auto put = [&](const char* t) {
        while (*t && k + 1 < sizeof path) path[k++] = *t++;
    };
    put(s.dir);
    put("/crash-");
    char num[24];
    auto putnum = [&](long long v) {
        int i = 0;
        do {
            num[i++] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v && i < 23);
        while (i && k + 1 < sizeof path) path[k++] = num[--i];
    };
    putnum(static_cast<long long>(now.tv_sec));
    put("-");
    putnum(::getpid());
    put(".txt");
    path[k] = 0;
    const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        write_all(fd, r.data(), r.size());
        ::close(fd);
    }
    static const char banner[] = "\n*** keepterm crashed ***\n";
    write_all(STDERR_FILENO, banner, sizeof banner - 1);
    write_all(STDERR_FILENO, r.data(), r.size());
    if (fd >= 0) {
        write_all(STDERR_FILENO, "report: ", 8);
        write_all(STDERR_FILENO, path, k);
        write_all(STDERR_FILENO, "\n", 1);
    }
    errno = saved_errno;
    // The default action now (SA_RESETHAND made it so): the signal again ends the process as it
    // would have ended without the handler (a core dump, the exit status of the signal).
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

}  // namespace

bool install_platform() {
    State& s = state();
    utsname u{};
    if (::uname(&u) == 0) {
        Report& r = report();
        r.clear();
        r.str(u.sysname).chr(' ').str(u.release).chr(' ').str(u.machine);
#ifdef __APPLE__
        char product[64] = "";
        size_t len = sizeof product;
        if (::sysctlbyname("kern.osproductversion", product, &len, nullptr, 0) == 0) r.str(" (macOS ").str(product).str(")");
#endif
        r.chr(0);
        copy(s.os, sizeof s.os, r.data());
        r.clear();
    }
#ifdef __APPLE__
    uint32_t size = sizeof s.exe;
    if (_NSGetExecutablePath(s.exe, &size) != 0) s.exe[0] = 0;
#else
    const ssize_t n = ::readlink("/proc/self/exe", s.exe, sizeof s.exe - 1);
    s.exe[n > 0 ? n : 0] = 0;
    // The first backtrace() loads the unwinder (dlopen, malloc): not in the handler.
    void* warm[4];
    (void)::backtrace(warm, 4);
#endif
    // Our own stack for the handler: a stack overflow leaves none to run on.
    static void* alt = ::mmap(nullptr, kAltStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (alt != MAP_FAILED) {
        stack_t st{};
        st.ss_sp = alt;
        st.ss_size = kAltStack;
        ::sigaltstack(&st, nullptr);
    }
    struct sigaction sa{};
    sa.sa_sigaction = handler;
    sa.sa_flags = static_cast<int>(SA_SIGINFO | SA_ONSTACK | SA_RESETHAND);   // SA_RESETHAND is bit 31 on glibc
    sigemptyset(&sa.sa_mask);
    for (int sig : kSignals) ::sigaction(sig, &sa, nullptr);
    return true;
}

}  // namespace kt::crash::detail

#endif  // !_WIN32
