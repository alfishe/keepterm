// The terminal font size of panes by project, for a main window. Core code, header only.
//
// A window draws every pane at font.size plus the font_delta of the pane's project (scratch,
// the quick terminal), so each project keeps its own zoom and the panes of other projects keep
// their grid while one project zooms. FontSizes keeps the extra font sets those sizes need: one
// reference per size in use, made on first use and released when no pane uses the size any more.
#pragma once

#include <algorithm>
#include <functional>
#include <map>

namespace kt::app {

// The size after Increase (+1) / Decrease (-1) / Reset (0) Font Size: a point up or down from
// `now` within [lo, hi]; Reset goes back to `base` (font.size).
inline float next_font_pt(float base, float now, int step, float lo, float hi) {
    if (step == 0) return base;
    return std::clamp(now + static_cast<float>(step), lo, hi);
}

// A project's size: `base` plus its delta, within [lo, hi].
inline float font_pt_of(float base, double delta, float lo, float hi) {
    return std::clamp(base + static_cast<float>(delta), lo, hi);
}

// Set: the font set type (text::FontSet); Key: the pane key. The base set (at font.size) is
// the caller's; only the other sizes are kept here.
template <class Set, class Key>
class FontSizes {
public:
    using Make = std::function<Set*(float pt)>;      // nullptr: cannot be made (the base is used)
    using Release = std::function<void(Set*)>;

    FontSizes(Make make, Release release) : make_(std::move(make)), release_(std::move(release)) {}
    ~FontSizes() { clear(); }
    FontSizes(const FontSizes&) = delete;
    FontSizes& operator=(const FontSizes&) = delete;

    // The set for `pt`: `base` at `base_pt`, else the kept one, made on first use.
    Set& set_of(float pt, float base_pt, Set& base) {
        if (pt == base_pt) return base;
        if (auto it = sets_.find(pt); it != sets_.end()) return *it->second;
        Set* s = make_ ? make_(pt) : nullptr;
        if (!s) return base;
        sets_.emplace(pt, s);
        return *s;
    }

    // Pane `k` should draw at `pt`: true when that is new for it (the caller hands the pane the
    // set), false when it has it already. `force`: true whatever it had (the sets were rebuilt).
    bool assign(const Key& k, float pt, bool force = false) {
        auto [it, added] = panes_.try_emplace(k, pt);
        if (!added && !force && it->second == pt) return false;
        it->second = pt;
        return true;
    }

    // Forgets panes that are gone, then releases the sets no pane uses.
    void prune(const std::function<bool(const Key&)>& exists) {
        for (auto it = panes_.begin(); it != panes_.end();) it = exists(it->first) ? std::next(it) : panes_.erase(it);
        for (auto it = sets_.begin(); it != sets_.end();) {
            const float pt = it->first;
            if (std::any_of(panes_.begin(), panes_.end(), [pt](const auto& e) { return e.second == pt; })) {
                ++it;
            } else {
                if (release_) release_(it->second);
                it = sets_.erase(it);
            }
        }
    }

    // Releases every kept set and forgets the panes (a new scale or family: all are rebuilt).
    void clear() {
        for (auto& [pt, s] : sets_)
            if (release_) release_(s);
        sets_.clear();
        panes_.clear();
    }

    std::size_t sets() const { return sets_.size(); }
    std::size_t panes() const { return panes_.size(); }

private:
    Make make_;
    Release release_;
    std::map<float, Set*> sets_;
    std::map<Key, float> panes_;
};

}  // namespace kt::app
