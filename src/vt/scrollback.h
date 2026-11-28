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
// TODO: replace with logical lines in packed, append-only 64 KiB pages with
// page-local style/link lists, sealed immutable pages shared with readers (ScrollbackView) and
// LZ4 for cold pages. Until then the cells here hold global StyleTable/LinkTable/
// GraphemePool indices, so the table collection pass has to visit them too
// (Terminal::collect_tables).
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <vector>

#include "vt/cell.h"

namespace kt::vt {

class Scrollback {
public:
    static constexpr std::size_t kNoByteLimit = SIZE_MAX;
    static constexpr std::size_t kMaxPageCells = 8192;   // 64 KiB
    explicit Scrollback(uint32_t limit, std::size_t max_bytes = kNoByteLimit) : limit_(limit), max_bytes_(max_bytes) {}

    // A row taken out (pop_newest), owning its cells. sizeof(Line) is also what each row costs
    // in the byte budget.
    struct Line {
        std::vector<Cell> cells;
        uint16_t flags = 0;
    };
    // A row in place: valid until the next change of the scrollback.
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
    // Heap held by the rows: the pages and the long rows' blocks plus the ring slots.
    std::size_t heap_bytes() const { return cap_bytes_ + ring_.capacity() * sizeof(Slot); }
    // Cells held, what a pass over every cell visits.
    std::size_t cells() const { return cell_bytes_ / sizeof(Cell); }
    // i = 0 is the oldest row.
    LineView line(std::size_t i) const {
        const Slot& s = slot(i);
        return {std::span<const Cell>(s.cells, s.n), s.flags};
    }
    // The cells of row i to rewrite in place (the table collection renumbers them).
    std::span<Cell> cells_mut(std::size_t i) {
        const Slot& s = slot(i);
        return {s.cells, s.n};
    }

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
        Cell* cells = nullptr;   // in a page or in `own`; null for a row of no cells
        uint32_t n = 0;
        uint16_t flags = 0;
        std::unique_ptr<Cell[]> own;   // a long row's block
        bool packed() const { return n > 0 && !own; }
    };
    struct Page {
        std::unique_ptr<Cell[]> cells;
        uint32_t cap = 0;
        uint32_t used = 0;   // cells handed out, from the start
        uint32_t rows = 0;   // live rows packed in it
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

    uint32_t limit_;
    std::size_t max_bytes_;
    std::size_t cell_bytes_ = 0;   // cells of the live rows, in bytes
    std::size_t cap_bytes_ = 0;    // capacity of the pages, in bytes
    std::vector<Slot> ring_;
    std::deque<Page> pages_;   // oldest first; every page holds a live packed row
    std::size_t head_ = 0;     // index of the oldest row in ring_
    std::size_t count_ = 0;
    uint64_t pushed_ = 0;      // rows ever pushed minus rows popped back
};

}  // namespace kt::vt
