// Making room for a second Windows on a disk that is full of the first one: take space off the end of
// the running Windows' partition and put a new partition there.
//
// Pure functions. System makes the two changes (shrink_partition, create_partition), engine.cpp runs
// them and only goes on when verify_carve finds exactly the planned layout.
#pragma once
#include <string>
#include <utility>
#include <vector>
#include "system.h"

namespace jy {

// What the running Windows must still have free afterwards: updates and its page file need it.
constexpr unsigned long long kCarveReserve = 10ULL << 30;

struct CarvePlan {
    unsigned long long source_length = 0;        // of the existing partition afterwards
    unsigned long long shrink = 0;               // what it gives up, 0 when the space behind it is enough
    unsigned long long offset = 0, length = 0;   // of the new partition
};

// Unallocated bytes between `end` and the next partition (offset, length) or the end of the usable area.
unsigned long long gap_behind(unsigned long long end, unsigned long long usable_end,
                              const std::vector<std::pair<unsigned long long, unsigned long long>>& others);

// Space that already is unallocated behind `source` is used first, so an attempt that was cut off after
// shrinking is simply continued by the next one. The new partition starts on a whole MiB.
// Requires source.length + gap > bytes.
CarvePlan plan_carve(const Partition& source, unsigned long long gap, unsigned long long bytes);

// Largest new partition in whole GiB, 0 when there is no room. `free_after` is what the source will have
// free by then, i.e. without the installation files that are still to be copied to it.
unsigned long long carve_limit_gib(const CarveSpace& space, unsigned long long free_after);

// Compares the partitions of the source's disk before and after. Empty when nothing but the planned change
// happened, otherwise what is wrong. With `created` null the new partition must not exist yet.
std::string verify_carve(const std::vector<Partition>& before, const std::vector<Partition>& after, const Partition& source,
                         const CarvePlan& plan, Partition& source_after, Partition* created);

}  // namespace jy
