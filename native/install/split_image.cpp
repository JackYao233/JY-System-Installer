#include "split_image.h"
#include <numeric>
#include <stdexcept>
#include "text.h"

namespace jy {
namespace {

std::string file_name(const std::wstring& path) { return narrow(path.substr(path.find_last_of(L'\\') + 1)); }

bool is_swm(const std::wstring& path) {
    if (path.size() < 4) return false;
    auto end = path.substr(path.size() - 4);
    for (auto& c : end) if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    return end == L".swm";
}

}  // namespace

std::wstring part_path(const std::wstring& first, unsigned part) {
    if (part <= 1) return first;
    const auto slash = first.find_last_of(L'\\');
    auto dot = first.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) dot = first.size();
    return first.substr(0, dot) + std::to_wstring(part) + first.substr(dot);
}

std::vector<std::wstring> part_paths(const std::wstring& first, unsigned parts) {
    std::vector<std::wstring> all;
    for (unsigned n = 1; n <= parts; ++n) all.push_back(part_path(first, n));
    return all;
}

std::string part_problem(const WimHeader& first, const WimHeader& part, unsigned number) {
    if (!part.valid) return "不是受支持的镜像文件";
    if (part.set_id != first.set_id || part.parts != first.parts) return "与第一个文件不是同一套分卷";
    if (part.part != number) return "是第 " + std::to_string(part.part) + " 个分卷，这里应该是第 " + std::to_string(number) + " 个";
    return {};
}

std::vector<std::wstring> image_files(System& s, const std::wstring& first) {
    const auto header = s.wim_header(first);
    if (!header.valid) throw std::runtime_error(file_name(first) + " 不是受支持的 WIM/ESD/SWM 文件");
    if (header.parts == 1) return {first};
    if (header.part != 1)
        throw std::runtime_error(file_name(first) + " 是分卷镜像的第 " + std::to_string(header.part) + " 个文件，请选择第一个（通常是 install.swm）");
    if (!is_swm(first)) throw std::runtime_error("分卷镜像的扩展名必须是 .swm：" + file_name(first));
    if (header.parts > kMaxImageParts) throw std::runtime_error("分卷太多：" + std::to_string(header.parts) + " 个，最多支持 " + std::to_string(kMaxImageParts) + " 个");
    const auto files = part_paths(first, header.parts);
    for (unsigned n = 2; n <= header.parts; ++n) {
        const auto& file = files[n - 1];
        if (!s.file_exists(file))
            throw std::runtime_error("分卷镜像不完整：一共 " + std::to_string(header.parts) + " 个文件，缺少 " + file_name(file) + "。所有分卷要放在同一个文件夹");
        const auto why = part_problem(header, s.wim_header(file), n);
        if (!why.empty()) throw std::runtime_error("分卷镜像不能用：" + file_name(file) + " " + why);
    }
    return files;
}

Progress part_progress(const std::vector<unsigned long long>& sizes, size_t index, const Progress& whole) {
    const double total = static_cast<double>(std::accumulate(sizes.begin(), sizes.end(), 0ULL));
    const double before = static_cast<double>(std::accumulate(sizes.begin(), sizes.begin() + static_cast<std::ptrdiff_t>(index), 0ULL));
    const double size = static_cast<double>(sizes[index]);
    return [=](int percent) { whole(total > 0 ? static_cast<int>((before + size * percent / 100) * 100 / total + 1e-6) : 100); };
}

}  // namespace jy
