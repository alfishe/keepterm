#include "vt/scrollback.h"

#include <algorithm>
#include <utility>

namespace kt::vt {

std::size_t Scrollback::page_cells() const {
    // A page is at most 1/256 of the budget, so the partly evicted oldest page and the partly
    // filled newest one cost at most a sixteenth of it, and at most 8 cells per row of the line
    // limit, so a short scrollback does not hold 64 KiB for a few rows.
    std::size_t cells = std::min<std::size_t>(kMaxPageCells, std::size_t{limit_} * 8);
    if (max_bytes_ != kNoByteLimit) cells = std::min(cells, max_bytes_ / 256 / sizeof(Cell));
    return cells < 16 ? 0 : cells;
}

void Scrollback::store(Slot& s, std::span<const Cell> cells) {
    const std::size_t n = cells.size();
    s.n = static_cast<uint32_t>(n);
    s.own.reset();
    s.cells = nullptr;
    if (n == 0) return;
    // Rows up to an eighth of a page are packed: the room a row that does not fit leaves behind
    // is under an eighth of a page. Only they are in pages, so the pages hold them in order.
    const std::size_t per_page = page_cells();
    if (per_page == 0 || n > per_page / 8) {
        s.own = std::make_unique_for_overwrite<Cell[]>(n);
        s.cells = s.own.get();
        cap_bytes_ += n * sizeof(Cell);
    } else {
        if (pages_.empty() || pages_.back().cap != per_page || pages_.back().cap - pages_.back().used < n) {
            Page fresh;
            fresh.cap = static_cast<uint32_t>(per_page);
            fresh.cells = std::make_unique_for_overwrite<Cell[]>(per_page);
            cap_bytes_ += per_page * sizeof(Cell);
            pages_.push_back(std::move(fresh));
        }
        Page& p = pages_.back();
        s.cells = p.cells.get() + p.used;
        p.used += static_cast<uint32_t>(n);
        ++p.rows;
    }
    std::copy(cells.begin(), cells.end(), s.cells);
}

void Scrollback::release(Slot& s, bool front) {
    if (s.own) {
        cap_bytes_ -= std::size_t{s.n} * sizeof(Cell);
    } else if (s.n > 0) {
        Page& p = front ? pages_.front() : pages_.back();
        if (!front) p.used -= s.n;   // the newest packed row's cells are the last handed out
        if (--p.rows == 0) {
            cap_bytes_ -= std::size_t{p.cap} * sizeof(Cell);
            if (front) pages_.pop_front();
            else pages_.pop_back();
        }
    }
    s = Slot{};
}

void Scrollback::relayout(std::size_t cap) {
    std::vector<Slot> slots;
    slots.reserve(std::max(cap, count_));
    for (std::size_t i = 0; i < count_; ++i) slots.push_back(std::move(slot(i)));
    slots.resize(std::max(cap, count_));
    ring_ = std::move(slots);
    head_ = 0;
}

void Scrollback::repack() {
    std::deque<Page> old;
    old.swap(pages_);
    cap_bytes_ = 0;
    for (std::size_t i = 0; i < count_; ++i) {
        Slot& s = slot(i);
        std::unique_ptr<Cell[]> keep = std::move(s.own);   // the cells stay valid while copied
        store(s, std::span<const Cell>(s.cells, s.n));
    }
}

void Scrollback::evict_oldest() {
    Slot& s = ring_[head_];
    cell_bytes_ -= std::size_t{s.n} * sizeof(Cell);
    release(s, true);
    head_ = (head_ + 1) % ring_.size();
    --count_;
}

void Scrollback::enforce_bytes() {
    while (count_ > 1 && bytes() > max_bytes_) evict_oldest();
}

void Scrollback::push(std::span<const Cell> cells, uint16_t flags) {
    if (limit_ == 0) {
        count_pushed();
        return;
    }
    // Trim trailing blanks in the default style.
    std::size_t n = cells.size();
    while (n > 0 && cells[n - 1].is_blank() && cells[n - 1].style == 0 && cells[n - 1].link == 0) --n;

    if (count_ == ring_.size()) {
        // Full ring: double it (O(1) amortized) up to max_slots(), else the oldest row goes and
        // its slot takes the new row.
        const std::size_t cap = std::min(max_slots(), std::max<std::size_t>(16, ring_.size() * 2));
        if (cap > ring_.size()) {
            relayout(cap);
        } else {
            evict_oldest();
        }
    }
    Slot& s = ring_[(head_ + count_) % ring_.size()];
    store(s, cells.first(n));
    s.flags = flags;
    cell_bytes_ += n * sizeof(Cell);
    ++count_;
    count_pushed();
    if (max_bytes_ != kNoByteLimit) enforce_bytes();
}

bool Scrollback::pop_newest(Line& out) {
    if (count_ == 0) return false;
    Slot& s = slot(count_ - 1);
    out.cells.assign(s.cells, s.cells + s.n);
    out.flags = s.flags;
    cell_bytes_ -= std::size_t{s.n} * sizeof(Cell);
    release(s, false);
    --count_;
    --pushed_;
    return true;
}

void Scrollback::clear() {
    // Absolute line numbers keep counting: the cleared lines are gone, not renumbered.
    ring_.clear();
    ring_.shrink_to_fit();
    std::deque<Page>().swap(pages_);
    head_ = 0;
    count_ = 0;
    cell_bytes_ = 0;
    cap_bytes_ = 0;
}

std::size_t Scrollback::max_slots() const {
    // The slots take at most a quarter of the byte budget; rows of blanks cost a slot each.
    const std::size_t by_bytes = max_bytes_ == kNoByteLimit ? SIZE_MAX : std::max<std::size_t>(1, max_bytes_ / (4 * sizeof(Line)));
    return std::min<std::size_t>(limit_, by_bytes);
}

void Scrollback::shrink_to_limits() {
    const std::size_t slots = max_slots();
    while (count_ > slots) evict_oldest();
    relayout(std::min(ring_.size(), slots));
    if (max_bytes_ != kNoByteLimit) enforce_bytes();
    // The page size follows the budget: the rows go into pages of the new size.
    repack();
}

void Scrollback::set_limit(uint32_t limit) {
    limit_ = limit;
    shrink_to_limits();
}

void Scrollback::set_max_bytes(std::size_t max_bytes) {
    max_bytes_ = max_bytes;
    shrink_to_limits();
}

}  // namespace kt::vt
