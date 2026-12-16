#include "pty/agent/scraper.h"

#include <algorithm>

namespace kt::pty::agent {
namespace {

// At most this many rows are caught up after the window moved down; more means a resync.
constexpr int32_t kMaxCatchUp = 32766;   // the tallest console buffer
// ReadConsoleOutputW fails on old consoles above a 64 KiB heap limit.
constexpr int kMaxCellsPerRead = 8192;

constexpr uint16_t kAttrMask = 0x00FF | kAttrReverse | kAttrUnderscore;

constexpr uint8_t console_to_ansi(unsigned c) {
    return static_cast<uint8_t>(((c & 1u) << 2) | (c & 2u) | ((c & 4u) >> 2) | (c & 8u));
}

bool is_high(char16_t c) { return c >= 0xD800 && c <= 0xDBFF; }
bool is_low(char16_t c) { return c >= 0xDC00 && c <= 0xDFFF; }

// East Asian Wide/Fullwidth blocks of the BMP. The console stores such a character in two
// cells; on consoles that do not set LEADING/TRAILING the code unit appears twice.
bool wide_guess(char16_t c) {
    return (c >= 0x1100 && c <= 0x115F) || (c >= 0x2E80 && c <= 0xA4CF && c != 0x303F) ||
           (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE4F) ||
           (c >= 0xFF00 && c <= 0xFF60) || (c >= 0xFFE0 && c <= 0xFFE6);
}

bool is_blank(const ConCell& c) {
    return (c.ch == u' ' || c.ch == 0) && (c.attr & 0xF0) == 0 && !(c.attr & (kAttrReverse | kAttrUnderscore));
}

// Marks cells that continue the character to their left (second half of a wide character or
// the low half of a surrogate pair). Left to right, so "AAAA" of a doubled wide code unit
// pairs up as (A A)(A A).
void continuation_map(const ConCell* row, int w, std::vector<uint8_t>& cont) {
    cont.assign(static_cast<std::size_t>(w), 0);
    for (int x = 0; x < w; ++x) {
        const ConCell& c = row[x];
        if (c.attr & kAttrTrailing) {
            cont[static_cast<std::size_t>(x)] = 1;
            continue;
        }
        if (x + 1 >= w) break;
        const ConCell& n = row[x + 1];
        if (c.attr & kAttrLeading) continue;  // the next cell carries TRAILING
        if ((is_high(c.ch) && is_low(n.ch)) || (n.ch == c.ch && wide_guess(c.ch) && !(n.attr & kAttrLeading))) {
            cont[static_cast<std::size_t>(x + 1)] = 1;
            ++x;
        }
    }
}

void put_utf8(std::string& o, char32_t cp) {
    if (cp < 0x80) {
        o.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        o.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        o.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        o.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        o.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        o.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool read_rows(IConsole& con, int32_t top, int rows, int16_t left, int w, ConCell* out) {
    const int chunk = std::max(1, kMaxCellsPerRead / std::max(1, w));
    for (int r = 0; r < rows; r += chunk) {
        const int n = std::min(chunk, rows - r);
        if (!con.read(static_cast<int16_t>(top + r), static_cast<int16_t>(n), left, static_cast<int16_t>(w),
                      std::span(out + static_cast<std::ptrdiff_t>(r) * w, static_cast<std::size_t>(n * w)))) {
            return false;
        }
    }
    return true;
}

bool same_geometry(const ConInfo& a, const ConInfo& b) {
    return a.buf_w == b.buf_w && a.buf_h == b.buf_h && a.win_left == b.win_left && a.win_top == b.win_top &&
           a.win_w == b.win_w && a.win_h == b.win_h && a.cur_x == b.cur_x && a.cur_y == b.cur_y;
}

// The marker's cells: four fixed private-use code points, then the counter in eight nibbles.
void make_marker(uint32_t n, std::vector<ConCell>& out) {
    out.resize(kMarkerCells);
    for (int i = 0; i < 4; ++i) out[static_cast<std::size_t>(i)] = ConCell{static_cast<char16_t>(0xF8F0 + i), kAttrDefault};
    for (int i = 0; i < 8; ++i) {
        out[static_cast<std::size_t>(4 + i)] = ConCell{static_cast<char16_t>(0xF8E0 + ((n >> (4 * i)) & 0xFu)), kAttrDefault};
    }
}

}  // namespace

int32_t Scraper::find_marker(IConsole& con, const std::vector<ConCell>& cells, int32_t row, int32_t limit) {
    if (row < 0 || cells.size() != static_cast<std::size_t>(kMarkerCells)) return -1;
    std::vector<ConCell> got(kMarkerCells);
    const int32_t start = std::min(row, limit);
    if (start < 0) return -1;
    if (con.read(static_cast<int16_t>(start), 1, 0, kMarkerCells, got) && got == cells) return start;
    // Content only shifts up: look above, nearest first.
    constexpr int32_t kChunk = kMaxCellsPerRead / kMarkerCells;
    std::vector<ConCell> rows;
    for (int32_t end = start; end > 0;) {
        const int32_t n = std::min(kChunk, end);
        const int32_t top = end - n;
        rows.resize(static_cast<std::size_t>(n) * kMarkerCells);
        if (!con.read(static_cast<int16_t>(top), static_cast<int16_t>(n), 0, kMarkerCells, rows)) return -1;
        for (int32_t r = n - 1; r >= 0; --r) {
            if (std::equal(cells.begin(), cells.end(), rows.begin() + static_cast<std::ptrdiff_t>(r) * kMarkerCells)) {
                return top + r;
            }
        }
        end = top;
    }
    return -1;
}

int32_t Scraper::marker_row_for(const ConInfo& a) {
    return a.win_top - 1 - (a.win_top - 1) / 8;
}

bool Scraper::write_pending(IConsole& con, int32_t row) {
    make_marker(++marker_n_, pending_);
    if (con.write(static_cast<int16_t>(row), 0, pending_)) {
        pending_from_ = row;
        return true;
    }
    pending_from_ = -1;
    pending_.clear();
    return false;
}

bool Scraper::read_tracked(IConsole& con, int32_t top, int rows, int16_t left, int w, const std::vector<ConCell>& ref,
                           int32_t ref_row, int32_t& drift) {
    const int chunk = std::max(1, kMaxCellsPerRead / std::max(1, w));
    drift = 0;
    for (int r = 0; r < rows; r += chunk) {
        const int n = std::min(chunk, rows - r);
        bool ok = false;
        for (int tries = 0; tries < 16 && !ok; ++tries) {
            const int32_t row = top + r - drift;
            if (row < 0) return false;   // shifted out of the buffer
            if (!con.read(static_cast<int16_t>(row), static_cast<int16_t>(n), left, static_cast<int16_t>(w),
                          std::span(&scratch_[static_cast<std::size_t>(r) * static_cast<std::size_t>(w)],
                                    static_cast<std::size_t>(n) * static_cast<std::size_t>(w)))) {
                return false;
            }
            // The chunk counts if the marker is where the last look found it: nothing shifted
            // in between (one read is atomic in the console host).
            const int32_t now = find_marker(con, ref, ref_row - drift, ref_row - drift);
            if (now < 0) return false;
            ok = ref_row - now == drift;
            drift = ref_row - now;
        }
        if (!ok) return false;
    }
    return true;
}

bool Scraper::overwritten(const ConCell* row) const {
    // Only the pending marker can be there: the row it took leaves the window in the read that
    // finds it, before it becomes the reference.
    return pending_.size() == static_cast<std::size_t>(kMarkerCells) && std::equal(pending_.begin(), pending_.end(), row);
}

bool Scraper::pending_moved_with(IConsole& con, int32_t prow, int32_t drift, const std::vector<ConCell>& ref,
                                 int32_t ref_row) {
    // Both markers were found before the rows were read, maybe across a shift: the pending one
    // must sit where the same drift puts it, while the reference stays put.
    return find_marker(con, pending_, prow - drift, prow - drift) == prow - drift &&
           find_marker(con, ref, ref_row - drift, ref_row - drift) == ref_row - drift;
}

bool Scraper::rows_as_read(IConsole& con, int32_t row, int32_t from, int16_t left, int w) {
    const int32_t end = from + static_cast<int32_t>(scratch_.size() / static_cast<std::size_t>(w));
    if (row - 1 < from || row + 1 >= end) return false;
    check_.resize(static_cast<std::size_t>(3) * static_cast<std::size_t>(w));
    if (!read_rows(con, row - 1, 3, left, w, check_.data())) return false;
    const auto at = [&](int32_t r) { return scratch_.begin() + static_cast<std::ptrdiff_t>(r - from) * w; };
    const auto c = check_.begin();
    return std::equal(c, c + w, at(row - 1)) && std::equal(c + w + kMarkerCells, c + 2 * w, at(row) + kMarkerCells) &&
           std::equal(c + 2 * w, c + 3 * w, at(row + 1));
}

void Scraper::drop_markers() {
    marker_row_ = -1;
    marker_.clear();
    pending_from_ = -1;
    pending_.clear();
}

std::string Scraper::start() {
    // win32-input-mode: the host's encoder may send keys as INPUT_RECORD fields.
    return "\x1b[?9001h";
}

void Scraper::cup(std::string& o, int y, int x) {
    if (host_y_ == y && host_x_ == x) return;
    o += "\x1b[";
    o += std::to_string(y + 1);
    o += ';';
    o += std::to_string(x + 1);
    o += 'H';
    host_y_ = y;
    host_x_ = x;
}

void Scraper::set_sgr(std::string& o, uint16_t attr) {
    attr &= kAttrMask;
    if (attr == sgr_) return;
    sgr_ = attr;
    o += "\x1b[0";
    const unsigned fg = attr & 0xFu, bg = (attr >> 4) & 0xFu;
    if (fg != 7) {
        const unsigned a = console_to_ansi(fg);
        o += ';';
        o += std::to_string(a < 8 ? 30 + a : 90 + a - 8);
    }
    if (bg != 0) {
        const unsigned a = console_to_ansi(bg);
        o += ';';
        o += std::to_string(a < 8 ? 40 + a : 100 + a - 8);
    }
    if (attr & kAttrReverse) o += ";7";
    if (attr & kAttrUnderscore) o += ";4";
    o += 'm';
}

void Scraper::reset_model(std::string& o, int w, int h, int32_t top) {
    set_sgr(o, kAttrDefault);
    o += "\x1b[H\x1b[2J";
    host_y_ = 0;
    host_x_ = 0;
    w_ = w;
    h_ = h;
    top_ = top;
    model_.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), ConCell{});
    valid_ = true;
}

void Scraper::emit_text(std::string& o, const ConCell* row, int from, int to) {
    std::vector<uint8_t> cont;
    continuation_map(row, w_, cont);
    for (int x = from; x < to; ++x) {
        if (cont[static_cast<std::size_t>(x)]) continue;
        const ConCell& c = row[x];
        set_sgr(o, c.attr);
        char32_t cp = c.ch;
        int cells = 1;
        if (is_high(c.ch) && x + 1 < w_ && cont[static_cast<std::size_t>(x + 1)] && is_low(row[x + 1].ch)) {
            cp = 0x10000 + ((char32_t{c.ch} - 0xD800) << 10) + (char32_t{row[x + 1].ch} - 0xDC00);
            cells = 2;
        } else if (is_high(c.ch) || is_low(c.ch)) {
            cp = 0xFFFD;
        } else if (cp < 0x20 || cp == 0x7F) {
            cp = U' ';
        } else if (x + 1 < w_ && cont[static_cast<std::size_t>(x + 1)]) {
            cells = 2;
        }
        put_utf8(o, cp);
        host_x_ += cells;
    }
    if (host_x_ >= w_) host_x_ = -1;  // pending wrap: position unknown until the next CUP
}

void Scraper::emit_row(std::string& o, int y, const ConCell* now) {
    ConCell* old = &model_[static_cast<std::size_t>(y) * static_cast<std::size_t>(w_)];
    int a = -1, b = -1;
    for (int x = 0; x < w_; ++x) {
        if (!(old[x] == now[x])) {
            if (a < 0) a = x;
            b = x + 1;
        }
    }
    if (a < 0) return;
    std::vector<uint8_t> cn, co;
    continuation_map(now, w_, cn);
    continuation_map(old, w_, co);
    while (a > 0 && (cn[static_cast<std::size_t>(a)] || co[static_cast<std::size_t>(a)])) --a;
    while (b < w_ && (cn[static_cast<std::size_t>(b)] || co[static_cast<std::size_t>(b)])) ++b;
    int end = w_;
    while (end > 0 && is_blank(now[end - 1])) --end;
    while (end < w_ && cn[static_cast<std::size_t>(end)]) ++end;  // never split a wide character
    cup(o, y, a);
    if (b > end) {
        if (a < end) emit_text(o, now, a, end);
        if (host_x_ < 0) cup(o, y, end);  // after pending wrap (not reachable: end < w)
        set_sgr(o, kAttrDefault);
        o += "\x1b[K";
    } else {
        emit_text(o, now, a, b);
    }
    std::copy(now, now + w_, old);
}

bool Scraper::probe(IConsole& con) {
    if (!valid_ || need_full_ || repaint_) return true;
    ConInfo a;
    if (!con.info(a)) return false;
    if (!same_geometry(a, last_) || a.cur_visible != last_.cur_visible) return true;
    const int y0 = std::max<int>(a.win_top, a.cur_y - 1);
    const int y1 = std::min<int>(a.win_top + a.win_h, a.cur_y + 2);
    if (y1 <= y0 || a.win_w != w_) return true;
    scratch_.resize(static_cast<std::size_t>((y1 - y0) * w_));
    if (!read_rows(con, y0, y1 - y0, a.win_left, w_, scratch_.data())) return true;
    for (int y = y0; y < y1; ++y) {
        const int my = y - a.win_top;
        if (!std::equal(scratch_.begin() + (y - y0) * w_, scratch_.begin() + (y - y0 + 1) * w_,
                        model_.begin() + my * w_)) {
            return true;
        }
    }
    return false;
}

std::string Scraper::scrape(IConsole& con) {
    ++scrapes_;
    ConInfo a, b;
    int32_t from = 0;
    int w = 0, h = 0;
    bool consistent = false;
    std::string o;
    int32_t base = top_;   // where the rows the host shows are in the buffer now
    int32_t mrow = -2, prow = -2;
    bool lost = false, fresh_up = false;
    int32_t drift = 0;   // how far the content shifted while a tracked read ran
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (!con.info(a) || a.win_w <= 0 || a.win_h <= 0) return {};
        w = a.win_w;
        h = a.win_h;
        const bool alt = a.buf_h <= a.win_h;
        // Nothing but blanks reached the host yet, and output moved the window down: the rows
        // above it are caught up as if a blank window at the top of the buffer had been painted.
        // This holds across resets (a resize right after the spawn changes the size).
        fresh_up = fresh_ && !alt && a.win_top > 0 && a.win_top <= kMaxCatchUp;
        const bool same = fresh_up || (valid_ && !alt && !alt_ && w == w_ && h == h_);
        // At the bottom of a full buffer conhost shifts the content: the marker says by how much.
        base = fresh_up ? 0 : top_;
        lost = false;
        const bool markable = !alt && a.win_top > 0 && a.buf_w >= kMarkerCells;
        mrow = same && marker_row_ >= 0 ? find_marker(con, marker_, marker_row_, a.win_top - 1) : -2;
        prow = markable && pending_from_ >= 0 ? find_marker(con, pending_, pending_from_, a.win_top - 1) : -2;
        // The old marker measures the shift. The pending one may sit lower than `pending_from_`
        // (content shifted while it was written): it measures only when the write was proven
        // to land where meant. Found by a consistent read, it is the reference for the next one.
        // At the bottom with a marker to go by but none that measures, the shift is unknown.
        if (mrow >= 0) base = top_ - (marker_row_ - mrow);
        else if (prow >= 0 && pending_sure_) base = top_ - (pending_from_ - prow);
        else if (same && a.win_top + a.win_h >= a.buf_h &&
                 (marker_row_ >= 0 || pending_from_ >= 0 || (!fresh_up && last_.win_top + last_.win_h < last_.buf_h)))
            lost = true;   // or the buffer filled since the last scrape, with no marker placed yet
        if (same && skip_due_) lost = true;   // an earlier skip could not be painted yet
        from = a.win_top;
        if (same && !lost && a.win_top > base && a.win_top - base <= kMaxCatchUp) from = base;
        // No marker to go by (none yet, or lost): an anchor is written before the rows are read,
        // above the rows this read sends, and found by the read itself, so where the write
        // landed never matters.
        if (markable && (pending_from_ < 0 || prow == -1) && (marker_row_ < 0 || mrow == -1)) {
            const int32_t row = marker_row_for(a);
            if (row < from && write_pending(con, row)) {
                pending_sure_ = false;
                prow = find_marker(con, pending_, pending_from_, a.win_top - 1);
            }
        }
        const int rows = a.win_top + h - from;
        scratch_.resize(static_cast<std::size_t>(rows) * static_cast<std::size_t>(w));
        // With a marker to follow, the rows are read as they were when it was found, even if
        // the content shifts between the chunks of a long read.
        if (mrow >= 0 || prow >= 0) {
            const std::vector<ConCell>& ref = mrow >= 0 ? marker_ : pending_;
            const int32_t ref_row = mrow >= 0 ? mrow : prow;
            int32_t d = 0;
            if (read_tracked(con, from, rows, a.win_left, w, ref, ref_row, d) &&
                (mrow < 0 || prow < 0 || pending_moved_with(con, prow, d, ref, ref_row))) {
                drift = d;
                consistent = true;
                break;
            }
        }
        if (!read_rows(con, from, rows, a.win_left, w, scratch_.data())) {
            // The rows that left the window may be gone already; read the window alone.
            if (from == a.win_top) return {};
            from = a.win_top;
            scratch_.resize(static_cast<std::size_t>(h) * static_cast<std::size_t>(w));
            if (!read_rows(con, from, h, a.win_left, w, scratch_.data())) return {};
        }
        if (!con.info(b)) return {};
        // With no marker in a full buffer only the rows themselves show a shift: the first ones
        // read must still be there. (Content that repeats with the shift's period hides it.)
        bool steady = true;
        if (mrow < 0 && prow < 0 && from < a.win_top && a.win_top + a.win_h >= a.buf_h) {
            const int n = std::min(rows, std::max(1, kMaxCellsPerRead / std::max(1, w)));
            check_.resize(static_cast<std::size_t>(n) * static_cast<std::size_t>(w));
            steady = read_rows(con, from, n, a.win_left, w, check_.data()) &&
                     std::equal(check_.begin(), check_.end(), scratch_.begin());
        }
        // Same geometry and unmoved markers: the rows and the markers were read from one state.
        if (steady && same_geometry(a, b) && (mrow < 0 || find_marker(con, marker_, mrow, mrow) == mrow) &&
            (prow < 0 || find_marker(con, pending_, prow, prow) == prow)) {
            consistent = true;
            break;
        }
    }
    // After three moving reads the next probe scrapes again. Nothing of such a read is painted
    // from a full buffer (also one that filled while it was read) when rows left the window or
    // a skip is due: the shift it would be painted at is unknown, so the window could repeat
    // rows the host has, and the markers would no longer match the host's rows (the next
    // scrape would send rows that left the window again). The host's model and the markers
    // stay as they were. With a marker that measures the shift later, the rows wait in the
    // buffer (if the marker leaves it meanwhile, that is a skip). With none, waiting lets the
    // content shift unmeasured: the rows above the window are a skip, painted by the next read
    // that settles (from the window down, a short one), so the window and the markers match.
    // Elsewhere the last read is used.
    need_full_ = !consistent;
    if (!consistent) {
        bool filled = a.win_top + a.win_h >= a.buf_h;
        if (!filled) {
            ConInfo c;
            filled = con.info(c) && c.win_top + c.win_h >= c.buf_h;
        }
        if (lost || (filled && from < a.win_top)) {
            if (lost || !(mrow >= 0 || (prow >= 0 && pending_sure_))) skip_due_ = true;
            ++unsettled_;
            return {};
        }
    }

