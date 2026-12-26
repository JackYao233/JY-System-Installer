#include "portable.h"
#include <algorithm>
#include <cwctype>
#include "text.h"

namespace jy {
namespace {

constexpr unsigned long long kMiB = 1ULL << 20;

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

std::string size_text(unsigned long long b) {
    if (b < (1ULL << 30)) return std::to_string(b >> 20) + " MB";
    const auto tenths = (b * 10 + (1ULL << 29)) >> 30;
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " GiB";
}

// Disks that Windows combines with others: clearing one would damage data that is spread over several.
bool combined(const Partition& p) {
    return p.gpt_type == "{5808C8AA-7E8F-42E0-85D2-E1E90434CFB3}" || p.gpt_type == "{AF9B60A0-1431-4F62-BC68-3311714A69AD}" ||   // dynamic disk
           p.gpt_type == "{E75CAF8F-F680-4CEE-AFA3-B001E56EFC2D}" || (p.style == "MBR" && p.mbr_type == 0x42);                    // storage pool
}

RegistryValue dword(const wchar_t* subkey, const wchar_t* name, unsigned long value) {
    RegistryValue v;
    v.subkey = subkey;
    v.name = name;
    v.dword = value;
    return v;
}

}  // namespace

PortableLayout plan_portable(unsigned long long disk_size) {
    PortableLayout l;
    l.boot_offset = kMiB;
    l.boot_length = 300 * kMiB;
    l.system_offset = l.boot_offset + l.boot_length;
    // The last MiB holds the second copy of the partition table.
    const auto end = disk_size / kMiB * kMiB;
    if (end > l.system_offset + kMiB) l.system_length = end - kMiB - l.system_offset;
    return l;
}

Match resolve_disk(const std::vector<Disk>& disks, const std::string& saved, Disk& result) {
    const Disk* found = nullptr;
    for (const auto& d : disks) {
        if (token(d) != saved) continue;
        if (found) return Match::ambiguous;
        found = &d;
    }
    if (!found) return Match::missing;
    result = *found;
    return Match::match;
}

const char* describe_disk_match(Match m) {
    switch (m) {
    case Match::match: return "已唯一匹配";
    case Match::ambiguous: return "有不止一块硬盘的标识完全相同，分不清是哪一块，请只插一块";
    default: return "找不到选中的硬盘，它可能已被拔掉，或者分区有变化";
    }
}

std::vector<Partition> partitions_of(const Disk& disk, const std::vector<Partition>& parts) {
    std::vector<Partition> some;
    std::copy_if(parts.begin(), parts.end(), std::back_inserter(some), [&](const Partition& p) { return p.disk == disk.number; });
    return some;
}

std::string portable_disk_problem(const Disk& disk, const std::vector<Partition>& parts, const std::vector<std::wstring>& in_use,
                                  unsigned long long required_bytes) {
    if (!disk.usb) return "不是 USB 硬盘，不能整块清空";
    if (disk.offline) return "硬盘处于脱机状态，请先在「磁盘管理」里联机";
    if (disk.read_only) return "硬盘有写保护";
    const auto on_disk = partitions_of(disk, parts);
    if (std::any_of(on_disk.begin(), on_disk.end(), combined)) return "这块硬盘属于动态磁盘或存储池，不能单独清空";
    for (const auto& p : on_disk)
        if (!p.volume.empty() && std::any_of(in_use.begin(), in_use.end(), [&](const std::wstring& v) { return lower(v) == lower(p.volume); }))
            return "上面有正在使用的系统、本程序或安装文件，不能清空";
    const auto room = plan_portable(disk.size).system_length;
    if (room < required_bytes) return "空间不够：装系统的分区最多 " + size_text(room) + "，需要 " + size_text(required_bytes);
    return {};
}

std::string disk_name(const Disk& disk) {
    return "磁盘 " + std::to_string(disk.number) + "（" + (disk.model.empty() ? "USB 硬盘" : disk.model) + "，" + size_text(disk.size) + "）";
}

std::string disk_contents(const std::vector<Partition>& parts) {
    std::string text;
    int hidden = 0;
    for (const auto& p : parts) {
        if (p.letter.empty() && p.label.empty()) { ++hidden; continue; }
        text += (text.empty() ? "" : "、") + narrow(p.letter) + (p.letter.empty() || p.label.empty() ? "" : " ") + narrow(p.label) +
                "（" + size_text(static_cast<unsigned long long>(p.length)) + "）";
    }
    if (hidden) text += (text.empty() ? "" : "，另有 ") + std::to_string(hidden) + " 个没有盘符的分区";
    return text.empty() ? "没有分区" : text;
}

std::string verify_portable(const std::vector<Partition>& inventory, const std::string& disk_guid, const PortableLayout& layout,
                            Partition& boot, Partition& system) {
    const auto prefix = "JY1/GPT/" + disk_guid + "/";
    int count = 0;
    bool boot_seen = false, system_seen = false;
    for (const auto& p : inventory) {
        if (disk_guid.empty() || p.id.rfind(prefix, 0) != 0) continue;
        ++count;
        const auto at = [&](unsigned long long offset, unsigned long long length, const char* type) {
            return static_cast<unsigned long long>(p.offset) == offset && static_cast<unsigned long long>(p.length) == length && p.gpt_type == type;
        };
        if (at(layout.boot_offset, layout.boot_length, kGptEsp)) { boot = p; boot_seen = true; }
        else if (at(layout.system_offset, layout.system_length, kGptEsp)) { system = p; system_seen = true; }
    }
    if (count == 0) return "找不到重新分区后的硬盘";
    if (count != 2 || !boot_seen || !system_seen) return "新分区的数量、位置或大小与计划不一致";
    if (boot.volume.empty() || system.volume.empty()) return "Windows 没有识别出新分区上的卷";
    return {};
}

std::vector<std::pair<std::wstring, std::vector<RegistryValue>>> portable_values(bool local_disks) {
    // An image has one control set. CurrentControlSet only exists while a system runs.
    return {{L"Windows\\System32\\config\\SYSTEM", {
        dword(L"ControlSet001\\Control", L"PortableOperatingSystem", 1),
        // 1: every disk is brought online. 4: internal disks stay offline.
        dword(L"ControlSet001\\Services\\partmgr\\Parameters", L"SanPolicy", local_disks ? 1 : 4),
        // A hibernated system (fast startup is one, too) continues with what it remembers of the disks. On
        // another computer, or after that computer's own Windows has run, that would damage them.
        dword(L"ControlSet001\\Control\\Power", L"HibernateEnabled", 0),
        dword(L"ControlSet001\\Control\\Power", L"HibernateEnabledDefault", 0),
        dword(L"ControlSet001\\Control\\Session Manager\\Power", L"HiberbootEnabled", 0),
        // Windows 11 encrypts by itself: its own partition with a key in this computer's TPM, so that every other
        // computer would ask for the recovery key, and also internal disks that it can see.
        dword(L"ControlSet001\\Control\\BitLocker", L"PreventDeviceEncryption", 1),
    }}};
}

}  // namespace jy
