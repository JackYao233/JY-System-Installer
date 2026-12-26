// Shrinks an existing partition and creates a new one, through the storage management interface that
// Windows itself uses (WMI, ROOT\Microsoft\Windows\Storage, Windows 8 and later).
//
// SAFETY: with win_system.cpp and wipe.cpp this is the only code that can change a disk. Test it only
// inside an isolated virtual machine with disposable virtual disks. See AGENTS.md.
#pragma once
#include <functional>
#include "system.h"

namespace jy {

// Read-only. Needs administrator rights; says so in `problem` otherwise.
CarveSpace query_carve_space(const Partition& p);

// Both look the partition up again by disk identity, offset and size right before the change and throw when
// it is not there. They return when Windows reports success; the caller checks the result.
void shrink_partition_to(const Partition& p, unsigned long long new_length, const std::function<void(const std::string&)>& say);
void create_partition_at(const Partition& behind, unsigned long long offset, unsigned long long length);

}  // namespace jy
