#include "staging.h"
#include <algorithm>

namespace jy {

namespace {
constexpr unsigned long long kGiB = 1024ULL * 1024 * 1024;

std::wstring lower(std::wstring s) {
    for (auto& c : s) if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    return s;
}

bool data_partition(const Partition& p) {
    return (p.style == "GPT" && p.gpt_type == kGptBasicData) || (p.style == "MBR" && p.mbr_type == 0x07);
}
}  // namespace

StagingChoice choose_staging(const std::vector<Partition>& parts, const std::wstring& running_windows_volume,
                             unsigned long long bytes,
                             const std::function<unsigned long long(const Partition&)>& free_bytes,
                             const std::function<bool(const Partition&)>& has_windows) {
    struct Candidate { int index; int rank; unsigned long long free; };
    std::vector<Candidate> candidates;
    unsigned long long best_free = 0;
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto& p = parts[i];
        if (!data_partition(p) || p.volume.empty() || p.filesystem != "NTFS") continue;
        const auto free = free_bytes(p);
        best_free = std::max(best_free, free);
        if (free < bytes + kGiB) continue;
        const bool running = !running_windows_volume.empty() && lower(p.volume) == lower(running_windows_volume);
        candidates.push_back({static_cast<int>(i), running ? 0 : has_windows(p) ? 2 : 1, free});
    }
    if (candidates.empty()) {
        const auto need = (bytes + kGiB + kGiB - 1) / kGiB;
        return {-1, "没有可暂存安装文件的 NTFS 分区：需要至少 " + std::to_string(need) + " GiB 可用空间，最多只有 " +
                        std::to_string(best_free / kGiB) + " GiB"};
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
        return a.rank != b.rank ? a.rank < b.rank : a.free > b.free;
    });
    return {candidates.front().index, {}};
}

std::wstring staged_relative_path(const std::wstring& iso_path, const std::wstring& inner_name) {
    auto name = iso_path.substr(iso_path.find_last_of(L"\\/") == std::wstring::npos ? 0 : iso_path.find_last_of(L"\\/") + 1);
    const auto dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) name.erase(dot);
    std::wstring stem;
    for (wchar_t c : name) {
        const bool ok = (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'-' || c == L'_';
        if (stem.size() < 80) stem.push_back(ok ? c : L'_');
    }
    if (stem.empty()) stem = L"image";
    // Media for both architectures hold two different images.
    for (const wchar_t* arch : {L"x64", L"x86"}) if (lower(inner_name).rfind(std::wstring(arch) + L"\\", 0) == 0) stem += std::wstring(L"-") + arch;
    const auto end = inner_name.size() < 4 ? std::wstring() : lower(inner_name.substr(inner_name.size() - 4));
    return L"\\JY\\staging\\" + stem + L"-install" + (end == L".esd" || end == L".swm" ? end : L".wim");
}

}  // namespace jy