    const bool alt = a.buf_h <= a.win_h;
    if (fresh_up) {
        reset_model(o, w, h, 0);
        if (!lost && a.win_top + a.win_h >= a.buf_h) {
            // The window reached the bottom before the first look: the first rows may have left
            // the buffer already. The notice scrolls into the host scrollback above them.
            ++skips_;
            o += "\x1b[2m[keepterm: output skipped]\x1b[0m";
            cup(o, h - 1, 0);
            o += '\n';
        }
    }
    if (alt != alt_) {
        set_sgr(o, kAttrDefault);
        o += alt ? "\x1b[?1049h" : "\x1b[?1049l";
        alt_ = alt;
        valid_ = false;
    }
    if (lost) skip_due_ = false;
    if (lost) {
        // The marker left the buffer: rows went by unseen. The host's screen goes to its
        // scrollback as it is, then one dim line says so, then the window is painted afresh.
        ++skips_;
        set_sgr(o, kAttrDefault);
        cup(o, h_ - 1, 0);
        o += "\r\n\x1b[2m[keepterm: output skipped]\x1b[0m";
        o.append(static_cast<std::size_t>(h_), '\n');
        valid_ = false;
    }
    if (!valid_ || w != w_ || h != h_ || (!alt && a.win_top < base) ||
        (!alt && a.win_top > base && from == a.win_top)) {
        reset_model(o, w, h, a.win_top);
    } else if (!alt && a.win_top > base) {
        // The window (or the content under it) moved down: emit each leaving row, then scroll
        // it into the host scrollback.
        const int32_t k = a.win_top - base;
        for (int32_t i = 0; i < k; ++i) {
            const int32_t abs_row = base + i;
            const ConCell* row = &scratch_[static_cast<std::size_t>(abs_row - from) * static_cast<std::size_t>(w)];
            // A marker in a row the host never had: the content shifted by more than the margin
            // while it was written, and it took the row's first cells. They are gone in the
            // console too: a notice scrolls out first, then the rest of the row, marker blanked.
            if (a.win_left == 0 && w >= kMarkerCells && overwritten(row)) {
                ++skips_;
                set_sgr(o, kAttrDefault);
                cup(o, 0, 0);
                o += "\x1b[2K\x1b[2m[keepterm: output skipped]\x1b[0m";
                cup(o, h - 1, 0);
                o += '\n';
                std::move(model_.begin() + w, model_.end(), model_.begin());
                std::fill(model_.end() - w, model_.end(), ConCell{});
                std::fill_n(&scratch_[static_cast<std::size_t>(abs_row - from) * static_cast<std::size_t>(w)], kMarkerCells, ConCell{});
            }
            emit_row(o, 0, row);
            set_sgr(o, kAttrDefault);
            cup(o, h - 1, host_y_ == h - 1 && host_x_ >= 0 ? host_x_ : 0);
            o += '\n';
            std::move(model_.begin() + w, model_.end(), model_.begin());
            std::fill(model_.end() - w, model_.end(), ConCell{});
        }
        top_ = a.win_top;
    } else {
        top_ = a.win_top;
    }

