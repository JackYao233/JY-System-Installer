// Where to put the install.wim/esd copied out of an ISO before installing ("staging").
// Pure functions: the GUI supplies the facts, the self-test checks the rules.
#pragma once
#include <functional>
#include <string>
#include <vector>
#include "common/jy_identity.h"

namespace jy {

struct StagingChoice {
    int index = -1;             // into the partition list, -1 when nothing fits
    std::string reason;         // why nothing fits (user-facing, Chinese)
};

// Picks the partition that receives the staged payload. Only basic-data NTFS partitions with a
// volume and at least `bytes` + 1 GiB free qualify. Preference: the running Windows (kept in dual
// mode, so it survives the install), then partitions without Windows (most free space first), then
// any other partition holding Windows. The caller must exclude the result from the target list.
StagingChoice choose_staging(const std::vector<Partition>& parts, const std::wstring& running_windows_volume,
                             unsigned long long bytes,
                             const std::function<unsigned long long(const Partition&)>& free_bytes,
                             const std::function<bool(const Partition&)>& has_windows);

// "\JY\staging\<iso name>-install.wim" (or .esd, .swm): only letters, digits, '-' and '_' from the ISO file name,
// so the path always passes the task format's image.path check.
std::wstring staged_relative_path(const std::wstring& iso_path, const std::wstring& inner_name);

}  // namespace jy
