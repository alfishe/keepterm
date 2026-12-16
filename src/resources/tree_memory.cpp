#include "resources/tree_memory.h"

#include <set>
#include <vector>

#include "resources/source.h"

namespace kt::resources {

uint64_t tree_memory(uint32_t root) {
    auto src = ProcessSource::create();
    if (!src) return 0;
    auto rows = src->take();
    if (!rows) return 0;
    std::set<uint32_t> tree{root};
    for (bool grew = true; grew;) {
        grew = false;
        for (const RawProc& r : *rows) {
            if (!tree.contains(r.pid) && tree.contains(r.ppid) && r.pid != r.ppid) {
                tree.insert(r.pid);
                grew = true;
            }
        }
    }
    std::vector<RawProc*> sel;
    for (RawProc& r : *rows)
        if (tree.contains(r.pid)) sel.push_back(&r);
    if (sel.empty()) return 0;
    src->measure(sel);
    uint64_t sum = 0;
    for (const RawProc* r : sel) sum += r->main.value_or(r->private_resident.value_or(0));
    return sum;
}

}  // namespace kt::resources
