#include "vt/scrollback.h"

#include <zstd.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>
#include <vector>

namespace kt::vt {

namespace {

// zstd contexts and scratch, per thread: a terminal is used by one thread at a time (its lock),
// and the GUI has dozens of terminals but a few threads.
struct Codec {
    ZSTD_CCtx* c = nullptr;
    ZSTD_DCtx* d = nullptr;
    std::vector<uint8_t> planes, out;
    ~Codec() {
        ZSTD_freeCCtx(c);
        ZSTD_freeDCtx(d);
    }
};

Codec& codec() {
    thread_local Codec k;
    return k;
}

constexpr std::size_t kPlanes = sizeof(Cell);
constexpr int kLevel = 1;

void to_planes(const Cell* cells, std::size_t n, uint8_t* out) {
    const auto* b = reinterpret_cast<const uint8_t*>(cells);
    for (std::size_t j = 0; j < kPlanes; ++j) {
        uint8_t* o = out + j * n;
        for (std::size_t k = 0; k < n; ++k) o[k] = b[k * kPlanes + j];
    }
}

void from_planes(const uint8_t* in, std::size_t n, Cell* cells) {
    auto* b = reinterpret_cast<uint8_t*>(cells);
    for (std::size_t j = 0; j < kPlanes; ++j) {
        const uint8_t* i = in + j * n;
        for (std::size_t k = 0; k < n; ++k) b[k * kPlanes + j] = i[k];
    }
}

// Decodes `n` cells; false if the data is not what freeze() wrote (a bug: the caller blanks).
bool decode(const uint8_t* z, std::size_t zsize, std::size_t n, Cell* out) {
    Codec& k = codec();
    if (!k.d) k.d = ZSTD_createDCtx();
    k.planes.resize(n * kPlanes);
    const std::size_t r = k.d ? ZSTD_decompressDCtx(k.d, k.planes.data(), k.planes.size(), z, zsize) : 0;
    if (!k.d || ZSTD_isError(r) || r != n * kPlanes) return false;
    from_planes(k.planes.data(), n, out);
    return true;
}

}  // namespace

static_assert(sizeof(Cell) == 8, "the byte planes assume 8-byte cells");

Scrollback::~Scrollback() = default;

std::size_t Scrollback::page_cells() const {
    // A page is at most 1/256 of the budget, so the partly evicted oldest page and the partly
    // filled newest one cost at most a sixteenth of it, and at most 8 cells per row of the line
    // limit, so a short scrollback does not hold 64 KiB for a few rows.
    std::size_t cells = std::min<std::size_t>(kMaxPageCells, std::size_t{limit_} * 8);
    if (max_bytes_ != kNoByteLimit) cells = std::min(cells, max_bytes_ / 256 / sizeof(Cell));
    return cells < 16 ? 0 : cells;
}

std::size_t Scrollback::frozen_pages() const {
    return static_cast<std::size_t>(std::count_if(pages_.begin(), pages_.end(), [](const Page& p) { return p.frozen(); }));
}

const Cell* Scrollback::cells_of(const Slot& s) const {
    if (s.own) return s.own.get();
    if (s.n == 0) return nullptr;
    const std::size_t i = page_index(s);
    const Page& p = pages_[i];
    return (p.frozen() ? decoded(i) : p.cells.get()) + s.off;
}

const Cell* Scrollback::decoded(std::size_t index) const {
    const uint64_t serial = first_page_ + index;
    const Page& p = pages_[index];
    ++reads_;
    Decoded* d = nullptr;
    for (Decoded& x : decoded_) {
        if (x.serial == serial) {
            x.used = reads_;
            return x.cells.get();
        }
        if (!d || x.used < d->used) d = &x;   // the least recently used (an empty one has 0)
    }
    if (d->cap != p.cap) {
        decoded_bytes_ -= std::size_t{d->cap} * sizeof(Cell);
        d->cells = std::make_unique_for_overwrite<Cell[]>(p.cap);
        d->cap = p.cap;
        decoded_bytes_ += std::size_t{d->cap} * sizeof(Cell);
    }
    if (!decode(p.z.get(), p.zsize, p.used, d->cells.get())) std::fill_n(d->cells.get(), p.used, Cell{});
    d->serial = serial;
    d->used = reads_;
    return d->cells.get();
}

void Scrollback::drop_decoded() const {
    if (decoded_bytes_ == 0) return;
    for (Decoded& x : decoded_) x = Decoded{};
    decoded_bytes_ = 0;
}

void Scrollback::freeze(Page& p) {
    if (p.frozen() || p.keep || p.used == 0) return;
    if (p.cap < kMinFrozenCells) {
        p.keep = true;
        return;
    }
    Codec& k = codec();
    if (!k.c) k.c = ZSTD_createCCtx();
    if (!k.c) return;
    const std::size_t n = p.used;
    k.planes.resize(n * kPlanes);
    to_planes(p.cells.get(), n, k.planes.data());
    k.out.resize(ZSTD_compressBound(k.planes.size()));
    const std::size_t z = ZSTD_compressCCtx(k.c, k.out.data(), k.out.size(), k.planes.data(), k.planes.size(), kLevel);
    // Worth it only when the page gets an eighth smaller (the heap of a page is its capacity).
    if (ZSTD_isError(z) || z > std::size_t{p.cap} * sizeof(Cell) / 8 * 7) {
        p.keep = true;
        return;
    }
    cap_bytes_ -= p.cost();
    p.z = std::make_unique_for_overwrite<uint8_t[]>(z);
    std::memcpy(p.z.get(), k.out.data(), z);
    p.zsize = static_cast<uint32_t>(z);
    p.cells.reset();
    cap_bytes_ += p.cost();
}

void Scrollback::thaw(Page& p) {
    if (!p.frozen()) return;
    cap_bytes_ -= p.cost();
    p.cells = std::make_unique_for_overwrite<Cell[]>(p.cap);
    if (!decode(p.z.get(), p.zsize, p.used, p.cells.get())) std::fill_n(p.cells.get(), p.used, Cell{});
    p.z.reset();
    p.zsize = 0;
    cap_bytes_ += p.cost();
}

std::size_t Scrollback::freeze_cold() {
    drop_spare();   // a quiet spell: the memory goes back
    if (!compress_ || pages_.size() <= kHotPages) return 0;
    drop_decoded();
    std::size_t n = 0;
    for (std::size_t i = 0; i + kHotPages < pages_.size(); ++i) {
        Page& p = pages_[i];
        if (p.frozen() || p.keep) continue;
        freeze(p);
        if (p.frozen()) ++n;
    }
    return n;
}

void Scrollback::store(Slot& s, std::span<const Cell> cells) {
    const std::size_t n = cells.size();
    s.n = static_cast<uint32_t>(n);
    s.own.reset();
    s.off = 0;
    s.page = 0;
    if (n == 0) return;
    // Rows up to an eighth of a page are packed: the room a row that does not fit leaves behind
    // is under an eighth of a page. Only they are in pages, so the pages hold them in order.
    const std::size_t per_page = page_cells();
    if (per_page == 0 || n > per_page / 8) {
        s.own = std::make_unique_for_overwrite<Cell[]>(n);
        std::copy(cells.begin(), cells.end(), s.own.get());
        cap_bytes_ += n * sizeof(Cell);
        return;
    }
    if (pages_.empty() || pages_.back().cap != per_page || pages_.back().cap - pages_.back().used < n) {
        Page fresh;
        fresh.cap = static_cast<uint32_t>(per_page);
        if (spare_ && spare_cap_ == per_page) {
            fresh.cells = std::move(spare_);
            spare_cap_ = 0;
        } else {
            fresh.cells = std::make_unique_for_overwrite<Cell[]>(per_page);
        }
        cap_bytes_ += per_page * sizeof(Cell);
        pages_.push_back(std::move(fresh));
    }
    Page& p = pages_.back();   // never frozen: the newest pages are thawed when they become so
    s.page = static_cast<uint32_t>(first_page_ + pages_.size() - 1);
    s.off = p.used;
    std::copy(cells.begin(), cells.end(), p.cells.get() + p.used);
    p.used += static_cast<uint32_t>(n);
    ++p.rows;
}

void Scrollback::release(Slot& s, bool front) {
    if (s.own) {
        cap_bytes_ -= std::size_t{s.n} * sizeof(Cell);
    } else if (s.n > 0) {
        Page& p = front ? pages_.front() : pages_.back();
        if (!front) p.used -= s.n;   // the newest packed row's cells are the last handed out
        if (--p.rows == 0) {
            cap_bytes_ -= p.cost();
            if (!p.frozen() && p.cap == page_cells()) {
                spare_ = std::move(p.cells);
                spare_cap_ = p.cap;
            }
            if (front) {
                pages_.pop_front();
                ++first_page_;
            } else {
                pages_.pop_back();
                // The page before becomes one of the two newest: writes may go to it again, so
                // it is thawed, and tried again when it is frozen next.
                if (pages_.size() >= kHotPages) {
                    thaw(pages_[pages_.size() - kHotPages]);
                    pages_[pages_.size() - kHotPages].keep = false;
                }
            }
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
    // The rows' cells, copied out page by page (a frozen page decoded once), then stored again.
    std::vector<std::vector<Cell>> rows(count_);
    for (std::size_t i = 0; i < count_; ++i) {
        const Slot& s = slot(i);
        const Cell* c = cells_of(s);
        rows[i].assign(c, c + s.n);
    }
    drop_decoded();
    first_page_ += pages_.size();
    std::deque<Page>().swap(pages_);
    drop_spare();
    cap_bytes_ = 0;
    for (std::size_t i = 0; i < count_; ++i) {
        Slot& s = slot(i);
        const uint16_t f = s.flags;
        store(s, rows[i]);
        s.flags = f;
        std::vector<Cell>().swap(rows[i]);
    }
}

void Scrollback::rewrite_cells(const std::function<void(std::span<Cell>)>& f) {
    drop_decoded();
    // The rows of a page are one run: a frozen page is thawed at its first row and frozen again
    // at the first row past it (the newest packed row is in the newest page, never frozen).
    std::size_t open = SIZE_MAX;   // index of the page thawed for its rows
    for (std::size_t i = 0; i < count_; ++i) {
        Slot& s = slot(i);
        if (s.own) {
            f(std::span<Cell>(s.own.get(), s.n));
            continue;
        }
        if (s.n == 0) continue;
        const std::size_t pi = page_index(s);
        if (pi != open) {
            if (open != SIZE_MAX) freeze(pages_[open]);
            open = SIZE_MAX;
            if (pages_[pi].frozen()) {
                thaw(pages_[pi]);
                open = pi;
            }
        }
        f(std::span<Cell>(pages_[pi].cells.get() + s.off, s.n));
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
    drop_decoded();
    if (limit_ == 0) {
        count_pushed();
        return;
    }
    // Trim trailing blanks in the default style.
    std::size_t n = cells.size();
    while (n > 0) {
        const Cell& c = cells[n - 1];
        // A cleared cell is all zeros (Cell::blank(0)): one compare; anything else the full test.
        if (std::bit_cast<uint64_t>(c) == 0 || (c.is_blank() && c.style == 0 && c.link == 0)) --n;
        else break;
    }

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
    drop_decoded();
    if (count_ == 0) return false;
    Slot& s = slot(count_ - 1);
    const Cell* c = cells_of(s);   // the newest pages are never frozen
    out.cells.assign(c, c + s.n);
    out.flags = s.flags;
    cell_bytes_ -= std::size_t{s.n} * sizeof(Cell);
    release(s, false);
    --count_;
    --pushed_;
    return true;
}

void Scrollback::clear() {
    // Absolute line numbers keep counting: the cleared lines are gone, not renumbered.
    drop_decoded();
    ring_.clear();
    ring_.shrink_to_fit();
    first_page_ += pages_.size();
    std::deque<Page>().swap(pages_);
    drop_spare();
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
    drop_decoded();
    const std::size_t slots = max_slots();
    while (count_ > slots) evict_oldest();
    relayout(std::min(ring_.size(), slots));
    if (max_bytes_ != kNoByteLimit) enforce_bytes();
    // The page size follows the budget: the rows go into pages of the new size (hot until the
    // next freeze_cold).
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
