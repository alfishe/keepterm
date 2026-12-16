// Console agent scraper: console screen buffer -> VT.
//
// Portable: the console is reached through IConsole, so the diff logic runs and is tested on
// every OS with a fake console. The real console lives in console_agent_win.cpp.
//
// The scraper keeps a model of the host's screen: the window size, the buffer row that the
// host's top row shows (`top`), every cell, the SGR state, the cursor and its visibility.
//
//   - Main buffer (buffer taller than the window): when the window moved down by k rows, the
//     rows that left the window are emitted first (repainted if they changed, or painted if
//     the host never saw them) and scrolled off with k line feeds at the bottom row, so they
//     become host scrollback. The window moving up (cls) clears the host screen and repaints.
//   - A full buffer shifts its content up instead of moving the window. A sync marker (12
//     private-use cells with a counter, in a row above the window that the host already has)
//     tells by how much: the rows between its old and new place left the window and are caught
//     up the same way. A marker that left the buffer means lost output: a dim
//     "[keepterm: output skipped]" line, then a full repaint. The marker rides up with the
//     content (or stays while the window moves down). A new one goes a margin (an eighth of
//     the rows above the window) above it, rows the host has even if the content shifts while
//     it is written, when there is none or the old one drifted another margin up. The next
//     consistent read that finds it makes it the reference; it measures that read's shift only
//     if the old one is gone and the write was proven in place (nothing moved meanwhile), else
//     a lost old marker is a skip. With no marker at all an anchor is written before the read.
//     A shift of more than the margin while a marker is written puts it over a row the host
//     does not have yet; that row's first cells are gone, and a marker found in a row that
//     leaves the window gets a skip notice before it (its cells blanked).
//     An idle console gets no writes. A long read goes in chunks; with a marker each chunk is
//     checked against it and read again where its rows went if the content shifted meanwhile.
//     Without one, a full buffer's first rows are read again to see a shift. A read of a full
//     buffer that never settles sends nothing; the next scrape tries again. With no marker to
//     measure the shift meanwhile (or the buffer filled since the last scrape before any marker
//     was placed), the rows above the window are a skip, painted by the next read that settles.
//   - Until the host got any content, a scrape catches up the rows above the window too
//     (output before the first scrape, or before a reset by a resize right after the spawn),
//     after a skip notice if the window already reached the bottom of the buffer.
//   - Alternate buffer (buffer height == window height): CSI ? 1049 h/l on the switch, rows are
//     repainted in place, no scrollback.
//   - Per row only the changed column range is emitted; trailing blanks become EL.
//   - 16 colors: console attributes map to SGR 30-37/90-97 and 40-47/100-107; foreground 7
//     and background 0 are the defaults (SGR 39/49), reverse and underscore map to SGR 7 and 4.
//   - Wide characters: LEADING/TRAILING flags, the same code unit twice in a row, and
//     surrogate pairs in two cells are emitted once.
//   - The update is wrapped in CSI ? 2026 h/l (synchronized output).
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace kt::pty::agent {

// CHAR_INFO attribute bits (wincon.h), mirrored so this builds without <windows.h>.
inline constexpr uint16_t kAttrDefault = 0x0007;
inline constexpr uint16_t kAttrLeading = 0x0100;
inline constexpr uint16_t kAttrTrailing = 0x0200;
inline constexpr uint16_t kAttrReverse = 0x4000;
inline constexpr uint16_t kAttrUnderscore = 0x8000;

struct ConCell {
    char16_t ch = u' ';
    uint16_t attr = kAttrDefault;
    friend bool operator==(const ConCell&, const ConCell&) = default;
};

struct ConInfo {
    int16_t buf_w = 0, buf_h = 0;
    int16_t win_left = 0, win_top = 0, win_w = 0, win_h = 0;
    int16_t cur_x = 0, cur_y = 0;
    bool cur_visible = true;
    friend bool operator==(const ConInfo&, const ConInfo&) = default;
};

class IConsole {
public:
    virtual ~IConsole() = default;
    // The active screen buffer's geometry and cursor.
    virtual bool info(ConInfo& out) = 0;
    // Buffer rows [top, top + rows), columns [left, left + cols); out.size() == rows * cols.
    virtual bool read(int16_t top, int16_t rows, int16_t left, int16_t cols, std::span<ConCell> out) = 0;
    virtual std::u16string title() = 0;
    // Writes cells to buffer row `row` from column `left` (the sync marker).
    virtual bool write(int16_t row, int16_t left, std::span<const ConCell> cells) = 0;
};

// The sync marker's width in cells.
inline constexpr int kMarkerCells = 12;

class Scraper {
public:
    // Bytes the host gets once, before the first scrape (input mode requests).
    static std::string start();

    // Reads the console and returns the VT update against the host model; empty when nothing changed.
    std::string scrape(IConsole&);

    // Cheap check of the geometry, the cursor and the rows around it: true when scrape() is due.
    bool probe(IConsole&);

    // The next scrape repaints every row of the window (after a resize). Rows that left the
    // window meanwhile are still caught up; a changed size resets the host screen anyway.
    void resync() { repaint_ = true; }

    bool alternate() const { return alt_; }
    uint64_t scrape_count() const { return scrapes_; }
    uint64_t change_count() const { return changes_; }
    // Times output was lost (the sync marker left the buffer).
    uint64_t skip_count() const { return skips_; }
    // Scrapes that sent nothing: the content of the full buffer shifted under every read.
    // (A skip found by one of them is painted by the next scrape whose read settles.)
    uint64_t unsettled_count() const { return unsettled_; }

private:
    void reset_model(std::string& o, int w, int h, int32_t top);
    void emit_row(std::string& o, int y, const ConCell* now);
    void emit_text(std::string& o, const ConCell* row, int from, int to);
    void set_sgr(std::string& o, uint16_t attr);
    void cup(std::string& o, int y, int x);
    // Where `cells` (last seen at `row`) is now, at or above `limit`: its row, -1 when it is gone.
    static int32_t find_marker(IConsole&, const std::vector<ConCell>& cells, int32_t row, int32_t limit);
    // Where a new marker goes: a margin (an eighth of the rows above the window) above it.
    static int32_t marker_row_for(const ConInfo&);
    bool write_pending(IConsole&, int32_t row);
    // Reads rows [top, top + rows) into scratch_ as they were when `ref` was at `ref_row`: each
    // chunk where its rows are now, checked against a marker that did not move meanwhile.
    // `drift` gets how far the content shifted since.
    bool read_tracked(IConsole&, int32_t top, int rows, int16_t left, int w, const std::vector<ConCell>& ref,
                      int32_t ref_row, int32_t& drift);
    // Rows row-1..row+1 (but the marker's cells) are as this read found them: nothing shifted.
    // Content that repeats with the shift's period hides a shift.
    bool rows_as_read(IConsole&, int32_t row, int32_t from, int16_t left, int w);
    bool pending_moved_with(IConsole&, int32_t prow, int32_t drift, const std::vector<ConCell>& ref, int32_t ref_row);
    // The row (from column 0) starts with the pending marker.
    bool overwritten(const ConCell* row) const;
    void drop_markers();

    int w_ = 0, h_ = 0;
    int32_t top_ = 0;
    bool valid_ = false;
    bool alt_ = false;
    bool need_full_ = false;
    bool repaint_ = false;
    bool fresh_ = true;   // the host got blanks only so far
    bool skip_due_ = false;   // a skip was found but not painted: the next scrape paints it
    std::vector<ConCell> model_;
    std::vector<ConCell> scratch_;
    std::vector<ConCell> check_;   // the first rows read again, to see a shift without a marker
    uint16_t sgr_ = kAttrDefault;
    int host_y_ = -1, host_x_ = -1;
    bool host_visible_ = true;
    std::u16string title_;
    ConInfo last_{};
    std::vector<ConCell> marker_;    // the marker shifts are measured with
    int32_t marker_row_ = -1;        // its row at the last read, -1 = none
    std::vector<ConCell> pending_;   // written, not yet found by a read
    int32_t pending_from_ = -1;      // the row it was written to
    bool pending_sure_ = false;      // and it is there: nothing shifted while it was written
    uint32_t marker_n_ = 0;
    uint64_t scrapes_ = 0, changes_ = 0, skips_ = 0, unsettled_ = 0;
};

}  // namespace kt::pty::agent
