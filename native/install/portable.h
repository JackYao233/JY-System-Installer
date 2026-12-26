// Installing onto a USB hard disk that then starts on other computers as well ("Windows To Go"): the whole
// disk is cleared and gets a boot partition and a Windows partition of its own. The computer's own disks and
// its boot menu are not touched.
//
// Pure functions. System::rebuild_disk makes the change, engine.cpp runs it and only goes on when
// verify_portable finds exactly the planned layout.
#pragma once
#include <string>
#include <utility>
#include <vector>
#include "system.h"

namespace jy {

// Boot partition first (FAT32, large enough for disks with 4 KB sectors), Windows gets the rest.
// system_length is 0 when the disk is too small for that.
PortableLayout plan_portable(unsigned long long disk_size);

// Finds the disk that a task names. Nothing but the complete identity counts, never the disk number.
Match resolve_disk(const std::vector<Disk>& disks, const std::string& saved, Disk& result);
const char* describe_disk_match(Match m);

// Why this disk must not be cleared, empty when it may be. `parts` are the partitions of all disks, `in_use`
// the volumes that something still needs: the running Windows and what started it, this program, the
// installation files, the install medium.
std::string portable_disk_problem(const Disk& disk, const std::vector<Partition>& parts, const std::vector<std::wstring>& in_use,
                                  unsigned long long required_bytes);

std::vector<Partition> partitions_of(const Disk& disk, const std::vector<Partition>& parts);
std::string disk_name(const Disk& disk);                          // "磁盘 2（Samsung PSSD T7，931.5 GiB）"
std::string disk_contents(const std::vector<Partition>& parts);   // of one disk, for "this will be lost"

// The partitions of the disk with this GUID must be the two planned ones and nothing else. Empty when they
// are, otherwise what is wrong. Both are EFI partitions at that time, see System::reveal_partition.
std::string verify_portable(const std::vector<Partition>& inventory, const std::string& disk_guid, const PortableLayout& layout,
                            Partition& boot, Partition& system);

// Hive file (relative to the target root) -> values that make the new system fit for moving between computers.
// local_disks: whether it brings the internal disks of the computer it runs on online by itself. Microsoft's
// own Windows To Go does not (SAN policy 4), the user wants it to.
std::vector<std::pair<std::wstring, std::vector<RegistryValue>>> portable_values(bool local_disks);

}  // namespace jy
