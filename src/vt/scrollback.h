// Scrollback storage, first version.
//
// A ring of physical rows with two limits: a line count and a byte budget. Each row keeps its
// cells (trailing default-style blanks trimmed) and its row flags. The oldest rows go first
// when either limit is reached, so a stream of any length and any line width keeps the memory
// of a session bounded. The ring grows by doubling, so a push is O(1) amortized.
//
// The cells of rows up to an eighth of a page are packed one after another into pages, and a page
// is freed when its last row goes; a longer row has a block of its own size. Rows go in at the
// end and out at either end (eviction at the front, pop_newest at the back), so the packed rows
// of a page are always one run and the heap holds a few large blocks instead of a block per row:
// a flood that keeps replacing rows of every length left the session host with twice its live
// heap in fragments (one std::vector per row did).
//
// The byte budget counts the rows' content: their cells (8 bytes each, trailing blanks trimmed)
// plus sizeof(Line) per row. It depends on the rows alone, not on the history of the storage, so
// a mirror fed from a snapshot evicts exactly the rows its host evicts. The heap the rows hold
// (heap_bytes: pages and long rows' blocks plus the ring slots) stays within 1.5 times the
// budget: a page has budget / 256 bytes at most (64 KiB), packing wastes less than an eighth (a
// row that does not fit opens a new page), and the slots take at most a quarter of the budget. A budget too small
// for one row still keeps the newest row.
//
// Cold pages can be compressed. freeze_cold() ("when the output is quiet": the session host and
// the GUI call it after 2 s without output) keeps the cells of every page but the two newest as
// byte planes (byte 0 of every cell, then byte 1, ...) compressed with zstd at level 1: rows of
// text are mostly ASCII in a few styles, so each plane is long runs, and real agent scrollback
// took 13 times less (98.8 MiB of pages in 7.3 MiB). Not while the output flows: a flood would
// compress pages it evicts a moment later (feeding a flood took twice as long). A page that does
// not get at least an eighth smaller stays as it is. Rows point at their page and offset, not at
// the cells; line() of a row in a frozen page decodes the page into a small cache of decoded
// pages, which any change of the scrollback drops. Writes go to the newest page only, which is
// never frozen (pop_newest thaws the page that becomes one of the two newest again). The budget
// counts the rows' cells as they are (above), so compression changes no eviction, only the heap.
//
// TODO: logical lines with page-local style/link lists (sealed pages shared with readers). Until
// then the cells here hold global StyleTable/LinkTable/GraphemePool indices, so the table
// collection pass has to visit them too (Terminal::collect_tables, through rewrite_cells).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "vt/cell.h"

namespace kt::vt {

class Scrollback {
public:
    static constexpr std::size_t kNoByteLimit = SIZE_MAX;
    static constexpr std::size_t kMaxPageCells = 8192;   // 64 KiB
    explicit Scrollback(uint32_t limit, std::size_t max_bytes = kNoByteLimit, bool compress = true)
        : limit_(limit), max_bytes_(max_bytes), compress_(compress) {}
    Scrollback(Scrollback&&) noexcept = default;
    Scrollback& operator=(Scrollback&&) noexcept = default;
    ~Scrollback();

    // A row taken out (pop_newest), owning its cells. sizeof(Line) is also what each row costs
    // in the byte budget.
    struct Line {
        std::vector<Cell> cells;
        uint16_t flags = 0;
    };
    // A row in place: valid until the next change of the scrollback, and while rows of no more
    // than kDecodedPages - 1 other frozen pages are read.
    struct LineView {
        std::span<const Cell> cells;
        uint16_t flags = 0;
    };

    // Appends a row. Evicts the oldest row when the limit is reached.
    void push(std::span<const Cell> cells, uint16_t flags);
    // Removes and returns the newest row (resize pulls rows back onto the screen).
    bool pop_newest(Line& out);
    void clear();
    void set_limit(uint32_t limit);
    void set_max_bytes(std::size_t max_bytes);

    std::size_t size() const { return count_; }
    uint32_t limit() const { return limit_; }
    std::size_t max_bytes() const { return max_bytes_; }
    // The rows' content (cells plus one Line each), the figure the budget limits.
    std::size_t bytes() const { return cell_bytes_ + count_ * sizeof(Line); }
    // Heap held by the rows: the pages (frozen ones compressed) and the long rows' blocks, the
    // ring slots and the decoded pages.
    std::size_t heap_bytes() const {
        return cap_bytes_ + std::size_t{spare_cap_} * sizeof(Cell) + ring_.capacity() * sizeof(Slot) + decoded_bytes_;
    }
    // Pages and how many of them are frozen (tests, figures).
    std::size_t pages() const { return pages_.size(); }
    std::size_t frozen_pages() const;
    // Cells held, what a pass over every cell visits.
    std::size_t cells() const { return cell_bytes_ / sizeof(Cell); }
    // i = 0 is the oldest row.
    LineView line(std::size_t i) const {
        const Slot& s = slot(i);
        return {std::span<const Cell>(cells_of(s), s.n), s.flags};
    }
    // Calls `f` with the cells of every row, oldest first, to rewrite them in place (the table
    // collection renumbers them). A frozen page is decoded for its rows and frozen again.
    void rewrite_cells(const std::function<void(std::span<Cell>)>& f);
    // Compresses every page but the two newest (header comment); returns how many it froze.
    std::size_t freeze_cold();

