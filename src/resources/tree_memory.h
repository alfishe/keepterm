// The memory one process tree holds, by the resource monitor's own figures: one OS snapshot, the
// tree under `root`, the main metric of each process summed (macOS phys_footprint, Linux RssAnon,
// Windows private bytes). For the host's sleeping agent notice: how much ending it freed.
#pragma once

#include <cstdint>

namespace kt::resources {

// Bytes; 0 when the snapshot or the root is not available.
uint64_t tree_memory(uint32_t root);

}  // namespace kt::resources
