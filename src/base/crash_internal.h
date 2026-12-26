// Shared by the crash handlers (base/crash.h): a fixed buffer the report is formatted into
// without the heap or printf (both may be broken, or locked, when the fault happens), and the
// state install() prepares.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>

namespace kt::crash::detail {

// The report text. Appends that do not fit are cut, never overrun.
class Report {
public:
    static constexpr std::size_t kSize = 96 * 1024;

    void clear() { n_ = 0; }
    const char* data() const { return buf_; }
    std::size_t size() const { return n_; }

    Report& str(const char* s) {
        if (!s) s = "(null)";
        while (*s && n_ < kSize) buf_[n_++] = *s++;
        return *this;
    }
    Report& chr(char c) {
        if (n_ < kSize) buf_[n_++] = c;
        return *this;
    }
    Report& dec(long long v) {
        char t[24];
        int i = 0;
        const bool neg = v < 0;
        unsigned long long u = neg ? 0ull - static_cast<unsigned long long>(v) : static_cast<unsigned long long>(v);
        do {
            t[i++] = static_cast<char>('0' + u % 10);
            u /= 10;
        } while (u && i < 23);
        if (neg) chr('-');
        while (i) chr(t[--i]);
        return *this;
    }
    // 0x-prefixed, at least `digits` hex digits.
    Report& hex(unsigned long long v, int digits = 1) {
        char t[17];
        int i = 0;
        do {
            t[i++] = "0123456789abcdef"[v & 15];
            v >>= 4;
        } while ((v || i < digits) && i < 16);
        str("0x");
        while (i) chr(t[--i]);
        return *this;
    }
    Report& bytes_hex(const unsigned char* p, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) chr("0123456789abcdef"[p[i] >> 4]).chr("0123456789abcdef"[p[i] & 15]);
        return *this;
    }
    // A register line: "  name=0x..." with 16 digits.
    Report& reg(const char* name, unsigned long long v) { return str("  ").str(name).chr('=').hex(v, 16); }

private:
    char buf_[kSize];
    std::size_t n_ = 0;
};

// What install() prepared (all fixed size: nothing is allocated when it is used).
struct State {
    char version[64] = "";
    char role[64] = "";
    char os[256] = "";
    char dir[1024] = "";          // UTF-8
    char exe[1024] = "";          // this executable, UTF-8
    char reason[1024] = "";       // set by the terminate handler before it aborts
};

State& state();
Report& report();

inline void copy(char* dst, std::size_t cap, const char* src) {
    std::size_t i = 0;
    for (; src && src[i] && i + 1 < cap; ++i) dst[i] = src[i];
    dst[i] = 0;
}

inline const char* base_name(const char* path) {
    const char* b = path;
    for (const char* p = path; p && *p; ++p)
        if (*p == '/' || *p == '\\') b = p + 1;
    return b;
}

// std::terminate: keeps what the uncaught exception said for the report, then aborts (the
// abort is the fault the handler reports).
[[noreturn]] void on_terminate();

}  // namespace kt::crash::detail
