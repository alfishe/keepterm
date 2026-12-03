#include "workspace/gzip.h"

#include <algorithm>
#include <climits>

#include <zlib.h>

namespace kt::ws {

namespace {
constexpr int kGzipWindow = 15 + 16;   // 32 KiB window, gzip header and trailer
constexpr std::size_t kChunk = 64 * 1024;

unsigned chunk_of(std::size_t left) { return static_cast<unsigned>(std::min<std::size_t>(left, UINT_MAX / 2)); }
}  // namespace

bool is_gzip(std::string_view data) {
    return data.size() >= 2 && static_cast<unsigned char>(data[0]) == 0x1f && static_cast<unsigned char>(data[1]) == 0x8b;
}

std::string gzip_compress(std::string_view data, int level) {
    z_stream z{};
    if (deflateInit2(&z, std::clamp(level, 1, 9), Z_DEFLATED, kGzipWindow, 8, Z_DEFAULT_STRATEGY) != Z_OK) return {};
    std::string out;
    out.resize(deflateBound(&z, static_cast<uLong>(data.size())) + 32);
    std::size_t in_pos = 0, out_pos = 0;
    int rc = Z_OK;
    while (rc == Z_OK) {
        if (out_pos == out.size()) out.resize(out.size() * 2);
        z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data() + in_pos));
        z.avail_in = chunk_of(data.size() - in_pos);
        z.next_out = reinterpret_cast<Bytef*>(out.data() + out_pos);
        z.avail_out = chunk_of(out.size() - out_pos);
        const unsigned in0 = z.avail_in, out0 = z.avail_out;
        const bool last = in_pos + in0 == data.size();
        rc = deflate(&z, last ? Z_FINISH : Z_NO_FLUSH);
        in_pos += in0 - z.avail_in;
        out_pos += out0 - z.avail_out;
        if (rc == Z_BUF_ERROR) rc = Z_OK;   // no progress possible without more room: grow and go on
    }
    deflateEnd(&z);
    if (rc != Z_STREAM_END) return {};
    out.resize(out_pos);
    return out;
}

std::optional<std::string> gzip_decompress(std::string_view gz, std::size_t max_size) {
    if (!is_gzip(gz)) return std::nullopt;
    z_stream z{};
    if (inflateInit2(&z, kGzipWindow) != Z_OK) return std::nullopt;
    std::string out;
    std::size_t in_pos = 0;
    int rc = Z_OK;
    while (rc == Z_OK) {
        const std::size_t room = std::min(kChunk, max_size + 1 - std::min(out.size(), max_size));
        const std::size_t at = out.size();
        out.resize(at + room);
        z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(gz.data() + in_pos));
        z.avail_in = chunk_of(gz.size() - in_pos);
        z.next_out = reinterpret_cast<Bytef*>(out.data() + at);
        z.avail_out = static_cast<unsigned>(room);
        const unsigned in0 = z.avail_in;
        rc = inflate(&z, Z_NO_FLUSH);
        in_pos += in0 - z.avail_in;
        out.resize(at + room - z.avail_out);
        if (out.size() > max_size) rc = Z_MEM_ERROR;
        else if (rc == Z_BUF_ERROR && in_pos < gz.size()) rc = Z_OK;   // output full: more room next turn
    }
    inflateEnd(&z);
    if (rc != Z_STREAM_END || in_pos != gz.size()) return std::nullopt;
    return out;
}

}  // namespace kt::ws
