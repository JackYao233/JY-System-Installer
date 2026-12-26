#include "iso_layout.h"
#include <algorithm>
#include <cwctype>
#include <stdexcept>
#include "split_image.h"

namespace jy {

namespace {
constexpr const wchar_t* kPrefixes[] = {L"", L"x64\\", L"x86\\"};
constexpr const wchar_t* kImages[] = {L"install.wim", L"install.esd", L"install.swm"};

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}
}  // namespace

bool is_medium_folder(const std::wstring& path) { return !path.empty() && path.back() == L'\\'; }

bool is_install_medium(System& s, const std::wstring& root) {
    for (const auto* prefix : kPrefixes)
        for (const auto* name : kImages) if (s.file_exists(root + prefix + L"sources\\" + name)) return true;
    return false;
}

OpenMedium::OpenMedium(System& s, const std::wstring& path) : system_(s) {
    if (is_medium_folder(path)) { root_ = path; return; }
    root_ = s.mount_iso(path);
    iso_ = path;
}

OpenMedium::~OpenMedium() { if (!iso_.empty()) system_.unmount_iso(iso_); }

MediumSearch find_medium(System& s, const std::wstring& start, bool winpe) {
    MediumSearch found;
    // "E:\\JY\\x86\\" -> "E:\\JY\\" -> "E:\\"
    for (auto folder = start; is_medium_folder(folder);) {
        if (is_install_medium(s, folder)) { found.root = folder; return found; }
        const auto slash = folder.size() < 2 ? std::wstring::npos : folder.rfind(L'\\', folder.size() - 2);
        if (slash == std::wstring::npos) break;
        folder.erase(slash + 1);
    }
    if (!winpe) return found;
    for (const auto& root : s.drive_roots()) if (is_install_medium(s, root)) found.candidates.push_back(root);
    const auto booted = lower(s.boot_medium());
    for (const auto& root : found.candidates)
        if (found.candidates.size() == 1 || (!booted.empty() && lower(root) == booted)) found.root = root;
    return found;
}

std::vector<IsoPayload> find_iso_payloads(System& s, const std::wstring& root) {
    std::vector<IsoPayload> found;
    for (const auto* prefix : kPrefixes) {
        const std::wstring sources = std::wstring(prefix) + L"sources\\";
        for (const auto* name : kImages) {
            if (!s.file_exists(root + sources + name)) continue;
            IsoPayload p;
            p.prefix = prefix;
            p.image = sources + name;
            const bool split = std::wstring(name) == L"install.swm";
            const auto files = split ? image_files(s, root + p.image) : std::vector<std::wstring>{root + p.image};
            p.parts = static_cast<unsigned>(files.size());
            for (const auto& f : files) p.image_size += s.file_size(f);
            p.images = s.wim_images(root + p.image);
            if (s.file_exists(root + sources + L"boot.wim")) p.boot_size = s.file_size(root + sources + L"boot.wim");
            if (!p.images.empty()) found.push_back(p);
            break;
        }
    }
    if (found.empty()) throw std::runtime_error("镜像里没有可识别的 sources\\install.wim、install.esd 或 install.swm");
    return found;
}

std::string architecture_problem(const Environment& env, const std::string& architecture) {
    if (architecture != "x86" && architecture != "x64") return "不支持 " + architecture + " 架构";
    if (env.firmware == "uefi") {
        if (architecture == env.arch) return {};
        return env.arch == "x64" ? "这台电脑的 UEFI 是 64 位，启动不了 32 位系统"
                                 : "这台电脑的 UEFI 是 32 位，启动不了 64 位系统";
    }
    return architecture == "x64" && !env.cpu_x64 ? "这台电脑的处理器不支持 64 位系统" : std::string();
}

}  // namespace jy
