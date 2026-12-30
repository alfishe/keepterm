#include "session/history_defer.h"

#include <cstring>

#include "base/crc32c.h"

namespace kt::session {

namespace {

constexpr char kMagic[4] = {'K', 'T', 'D', 'F'};
constexpr uint32_t kVersion = 1;

void put32(std::vector<std::byte>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFF));
}
void put64(std::vector<std::byte>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::byte>((v >> (8 * i)) & 0xFF));
}
uint64_t get(std::span<const std::byte> p, std::size_t at, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; ++i) v |= uint64_t{std::to_integer<uint8_t>(p[at + static_cast<std::size_t>(i)])} << (8 * i);
    return v;
}

}  // namespace

std::vector<std::byte> encode_deferral(const Deferral& d) {
    std::vector<std::byte> out;
    out.reserve(24 + d.cwd.size() + d.snapshot.size());
    for (char c : kMagic) out.push_back(static_cast<std::byte>(c));
    put32(out, kVersion);
    put64(out, d.from);
    put32(out, static_cast<uint32_t>(d.cwd.size()));
    for (char c : d.cwd) out.push_back(static_cast<std::byte>(c));
    out.insert(out.end(), d.snapshot.begin(), d.snapshot.end());
    put32(out, crc32c(out));
    return out;
}

Result<Deferral> decode_deferral(std::span<const std::byte> b) {
    auto bad = [](const char* what) { return make_error(Errc::corrupt, std::string("deferral snapshot: ") + what); };
    if (b.size() < 24) return bad("too short");
    if (std::memcmp(b.data(), kMagic, 4) != 0) return bad("not one");
    if (get(b, 4, 4) != kVersion) return bad("unknown version");
    if (get(b, b.size() - 4, 4) != crc32c(b.first(b.size() - 4))) return bad("checksum");
    Deferral d;
    d.from = get(b, 8, 8);
    const uint64_t n = get(b, 16, 4);
    if (n > b.size() - 24) return bad("cwd length");
    d.cwd.assign(reinterpret_cast<const char*>(b.data() + 20), static_cast<std::size_t>(n));
    const auto snap = b.subspan(20 + static_cast<std::size_t>(n), b.size() - 24 - static_cast<std::size_t>(n));
    d.snapshot.assign(snap.begin(), snap.end());
    return d;
}

}  // namespace kt::session
