// gzip (RFC 1952) in memory, over the vendored zlib: the workspace state backups.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace kt::ws {

// True when `data` starts with the gzip magic (1f 8b).
bool is_gzip(std::string_view data);

// One gzip member holding `data`, at `level` 1..9 (clamped). Empty only when zlib fails.
std::string gzip_compress(std::string_view data, int level = 6);

// The data of one gzip member. nullopt when it is not gzip, damaged (a CRC or length mismatch),
// cut short, followed by other bytes, or larger than `max_size` once unpacked.
std::optional<std::string> gzip_decompress(std::string_view gz, std::size_t max_size);

}  // namespace kt::ws
