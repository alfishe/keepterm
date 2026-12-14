// Shaped runs of terminal rows, shared by every terminal shaper of one font set.
//
// Shaping a run (HarfBuzz, or the cmap fast path) gives cell-relative glyphs that depend on the
// font set alone (its faces, size and features), not on the pane: one cache per FontSet serves
// all the panes drawn with it, and a line seen in several panes is shaped once. It is bounded by
// the bytes its entries hold, not by their count: agents' TUIs redraw timers and spinners, so
// nearly every row is new, and a cache per pane of 8,192 runs filled to tens of MiB in each of
// dozens of panes. The key text is kept once (the recency list points at the map's keys).
//
// UI thread only, like the shapers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <string>
#include <unordered_map>
#include <vector>

#include "text/font.h"

namespace kt::text {

// A glyph of a shaped run: cell-relative, before the atlas lookup.
struct ShapedGlyph {
    uint32_t glyph;      // glyph id, or code point for procedural / tofu
    uint16_t col;        // cell offset in the run
    uint8_t span;
    uint8_t kind;        // 0 font glyph, 1 procedural, 2 tofu
    uint16_t scale_q;    // horizontal scale-down in 1/4096 when wider than the span (0 = none)
    int16_t x_off, y_off;   // px from the cell origin on the baseline (y up): padding + HarfBuzz offsets
};

struct RunKey {
    FaceId face;
    Style style;
    // The cells: a plain one (a single code point, width 1) as its code point, a blank of width 1
    // as a space, any other (spacers too) as U+0000, its width, its length and its code points.
    std::u32string text;
    bool operator==(const RunKey&) const = default;
};

struct RunKeyHash {
    size_t operator()(const RunKey&) const noexcept;
};

class RunCache {
public:
    // About a thousand runs of a 100-column row: the panes rebuild only the rows that changed,
    // and a TUI's redraws repeat a few lines (spinners, timers).
    static constexpr std::size_t kDefaultBudget = 2u << 20;

    explicit RunCache(std::size_t budget = kDefaultBudget) : budget_(budget) {}
    RunCache(const RunCache&) = delete;
    RunCache& operator=(const RunCache&) = delete;

    // The glyphs of a run seen before (now the most recent), or null.
    const std::vector<ShapedGlyph>* find(const RunKey&);
    // Adds a run; the least recent ones go while the cache is over its budget (never the one
    // just added). The reference is valid until the next insert or clear.
    const std::vector<ShapedGlyph>& insert(RunKey, std::vector<ShapedGlyph>);
    void clear();

    std::size_t size() const { return map_.size(); }
    std::size_t bytes() const { return bytes_; }   // the heap the entries hold, estimated
    std::size_t budget() const { return budget_; }
    void set_budget(std::size_t);   // evicts down to it

private:
    struct Entry {
        std::vector<ShapedGlyph> glyphs;
        std::list<const RunKey*>::iterator lru;
        std::size_t bytes = 0;
    };
    static std::size_t entry_bytes(const RunKey&, const std::vector<ShapedGlyph>&);
    void evict(const RunKey* keep);

    std::size_t budget_;
    std::size_t bytes_ = 0;
    std::unordered_map<RunKey, Entry, RunKeyHash> map_;
    std::list<const RunKey*> lru_;   // most recent first; points at the keys of map_ (stable)
};

}  // namespace kt::text
