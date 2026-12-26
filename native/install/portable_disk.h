// Clears a whole USB disk and gives it the two partitions of a portable system.
//
// SAFETY: with win_system.cpp, wipe.cpp and partition_space.cpp this is the only code that can change a disk.
// Test it only inside an isolated virtual machine with disposable virtual disks. See AGENTS.md.
#pragma once
#include <string>
#include "system.h"

namespace jy {

// Read-only. `handle` is an open disk, query access is enough. False when there is no medium in it.
bool describe_disk(void* handle, Disk& disk);

// Compares the disk with `expected` again, takes it away from everything that uses it, and only then starts to
// write. Throws NothingWritten before that point, std::runtime_error after it. Returns the new disk GUID.
std::string rebuild_disk_as(const Disk& expected, const PortableLayout& layout);

// Turns the hidden Windows partition into an ordinary data partition, still without a drive letter.
void reveal_partition_of(const Partition& p);

// Lets Windows give the partition a drive letter again and writes everything to the disk.
void release_partition_of(const Partition& p);

}  // namespace jy
