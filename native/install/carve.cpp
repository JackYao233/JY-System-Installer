#include "carve.h"
#include <algorithm>
#include <iterator>

namespace jy {

namespace {
constexpr unsigned long long kMiB = 1ULL << 20, kGiB = 1ULL << 30;
unsigned long long up(unsigned long long n) { return (n + kMiB - 1) / kMiB * kMiB; }
}  // namespace

unsigned long long gap_behind(unsigned long long end, unsigned long long usable_end,
                              const std::vector<std::pair<unsigned long long, unsigned long long>>& others) {
    auto limit = usable_end;
    for (const auto& [offset, length] : others) {
        if (offset < end && offset + length > end) return 0;   // overlaps: a layout nobody should touch
        if (offset >= end) limit = std::min(limit, offset);
    }
    return limit > end ? limit - end : 0;
}

CarvePlan plan_carve(const Partition& source, unsigned long long gap, unsigned long long bytes) {
    const auto start = static_cast<unsigned long long>(source.offset), length = static_cast<unsigned long long>(source.length);
    const auto end = start + length;
    CarvePlan p;
    p.length = bytes;
    if (up(end) + bytes <= end + gap) {   // already room enough
        p.offset = up(end);
        p.source_length = length;
        return p;
    }
    p.offset = (end + gap - bytes) / kMiB * kMiB;
    p.source_length = std::min(length, p.offset - start);
    p.shrink = length - p.source_length;
    return p;
}

unsigned long long carve_limit_gib(const CarveSpace& space, unsigned long long free_after) {
    if (!space.problem.empty()) return 0;
    const auto room = space.gap + std::min(space.shrink, free_after > kCarveReserve ? free_after - kCarveReserve : 0);
    return room > 2 * kMiB ? (room - 2 * kMiB) / kGiB : 0;   // aligning costs up to 1 MiB at each end
}

std::string verify_carve(const std::vector<Partition>& all_before, const std::vector<Partition>& all_after, const Partition& source,
                         const CarvePlan& plan, Partition& source_after, Partition* created) {
    // Other disks may change meanwhile, for example a USB stick being plugged in.
    const auto on_disk = [&](const std::vector<Partition>& all) {
        std::vector<Partition> some;
        std::copy_if(all.begin(), all.end(), std::back_inserter(some), [&](const Partition& p) { return p.disk == source.disk; });
        return some;
    };
    const auto before = on_disk(all_before), after = on_disk(all_after);
    const auto same_kind = [](const Partition& a, const Partition& b) {
        return a.style == b.style && a.gpt_type == b.gpt_type && a.mbr_type == b.mbr_type && a.mbr_active == b.mbr_active && a.volume == b.volume;
    };
    int extra = 0;
    bool source_seen = false;
    for (const auto& p : after) {
        const auto old = std::count_if(before.begin(), before.end(), [&](const Partition& b) { return b.id == p.id; });
        if (old > 1) return "有重复的分区标识";
        if (old == 0) {
            ++extra;
            if (created) *created = p;
            continue;
        }
        const auto& b = *std::find_if(before.begin(), before.end(), [&](const Partition& x) { return x.id == p.id; });
        if (!same_kind(b, p) || b.offset != p.offset) return "已有的分区变了";
        if (p.id == source.id) {
            // Windows may round down; more than planned would reach into the new partition.
            const auto length = static_cast<unsigned long long>(p.length);
            if (length > plan.source_length || length + kMiB < plan.source_length) return "原分区的大小与计划不一致";
            source_after = p;
            source_seen = true;
        } else if (b.length != p.length) return "其他分区的大小变了";
    }
    if (!source_seen) return "找不到原分区";
    if (after.size() != before.size() + static_cast<size_t>(extra)) return "有分区不见了";
    if (!created) return extra ? "多出了不认识的分区" : "";
    if (extra != 1) return extra ? "多出了不止一个分区" : "没有找到新分区";
    if (created->style != source.style || static_cast<unsigned long long>(created->offset) != plan.offset ||
        static_cast<unsigned long long>(created->length) != plan.length) return "新分区的位置或大小与计划不一致";
    if (created->style == "GPT" ? created->gpt_type != kGptBasicData : created->mbr_type != 0x07 || created->mbr_active) return "新分区的类型不对";
    if (created->volume.empty()) return "Windows 没有识别出新分区上的卷";
    return {};
}

}  // namespace jy
