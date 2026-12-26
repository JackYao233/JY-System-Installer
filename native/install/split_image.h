// Split images: install.swm, install2.swm, install3.swm ... (for FAT32 media, which cannot hold files
// over 4 GiB). Every part is a WIM file of its own whose header says "part 2 of 3" and carries the id
// of the set. An ordinary install.wim or install.esd is "part 1 of 1".
#pragma once
#include <string>
#include <vector>
#include "system.h"

namespace jy {

constexpr unsigned kMaxImageParts = 99;

// "D:\\x\\install.swm", 3 -> "D:\\x\\install3.swm"; part 1 is `first` itself.
std::wstring part_path(const std::wstring& first, unsigned part);
std::vector<std::wstring> part_paths(const std::wstring& first, unsigned parts);

// Why `part` cannot be number `number` of the set that `first` begins; empty when it fits.
std::string part_problem(const WimHeader& first, const WimHeader& part, unsigned number);

// All files of the image that starts with `first`, in order. Only reads headers. Throws a user-facing
// reason when a part is missing or belongs to another set, or when `first` is not the first part.
std::vector<std::wstring> image_files(System& system, const std::wstring& first);

// Progress over several files, weighted by size: what to pass while working on file `index`.
Progress part_progress(const std::vector<unsigned long long>& sizes, size_t index, const Progress& whole);

}  // namespace jy
