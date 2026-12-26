#include "base/crash.h"

#include <cstdlib>
#include <exception>
#include <filesystem>
#include <typeinfo>

#include "base/crash_internal.h"

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define KT_CRASH_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define KT_CRASH_SANITIZED 1
#endif
#endif

namespace kt::crash {

namespace detail {

State& state() {
    static State s;
    return s;
}

Report& report() {
    static Report r;
    return r;
}

[[noreturn]] void on_terminate() {
    State& s = state();
    char* r = s.reason;
    const std::size_t cap = sizeof s.reason;
    auto put = [&](const char* text) {
        std::size_t n = std::strlen(r);
        copy(r + n, cap - n, text);
    };
    r[0] = 0;
    if (std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& x) {
            put("uncaught exception (");
            put(typeid(x).name());
            put("): ");
            put(x.what());
        } catch (...) {
            put("uncaught exception (not a std::exception)");
        }
    } else {
        put("std::terminate called without an exception");
    }
    std::abort();
}

// Platform part (crash_posix.cpp, crash_win.cpp): fills state().os and state().exe, installs
// the handlers.
bool install_platform();

}  // namespace detail

namespace {
bool g_installed = false;
std::string g_dir;
}  // namespace

bool install(const Options& o) {
    if (g_installed) return true;
#ifdef KT_CRASH_SANITIZED
    (void)o;
    return false;
#else
    if (o.dir.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(std::u8string(o.dir.begin(), o.dir.end())), ec);
    detail::State& s = detail::state();
    detail::copy(s.version, sizeof s.version, o.version.c_str());
    detail::copy(s.role, sizeof s.role, o.role.c_str());
    detail::copy(s.dir, sizeof s.dir, o.dir.c_str());
    if (!detail::install_platform()) return false;
    std::set_terminate(detail::on_terminate);
    g_dir = o.dir;
    g_installed = true;
    return true;
#endif
}

bool installed() { return g_installed; }

const std::string& report_dir() { return g_dir; }

}  // namespace kt::crash
