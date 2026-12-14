#include "text/run_cache.h"

namespace kt::text {

size_t RunKeyHash::operator()(const RunKey& k) const noexcept {
    size_t h = std::hash<std::u32string>{}(k.text);
    return h ^ (size_t{k.face} * 0x9E3779B1u) ^ (static_cast<size_t>(k.style) << 20);
}

namespace {

// What the allocator takes for a block: 16-byte steps up to 1 KiB, 512-byte steps above (the
// macOS small zone; glibc and the Windows heap round less, so this errs on the safe side).
std::size_t block(std::size_t n) {
    if (n == 0) return 0;
    return n <= 1024 ? (n + 15) / 16 * 16 : (n + 511) / 512 * 512;
}

}  // namespace

std::size_t RunCache::entry_bytes(const RunKey& k, const std::vector<ShapedGlyph>& g) {
    // The map node (key, entry, links, hash), its bucket, the list node and the two heap blocks.
    return block(sizeof(RunKey) + sizeof(Entry) + 2 * sizeof(void*)) + sizeof(void*) + block(3 * sizeof(void*)) +
           block(k.text.capacity() * sizeof(char32_t)) + block(g.capacity() * sizeof(ShapedGlyph));
}

const std::vector<ShapedGlyph>* RunCache::find(const RunKey& k) {
    auto it = map_.find(k);
    if (it == map_.end()) return nullptr;
    lru_.splice(lru_.begin(), lru_, it->second.lru);
    return &it->second.glyphs;
}

const std::vector<ShapedGlyph>& RunCache::insert(RunKey k, std::vector<ShapedGlyph> glyphs) {
    k.text.shrink_to_fit();
    glyphs.shrink_to_fit();
    if (auto it = map_.find(k); it != map_.end()) {   // shaped again meanwhile: keep the stored one
        lru_.splice(lru_.begin(), lru_, it->second.lru);
        return it->second.glyphs;
    }
    const std::size_t b = entry_bytes(k, glyphs);
    auto [it, added] = map_.emplace(std::move(k), Entry{std::move(glyphs), {}, b});
    lru_.push_front(&it->first);
    it->second.lru = lru_.begin();
    bytes_ += b;
    evict(&it->first);
    return it->second.glyphs;
}

void RunCache::evict(const RunKey* keep) {
    while (bytes_ > budget_ && !lru_.empty() && lru_.back() != keep) {
        auto it = map_.find(*lru_.back());
        lru_.pop_back();
        bytes_ -= it->second.bytes;
        map_.erase(it);
    }
}

void RunCache::clear() {
    map_.clear();
    lru_.clear();
    bytes_ = 0;
}

void RunCache::set_budget(std::size_t b) {
    budget_ = b;
    evict(lru_.empty() ? nullptr : lru_.front());
}

}  // namespace kt::text