    // Absolute line number of the oldest row; never decreases.
    uint64_t first_abs_line() const { return pushed_ - count_; }
    // Absolute line number the next pushed row gets.
    uint64_t next_abs_line() const { return pushed_; }
    // Restore (KTSN): renumbers so that the next pushed row gets `n`. Ignored if n < size().
    void set_next_abs_line(uint64_t n) {
        if (n >= count_) pushed_ = n;
    }

private:
    struct Slot {
        std::unique_ptr<Cell[]> own;   // a long row's block
        uint32_t n = 0;
        uint32_t off = 0;    // packed: index of the first cell in the page
        uint32_t page = 0;   // packed: the page's serial number (low 32 bits)
        uint16_t flags = 0;
        bool packed() const { return n > 0 && !own; }
    };
    struct Page {
        std::unique_ptr<Cell[]> cells;   // null while frozen
        std::unique_ptr<uint8_t[]> z;    // frozen: the `used` cells, compressed (a frozen page never
        uint32_t zsize = 0;              // changes: pops take rows from the newest pages only)
        uint32_t cap = 0;
        uint32_t used = 0;   // cells handed out, from the start
        uint32_t rows = 0;   // live rows packed in it
        bool keep = false;   // compression did not pay: never frozen
        bool frozen() const { return !cells; }
        std::size_t cost() const { return frozen() ? zsize : std::size_t{cap} * sizeof(Cell); }
    };
    struct Decoded {
        uint64_t serial = UINT64_MAX;
        uint64_t used = 0;   // the read tick it was last used
        std::unique_ptr<Cell[]> cells;
        uint32_t cap = 0;
    };

    const Slot& slot(std::size_t i) const { return ring_[(head_ + i) % ring_.size()]; }
    Slot& slot(std::size_t i) { return ring_[(head_ + i) % ring_.size()]; }
    // Cells per packing page for the budget; 0 when the budget is too small to pack.
    std::size_t page_cells() const;
    // Stores the cells of slot `s` (n set): packed into the newest page (a new one when needed)
    // or in a block of their own.
    void store(Slot& s, std::span<const Cell> cells);
    // Frees slot `s`'s storage; its row is the oldest packed one (front) or the newest (back).
    void release(Slot& s, bool front);
    // The cells of a row; for a row in a frozen page, in the page's decoded copy.
    const Cell* cells_of(const Slot& s) const;
    std::size_t page_index(const Slot& s) const { return static_cast<uint32_t>(s.page - static_cast<uint32_t>(first_page_)); }
    const Cell* decoded(std::size_t index) const;
    // Compresses a full page (not one of the two newest); thaws one back into cells.
    void freeze(Page& p);
    void thaw(Page& p);
    void drop_decoded() const;
    void drop_spare() {
        spare_.reset();
        spare_cap_ = 0;
    }
    // Drops the oldest row.
    void evict_oldest();
    // Evicts while over the byte budget, keeping at least one row.
    void enforce_bytes();
    // Most slots the ring may have: the line limit, and a quarter of the byte budget.
    std::size_t max_slots() const;
    // After a limit change: evicts, shrinks the ring and repacks the rows for the new page size.
    void shrink_to_limits();
    // The ring in order (oldest first) with room for `cap` rows; head_ becomes 0.
    void relayout(std::size_t cap);
    // The rows copied into fresh pages, in order.
    void repack();

    // Saturates: a restored snapshot may carry any line number, and wrapping past 2^64 would put
    // the counter below size(). No real stream gets there.
    void count_pushed() {
        if (pushed_ != UINT64_MAX) ++pushed_;
    }

    static constexpr std::size_t kDecodedPages = 4;
    static constexpr std::size_t kHotPages = 2;          // the newest pages are never frozen
    static constexpr std::size_t kMinFrozenCells = 512;   // smaller pages are not worth it

    uint32_t limit_;
    std::size_t max_bytes_;
    bool compress_ = true;
    std::size_t cell_bytes_ = 0;   // cells of the live rows, in bytes
    std::size_t cap_bytes_ = 0;    // capacity of the pages, in bytes
    std::vector<Slot> ring_;
    std::deque<Page> pages_;   // oldest first; every page holds a live packed row
    // The cells of the last page that emptied, for the next new page: a full scrollback empties
    // its oldest page as often as it starts a new one, and allocating (the cells are zeroed:
    // Cell has member initializers) and freeing (the allocator returns the pages to the OS) each
    // time cost about a tenth of a host's CPU under a flood. Counted in heap_bytes(); dropped by
    // clear(), shrink_to_limits() and freeze_cold().
    std::unique_ptr<Cell[]> spare_;
    uint32_t spare_cap_ = 0;
    uint64_t first_page_ = 0;  // serial number of pages_.front()
    mutable std::array<Decoded, kDecodedPages> decoded_;
    mutable std::size_t decoded_bytes_ = 0;
    mutable uint64_t reads_ = 0;
    std::size_t head_ = 0;     // index of the oldest row in ring_
    std::size_t count_ = 0;
    uint64_t pushed_ = 0;      // rows ever pushed minus rows popped back
};

}  // namespace kt::vt
