#include "vt/tables.h"

#include <functional>

namespace kt::vt {

namespace {
// Final avalanche: FlatIndex indexes by the low bits.
std::size_t finish(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return static_cast<std::size_t>(h);
}
}  // namespace

std::size_t StyleHash::operator()(const Style& s) const {
    uint64_t h = 0xcbf29ce484222325ull;
    const auto mix = [&h](uint64_t v) {
        h ^= v;
        h *= 0x100000001b3ull;
        h ^= h >> 29;
    };
    mix(s.fg.v);
    mix(s.bg.v);
    mix(s.underline_color.v);
    mix((uint64_t{s.attrs} << 8) | static_cast<uint64_t>(s.underline));
    return finish(h);
}

// ------------------------------------------------------------------------------------ styles

StyleTable::StyleTable() { clear(); }

std::size_t StyleTable::find(const Style& s) const {
    return index_.find(StyleHash{}(s), [&](uint16_t e) { return entries_[e] == s; });
}

void StyleTable::rebuild_index() {
    index_.rebuild(entries_.size(), [this](uint16_t e) { return StyleHash{}(entries_[e]); });
}

void StyleTable::clear() {
    entries_.assign(1, Style{});
    entries_.shrink_to_fit();
    rebuild_index();
    ++version_;
    snap_.reset();
}

uint16_t StyleTable::intern(const Style& s) {
    const std::size_t slot = find(s);
    if (const uint16_t e = index_.at(slot); e != index_.kEmpty) return e;
    if (entries_.size() >= kCapacity) {
        Style fallback = s;
        fallback.attrs = 0;
        fallback.underline = Underline::None;
        if (const uint16_t e = index_.at(find(fallback)); e != index_.kEmpty) return e;
        return 0;
    }
    const auto idx = static_cast<uint16_t>(entries_.size());
    entries_.push_back(s);
    index_.insert(slot, idx, entries_.size(), [this](uint16_t e) { return StyleHash{}(entries_[e]); });
    ++version_;
    snap_.reset();
    return idx;
}

std::vector<uint16_t> StyleTable::compact(const std::vector<bool>& used) {
    std::vector<uint16_t> remap(entries_.size(), 0);
    std::size_t n = 1;
    for (std::size_t i = 1; i < entries_.size() && i < used.size(); ++i) if (used[i]) ++n;
    std::vector<Style> kept;
    kept.reserve(n);
    kept.push_back(Style{});
    for (std::size_t i = 1; i < entries_.size(); ++i) {
        if (i < used.size() && used[i]) {
            remap[i] = static_cast<uint16_t>(kept.size());
            kept.push_back(entries_[i]);
        }
    }
    entries_ = std::move(kept);
    rebuild_index();
    ++version_;
    snap_.reset();
    return remap;
}

StyleTable::Snapshot StyleTable::snapshot() const {
    if (!snap_) snap_ = std::make_shared<const std::vector<Style>>(entries_);
    return snap_;
}

// ------------------------------------------------------------------------------------- links

namespace {
std::size_t link_hash(std::string_view id, std::string_view uri) {
    const std::size_t a = std::hash<std::string_view>{}(id);
    const std::size_t b = std::hash<std::string_view>{}(uri);
    return finish(static_cast<uint64_t>(a) * 0x9e3779b97f4a7c15ull ^ static_cast<uint64_t>(b));
}
}  // namespace

LinkTable::LinkTable() { clear(); }

std::size_t LinkTable::find(std::size_t h, std::string_view id, std::string_view uri) const {
    return index_.find(h, [&](uint16_t e) { return entries_[e].uri == uri && entries_[e].id == id; });
}

void LinkTable::rebuild_index() {
    index_.rebuild(entries_.size(), [this](uint16_t e) { return link_hash(entries_[e].id, entries_[e].uri); });
}

void LinkTable::clear() {
    entries_.assign(1, Link{});
    entries_.shrink_to_fit();
    rebuild_index();
    bytes_ = 0;
    snap_.reset();
}

uint16_t LinkTable::intern(std::string_view id, std::string_view uri) {
    // Entry 0 (empty URI) is "no link" and never matches: an empty URI returns here.
    if (uri.empty() || uri.size() > kMaxUri) return 0;
    const std::size_t slot = find(link_hash(id, uri), id, uri);
    if (const uint16_t e = index_.at(slot); e != index_.kEmpty) return e;
    if (full() || bytes_ + id.size() + uri.size() > kMaxBytes) return 0;
    const auto idx = static_cast<uint16_t>(entries_.size());
    entries_.push_back(Link{std::string(id), std::string(uri)});
    bytes_ += id.size() + uri.size();
    index_.insert(slot, idx, entries_.size(), [this](uint16_t e) { return link_hash(entries_[e].id, entries_[e].uri); });
    snap_.reset();
    return idx;
}

std::vector<uint16_t> LinkTable::compact(const std::vector<bool>& used) {
    std::vector<uint16_t> remap(entries_.size(), 0);
    std::size_t n = 1;
    for (std::size_t i = 1; i < entries_.size() && i < used.size(); ++i) if (used[i]) ++n;
    std::vector<Link> kept;
    kept.reserve(n);
    kept.push_back(Link{});
    bytes_ = 0;
    for (std::size_t i = 1; i < entries_.size(); ++i) {
        if (i < used.size() && used[i]) {
            bytes_ += entries_[i].id.size() + entries_[i].uri.size();
            remap[i] = static_cast<uint16_t>(kept.size());
            kept.push_back(std::move(entries_[i]));
        }
    }
    entries_ = std::move(kept);
    rebuild_index();
    snap_.reset();
    return remap;
}

LinkTable::Snapshot LinkTable::snapshot() const {
    if (!snap_) snap_ = std::make_shared<const std::vector<Link>>(entries_);
    return snap_;
}

// --------------------------------------------------------------------------------- graphemes

GraphemePool::GraphemePool() { clear(); }

std::size_t GraphemePool::find(std::size_t h, std::u32string_view cps) const {
    return index_.find(h, [&](uint32_t e) { return entries_[e] == cps; });
}

void GraphemePool::rebuild_index() {
    index_.rebuild(entries_.size(), [this](uint32_t e) { return finish(std::hash<std::u32string_view>{}(entries_[e])); });
}

void GraphemePool::clear() {
    entries_.assign(1, std::u32string{});
    entries_.shrink_to_fit();
    rebuild_index();
    snap_.reset();
}

uint32_t GraphemePool::intern(std::u32string_view cps) {
    if (cps.size() > kMaxCodePoints) cps = cps.substr(0, kMaxCodePoints);
    const std::size_t slot = find(finish(std::hash<std::u32string_view>{}(cps)), cps);
    if (const uint32_t e = index_.at(slot); e != index_.kEmpty) return e;
    if (entries_.size() >= kMaxEntries) return 0;
    const auto idx = static_cast<uint32_t>(entries_.size());
    entries_.emplace_back(cps);
    index_.insert(slot, idx, entries_.size(),
                  [this](uint32_t e) { return finish(std::hash<std::u32string_view>{}(entries_[e])); });
    snap_.reset();
    return idx;
}

std::vector<uint32_t> GraphemePool::compact(const std::vector<bool>& used) {
    std::vector<uint32_t> remap(entries_.size(), 0);
    std::size_t n = 1;
    for (std::size_t i = 1; i < entries_.size() && i < used.size(); ++i) if (used[i]) ++n;
    std::vector<std::u32string> kept;
    kept.reserve(n);
    kept.emplace_back();
    for (std::size_t i = 1; i < entries_.size(); ++i) {
        if (i < used.size() && used[i]) {
            remap[i] = static_cast<uint32_t>(kept.size());
            kept.push_back(std::move(entries_[i]));
        }
    }
    entries_ = std::move(kept);
    rebuild_index();
    snap_.reset();
    return remap;
}

GraphemePool::Snapshot GraphemePool::snapshot() const {
    if (!snap_) snap_ = std::make_shared<const std::vector<std::u32string>>(entries_);
    return snap_;
}

}  // namespace kt::vt