    if (repaint_) {
        // A cell no console holds: every cell of the window differs from the model.
        std::fill(model_.begin(), model_.end(), ConCell{u'\uFFFF', 0xFFFF});
        repaint_ = false;
    }
    for (int y = 0; y < h; ++y) {
        emit_row(o, y, &scratch_[static_cast<std::size_t>(a.win_top + y - from) * static_cast<std::size_t>(w)]);
    }

    const int cy = std::clamp<int>(a.cur_y - a.win_top, 0, h - 1);
    const int cx = std::clamp<int>(a.cur_x - a.win_left, 0, w - 1);
    const bool moved = !same_geometry(a, last_);
    if (!o.empty() || moved || host_y_ != cy || host_x_ != cx) {
        host_y_ = -1;  // always reposition: the host may have wrapped
        cup(o, cy, cx);
    }
    if (a.cur_visible != host_visible_) {
        o += a.cur_visible ? "\x1b[?25h" : "\x1b[?25l";
        host_visible_ = a.cur_visible;
    }
    std::u16string t = con.title();
    if (t != title_) {
        title_ = t;
        o += "\x1b]2;";
        for (std::size_t i = 0; i < t.size(); ++i) {
            char16_t c = t[i];
            if (c < 0x20 || c == 0x7F) continue;
            if (is_high(c) && i + 1 < t.size() && is_low(t[i + 1])) {
                put_utf8(o, 0x10000 + ((char32_t{c} - 0xD800) << 10) + (char32_t{t[i + 1]} - 0xDC00));
                ++i;
            } else {
                put_utf8(o, (is_high(c) || is_low(c)) ? char32_t{0xFFFD} : char32_t{c});
            }
        }
        o += "\x1b\\";
    }
    // Markers. Their rows are in the coordinates of this read only when it was consistent.
    if (drift > 0) {
        // The content shifted under a tracked read: the window just painted now starts `drift`
        // rows higher, and so do the markers. Nothing is written into the moved buffer.
        top_ -= drift;
        if (mrow >= 0) mrow -= drift;
        if (prow >= 0) prow -= drift;
    }
    if (alt || w != w_ || h != h_ || a.buf_w < kMarkerCells) {
        drop_markers();
    } else if (consistent) {
        if (prow >= 0) {
            marker_ = std::move(pending_);
            marker_row_ = prow;
        } else if (mrow >= 0) {
            marker_row_ = mrow;
        } else if (mrow == -1) {
            marker_row_ = -1;
            marker_.clear();
        }
        if (prow != -2 && prow < 0) {   // the pending one was not found: written again below
            pending_from_ = -1;
            pending_.clear();
        } else if (prow >= 0) {
            pending_from_ = -1;
        }
        // A new marker goes `margin` rows above the window: if the content shifts by fewer rows
        // while it is written, it still lands in a row the host already has. It is renewed when
        // the old one drifted `margin` rows further up, so an idle console gets no writes.
        const bool full = a.win_top + a.win_h >= a.buf_h;
        const int32_t row = marker_row_for(a);
        const int32_t margin = a.win_top - 1 - row;
        if (drift == 0 && pending_from_ < 0 && a.win_top > 0 && (marker_row_ < 0 || marker_row_ < row - std::max(margin, 1))) {
            if (write_pending(con, row)) {
                // Proven in place when nothing shifted from the read to the end of the write: the
                // old marker did not move, or (none yet) the window had not reached the bottom
                // and is where it was (content shifts only after it does).
                // In a full buffer with no old marker, the rows around it must be as read.
                ConInfo c;
                pending_sure_ = marker_row_ >= 0 ? find_marker(con, marker_, marker_row_, marker_row_) == marker_row_
                                : !full          ? con.info(c) && same_geometry(a, c)
                                                 : rows_as_read(con, row, from, a.win_left, w);
            }
        }
    }
    if (fresh_) {   // once the window moved or shows something, the host has content
        const std::size_t off = static_cast<std::size_t>(a.win_top - from) * static_cast<std::size_t>(w);
        fresh_ = a.win_top == 0 && std::all_of(scratch_.begin() + static_cast<std::ptrdiff_t>(off),
                                               scratch_.begin() + static_cast<std::ptrdiff_t>(off) + static_cast<std::ptrdiff_t>(w) * h, is_blank);
    }
    last_ = a;
    if (o.empty()) return o;
    ++changes_;
    return "\x1b[?2026h" + o + "\x1b[?2026l";
}

}  // namespace kt::pty::agent
