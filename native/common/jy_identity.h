// Shared JY1 partition identity. Used by jy_partition_check and jy_install so
// that a token captured in Windows resolves the same way in WinPE.
//
//   GPT: JY1/GPT/{disk guid}/{partition guid}/offset/length
//   MBR: JY1/MBR/disk signature/offset/offset/length
//
// Disk and partition numbers are display only: they may change between boots.
// A cloned disk can copy these identifiers, so a match is necessary but never
// sufficient proof that a device is the one the user chose.
#pragma once
#include <string>
#include <vector>

namespace jy {

struct Partition {
    std::string id;
    long long offset = 0, length = 0;
    unsigned long disk = 0, number = 0;   // current location, display only
    std::string style;                    // "GPT" or "MBR"
    std::string gpt_type;                 // GPT partition type GUID, upper case with braces
    unsigned char mbr_type = 0;
    bool mbr_active = false;
    std::wstring volume;                  // \\?\Volume{...}\ when Windows exposes one
    std::string filesystem;               // "NTFS", "FAT32", ... empty when unknown
    std::wstring letter;                  // e.g. L"T:" for display only; never used for matching
    std::wstring label;                   // volume label, display only
    bool usb = false;                     // the disk is attached through USB, display only
};

inline std::string token(const Partition& p) {
    return p.id + "/" + std::to_string(p.offset) + "/" + std::to_string(p.length);
}

// A whole disk, for the one job that clears a disk completely (install/portable.h).
//
//   JYD1/GPT/{disk guid}/size/model/serial number       (MBR: disk signature, RAW: "-")
//
// It contains the partition table's identity as well, so it changes when the disk is partitioned again.
struct Disk {
    unsigned long number = 0;             // current location, display only
    unsigned long long size = 0;
    std::string style, id;                // "GPT", "MBR" or "RAW"
    std::string model, serial;            // as the device reports them, either may be empty
    bool usb = false;
    bool removable = false;               // reports itself as removable media: a USB stick, not a hard disk
    bool read_only = false, offline = false;
};

inline std::string token(const Disk& d) {
    const auto plain = [](const std::string& s) {
        std::string out;
        for (const char c : s) out += (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '.' ? c : '_';
        return out.empty() ? std::string("-") : out;
    };
    return "JYD1/" + d.style + "/" + (d.id.empty() ? "-" : d.id) + "/" + std::to_string(d.size) + "/" + plain(d.model) + "/" + plain(d.serial);
}

enum class Match { match, missing, ambiguous, changed };

inline Match resolve(const std::vector<Partition>& inventory, const std::string& saved, Partition& result) {
    const auto last = saved.rfind('/');
    const auto prev = last == std::string::npos || last == 0 ? std::string::npos : saved.rfind('/', last - 1);
    if (prev == std::string::npos) return Match::missing;
    const auto id = saved.substr(0, prev);
    const Partition* found = nullptr;
    for (const auto& p : inventory) {
        if (p.id != id) continue;
        if (found) return Match::ambiguous;
        found = &p;
    }
    if (!found) return Match::missing;
    if (saved != token(*found)) return Match::changed;
    result = *found;
    return Match::match;
}

inline const char* describe(Match m) {
    switch (m) {
    case Match::match: return "已唯一匹配";
    case Match::missing: return "找不到该分区";
    case Match::ambiguous: return "存在重复的分区标识（可能是克隆盘）";
    case Match::changed: return "分区位置或大小已变化";
    }
    return "未知状态";
}

// Well-known GPT partition types.
constexpr const char* kGptEsp = "{C12A7328-F81F-11D2-BA4B-00A0C93EC93B}";
constexpr const char* kGptBasicData = "{EBD0A0A2-B9E5-4433-87C0-68B6B72699C7}";

}  // namespace jy
