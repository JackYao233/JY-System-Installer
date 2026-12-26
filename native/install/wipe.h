// Empties a volume without formatting it, for replacing a Windows whose partition also holds the
// installation files or the boot files: those must survive. Deletes for real, so it runs in WinPE only (or on a test folder in the VM).
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace jy {

using WipeProgress = std::function<void(unsigned long long deleted)>;

// Deletes everything directly in `folder` except the entries named in `keep` (not case-sensitive;
// names that do not exist are fine). Links, junctions and mounted folders are removed themselves; what they point to, e.g.
// on another disk, is never entered. Returns the number of deleted entries, throws if any is left.
unsigned long long empty_folder(const std::wstring& folder, const std::vector<std::wstring>& keep, const WipeProgress& progress);

// The same for a whole volume, "C:\". Refuses the volume Windows (or WinPE) is running from, and
// anything where the first name in `keep` is not an ordinary folder that already exists.
unsigned long long empty_volume(const std::wstring& root, const std::vector<std::wstring>& keep, const WipeProgress& progress);

}  // namespace jy
