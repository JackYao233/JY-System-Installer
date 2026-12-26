#include "engine.h"
#include <algorithm>
#include <cctype>
#include <cwctype>
#include <stdexcept>
#include "carve.h"
#include "iso_layout.h"
#include "portable.h"
#include "split_image.h"
#include "text.h"

namespace jy {
namespace {

// A check failed before anything was written.
struct Refusal : std::runtime_error { using std::runtime_error::runtime_error; };

struct Roles {
    Partition image, target, boot, keep;   // from a medium only image.volume is known, and not always
    std::wstring payload_root;             // image.path starts from here
    bool has_keep = false;
    std::vector<Partition> others;   // every other partition with a volume
    std::vector<Partition> all;
    Disk disk;                       // the disk that is cleared as a whole (portable)
    PortableLayout layout;           // what it gets
};

std::string upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

Partition find_role(const std::vector<Partition>& inventory, const char* role, const std::string& saved) {
    Partition p;
    const auto m = resolve(inventory, saved, p);
    if (m != Match::match) throw Refusal(std::string(role) + "：" + describe(m) + "。不按盘符或磁盘序号猜测，已停止");
    if (p.volume.empty()) throw Refusal(std::string(role) + "：分区没有可访问的卷");
    return p;
}

Roles resolve_roles(const Task& t, System& s, const Options& o) {
    const auto inventory = s.inventory();
    Roles r;
    r.all = inventory;
    if (t.from_medium) {
        if (o.medium_root.empty()) throw Refusal("安装介质：没有指定镜像所在的光盘或 U 盘");
        r.image.volume = s.volume_of_path(o.medium_root);
        r.payload_root = o.medium_root;
    } else {
        r.image = find_role(inventory, "安装载荷所在分区", t.image_partition);
        r.payload_root = r.image.volume;
    }
    if (!t.target_disk.empty()) {   // neither the target nor the boot partition is there yet: what they will be like
        const auto disks = s.disks();
        const auto m = resolve_disk(disks, t.target_disk, r.disk);
        if (m != Match::match) throw Refusal(std::string("要安装到的移动硬盘：") + describe_disk_match(m) + "。不按盘符或磁盘序号猜测，已停止");
        r.layout = plan_portable(r.disk.size);
        r.target.disk = r.boot.disk = r.disk.number;
        r.target.length = static_cast<long long>(r.layout.system_length);
        for (const auto& p : inventory) if (p.disk != r.disk.number && !p.volume.empty() && token(p) != token(r.image)) r.others.push_back(p);
        return r;
    }
    if (t.carve_from.empty()) r.target = find_role(inventory, "Windows 安装分区", t.target_partition);
    else {   // not there yet: what it will be like
        const auto source = find_role(inventory, "要分出空间的分区", t.carve_from);
        r.target.disk = source.disk;
        r.target.style = source.style;
        r.target.gpt_type = source.gpt_type;
        r.target.mbr_type = source.mbr_type;
        r.target.length = static_cast<long long>(t.carve_bytes);
    }
    r.boot = find_role(inventory, "引导分区", t.boot_partition);
    if (!t.keep_partition.empty()) {
        r.keep = find_role(inventory, "要保留的系统分区", t.keep_partition);
        r.has_keep = true;
    }
    for (const auto& p : inventory) {
        const auto id = token(p);
        if (p.volume.empty() || id == token(r.image) || id == token(r.target) || id == token(r.boot) ||
            (r.has_keep && id == token(r.keep))) continue;
        r.others.push_back(p);
    }
    return r;
}

bool same_roles(const Roles& a, const Roles& b) {
    auto same = [](const Partition& x, const Partition& y) { return token(x) == token(y) && lower(x.volume) == lower(y.volume); };
    // The disk number is part of it here: nothing else connects the partitions that were shown to the disk.
    if (token(a.disk) != token(b.disk) || a.disk.number != b.disk.number) return false;
    const auto old = partitions_of(a.disk, a.all), now = partitions_of(b.disk, b.all);
    if (!a.disk.style.empty() && !std::equal(old.begin(), old.end(), now.begin(), now.end(), same)) return false;
    return same(a.image, b.image) && same(a.target, b.target) && same(a.boot, b.boot) &&
           a.has_keep == b.has_keep && (!a.has_keep || same(a.keep, b.keep));
}

// VMware rounds 1-2 (2026-12-13..18): ESP on disk 0, target on a second NVMe disk. A normal
// boot failed with 0xc000000e (also with a DISM install); entering the firmware Boot Manager
// first, or setting efi.quickBoot.enabled = "FALSE" in the .vmx, made it boot. So the firmware's
// quick boot did not initialise the second disk. Real machines may behave alike with fast boot.
// Keep this a hint, not a refusal.
const char* kCrossDiskNote =
    "目标分区与引导分区不在同一块磁盘。部分固件开启快速启动（Fast Boot）时只初始化启动盘，"
    "新系统会报 0xc000000e 无法启动。请在固件设置中关闭快速启动，或改选与引导分区同一磁盘上的分区。";

// Old BIOS layouts: no system partition of its own, what starts the computer sits in the root of the
// Windows partition. Deleting it would leave nothing to come back to after a power cut, so it stays and
// bcdboot updates it at the end. The last four start a Windows XP on another partition.
const std::vector<std::wstring>& boot_files() {
    static const std::vector<std::wstring> names{L"Boot", L"bootmgr", L"BOOTNXT", L"ntldr", L"NTDETECT.COM", L"boot.ini", L"bootfont.bin"};
    return names;
}

bool carving(const Task& t) { return !t.carve_from.empty(); }
bool whole_disk(const Task& t) { return !t.target_disk.empty(); }   // until its partitions have been made
bool boot_on_target(const Task& t) { return !whole_disk(t) && t.boot_partition == t.target_partition; }
// The target is to start the computer, but nothing on it does yet: a freshly partitioned BIOS disk.
bool new_boot_partition(const Task& t) { return boot_on_target(t) && !t.clear_files; }
bool payload_on_target(const Task& t) { return !t.from_medium && t.image_partition == t.target_partition; }

bool has_boot_files(System& s, const std::wstring& root) {
    return s.file_exists(root + L"bootmgr") && s.file_exists(root + L"Boot\\BCD");
}

// What clear = files leaves alone, for messages.
std::string kept_files(const Task& t) {
    return !boot_on_target(t) ? "安装文件" : payload_on_target(t) ? "启动文件和安装文件" : "启动文件";
}

std::string name_of(const Partition& p) {
    return p.letter.empty() ? "磁盘 " + std::to_string(p.disk) + " 分区 " + std::to_string(p.number) : narrow(p.letter);
}

class Checker {
public:
    Checker(const Reporter& report) : report_(report) {}
    void require(bool ok, const std::string& name, const std::string& detail) {
        if (!ok) throw Refusal(name + "：" + detail);
        report_("通过 · " + name + "：" + detail);
    }
    void note(const std::string& text) { report_("提示 · " + text); }
private:
    const Reporter& report_;
};

void check_environment(const Task& t, const Environment& env, const Options& o, Checker& c) {
    c.require(env.arch == "x86" || env.arch == "x64", "运行环境架构", "当前为 " + env.arch);
    c.require(env.firmware == t.firmware, "固件类型", "任务要求 " + t.firmware + "，本机为 " + env.firmware);
    c.require(!env.emulated, "程序版本", env.emulated ? "64 位 Windows 上不能用 32 位安装器，请运行 64 位版本" : "与运行环境一致");
    const auto wrong = architecture_problem(env, t.image_architecture);
    c.require(wrong.empty(), "镜像架构", wrong.empty() ? "镜像 " + t.image_architecture + " 可以在这台电脑上启动" : wrong);
    c.require(t.mode != "replace" || env.winpe || o.prepare_pe, "运行阶段",
              env.winpe ? "WinPE" : o.prepare_pe ? "完整 Windows（重启进入安装环境后才会清空和安装）" : t.mode == "dual" ? "完整 Windows（另装系统允许在此执行）" : t.mode == "portable" ? "完整 Windows（装到移动硬盘允许在此执行）"
                                                      : "覆盖当前系统必须在 WinPE 中执行，当前为完整 Windows");
    // The full Windows copies the files to a disk first, which also survives the medium being removed.
    if (t.from_medium) c.require(env.winpe, "安装介质", env.winpe ? "直接从光盘或 U 盘安装" : "只有在 WinPE 里才能直接从光盘或 U 盘安装");
    if (o.execute) {
        c.require(o.confirm_code == t.confirm_code, "确认码", o.confirm_code == t.confirm_code ? "与任务一致" : "与任务文件不一致");
        c.require(env.elevated, "权限", env.elevated ? "已提升" : "需要管理员权限");
    }
}

void check_roles(const Task& t, const Roles& r, System& s, const Options& o, Checker& c, bool notes = true) {
    const auto target_volume = lower(r.target.volume);
    // parse_task has made sure that sharing the target is only possible with clear = files.
    std::string clash;   // what else the target is used for
    const auto apart = [&](const Partition& p, const char* role) { if (!p.volume.empty() && lower(p.volume) == target_volume) clash = role; };
    if (r.has_keep) apart(r.keep, "要保留的系统所在的分区");
    if (!boot_on_target(t)) apart(r.boot, "引导分区");
    if (!payload_on_target(t)) apart(r.image, t.from_medium ? "安装介质本身" : "安装文件所在的分区");
    c.require(clash.empty(), "角色冲突", !clash.empty() ? "目标分区就是" + clash + "，不能清空。请另选一个目标分区" :
              carving(t) ? "目标是新建的分区，不占用现有分区" : t.clear_files ? kept_files(t) + "就在目标分区，清空时保留" : new_boot_partition(t) ? "目标分区与载荷互不相同，启动文件也会写到目标分区" : "目标分区与载荷、引导、保留分区互不相同");
    if (t.clear_files) {
        c.require(r.target.filesystem == "NTFS", "目标文件系统", "要求 NTFS，当前为 " + (r.target.filesystem.empty() ? std::string("未知") : r.target.filesystem));
    }

    auto in_use = s.volumes_in_use();
    for (const auto& file : {o.task_path, o.medium_file}) if (!file.empty()) in_use.push_back(s.volume_of_path(file));
    bool busy = false;
    for (const auto& v : in_use) busy = busy || (!v.empty() && lower(v) == target_volume);
    if (o.prepare_pe) {
        const auto running = lower(s.environment().windows_volume);
        c.require(!running.empty() && running == target_volume, "覆盖目标", "必须是当前正在运行的 Windows 分区");
    } else if (!carving(t)) c.require(!busy, "目标未被占用", busy ? "目标分区正被运行中的系统、本程序、任务文件或镜像使用" : "目标分区不是运行中的系统卷");

    if (t.firmware == "uefi") {
        c.require(r.target.style == "GPT", "目标磁盘分区表", "UEFI 安装要求 GPT，当前为 " + r.target.style);
        c.require(upper(r.target.gpt_type) == kGptBasicData, "目标分区类型", "要求基本数据分区");
        c.require(r.boot.style == "GPT" && upper(r.boot.gpt_type) == kGptEsp, "引导分区类型", "要求 EFI 系统分区");
        c.require(r.boot.filesystem == "FAT32", "引导分区文件系统", "要求 FAT32，当前为 " + (r.boot.filesystem.empty() ? std::string("未知") : r.boot.filesystem));
    } else {
        c.require(r.target.style == "MBR", "目标磁盘分区表", "Legacy BIOS 安装要求 MBR，当前为 " + r.target.style);
        c.require(r.target.mbr_type == 0x07, "目标分区类型", "要求 NTFS/IFS（0x07）分区");
        c.require(r.boot.style == "MBR" && r.boot.mbr_active, "引导分区类型", "要求活动的 MBR 主分区");
        c.require(r.boot.filesystem == "NTFS" || r.boot.filesystem == "FAT32", "引导分区文件系统",
                  "要求 NTFS 或 FAT32，当前为 " + (r.boot.filesystem.empty() ? std::string("未知") : r.boot.filesystem));
        // Being marked active does not make it the one that is used. Only administrators can look inside \\Boot.
        if (new_boot_partition(t)) {
            // Formatting would take the boot menu with it: a power cut right after could not be recovered from.
            const bool empty = without_boot_files(s, r.boot.volume);
            c.require(s.environment().winpe && empty, "启动文件", s.environment().winpe && empty ? "目标分区还没有启动文件，会新建"
                      : "启动文件就在目标分区，不能格式化，应当使用 target.clear = files");
        } else if (boot_on_target(t) && s.environment().elevated)
            c.require(has_boot_files(s, r.boot.volume), "启动文件", has_boot_files(s, r.boot.volume) ? "目标分区里有 bootmgr 和 \\Boot\\BCD"
                      : "目标分区是活动分区，但里面没有 bootmgr 或 \\Boot\\BCD。电脑可能从另一块硬盘启动，请改选引导分区");
    }
    const auto gib = [](unsigned long long b) { return std::to_string(b / (1024ull * 1024 * 1024)) + " GiB"; };
    c.require(static_cast<unsigned long long>(r.target.length) >= t.required_bytes, "目标容量",
              "分区 " + gib(static_cast<unsigned long long>(r.target.length)) + "，需要 " + gib(t.required_bytes));
    if (notes && r.target.disk != r.boot.disk) c.note(kCrossDiskNote);
}

// Before a whole disk is cleared: is it one that may be?
void check_portable(const Roles& r, const Task& t, System& s, const Options& o, Checker& c, bool notes = true) {
    auto in_use = s.volumes_in_use();
    in_use.push_back(s.environment().windows_volume);
    in_use.push_back(s.boot_volume());
    in_use.push_back(r.image.volume);
    for (const auto& path : {o.task_path, o.medium_file, s.boot_medium()}) if (!path.empty()) in_use.push_back(s.volume_of_path(path));
    const auto why = portable_disk_problem(r.disk, r.all, in_use, t.required_bytes);
    c.require(why.empty(), "移动硬盘", disk_name(r.disk) + (why.empty() ? " 是 USB 硬盘，可以整块清空" : "：" + why));
    const auto on_disk = partitions_of(r.disk, r.all);
    for (const auto& p : on_disk) {
        if (p.volume.empty()) continue;
        const auto state = s.encryption(p);
        // Unlocked is fine: the user can look inside, and everything on the disk goes anyway.
        if (state == Encryption::locked || (is_encrypted(state) && p.filesystem.empty()))
            throw Refusal("BitLocker：" + name_of(p) + " 已加密并锁定，看不到里面有什么，不能清空。请先在「此电脑」中双击它，用密码或恢复密钥解锁，然后重试");
    }
    if (!notes) return;
    c.note("会清空整块 " + disk_name(r.disk) + "，现有内容：" + disk_contents(on_disk));
    c.note("只改动这块移动硬盘，电脑自己的硬盘和启动菜单都不动");
    if (r.disk.removable) c.note("这是 U 盘一类的可移动介质。用它启动过以后，电脑可能要按启动菜单键才能进自己的 Windows；进去一次就恢复");
}

std::string gib1(unsigned long long b) {   // one decimal
    const auto tenths = (b * 10 + (1ULL << 29)) >> 30;
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " GiB";
}

// Is there room for the new partition behind the running Windows, and does that leave it enough?
CarvePlan check_carve(const Task& t, const Roles& r, System& s, Checker& c, bool notes = true) {
    const auto& source = r.keep;   // parse_task: carve_from is the kept system
    const auto name = name_of(source);
    const auto env = s.environment();
    c.require(!env.winpe && lower(source.volume) == lower(env.windows_volume), "分出空间的分区",
              env.winpe ? "只能在完整的 Windows 里分出空间" : "必须是当前正在运行的 Windows 分区");
    c.require(!env.on_battery, "电源", env.on_battery ? "现在用的是电池。缩小 " + name + " 时断电会损坏原系统，请接上电源再试" : "没有在用电池");
    c.require(source.filesystem == "NTFS", "分出空间的文件系统", "要求 NTFS，当前为 " + (source.filesystem.empty() ? std::string("未知") : source.filesystem));
    const auto space = s.carve_space(source);
    c.require(space.problem.empty(), "分出空间", space.problem.empty() ? "可以在 " + name + " 后面新建分区" : space.problem);
    const auto length = static_cast<unsigned long long>(source.length);
    // Files to be copied to it later do not count as free. The installation files are already there.
    const auto drivers = t.copy_drivers && token(r.image) == token(source) ? s.driver_packages().bytes : 0;
    const auto free = s.free_bytes(source.volume), free_after = free > drivers ? free - drivers : 0;
    const auto limit = carve_limit_gib(space, free_after);
    if (space.gap + length <= t.carve_bytes) throw Refusal("可分出的空间：最多 " + std::to_string(limit) + " GiB，需要 " + gib1(t.carve_bytes));
    const auto plan = plan_carve(source, space.gap, t.carve_bytes);
    if (plan.shrink) {
        c.require(plan.shrink <= space.shrink, "可分出的空间", plan.shrink <= space.shrink
                  ? "需要 " + gib1(plan.shrink) + "，Windows 最多能让出 " + gib1(space.shrink)
                  : "最多 " + std::to_string(limit) + " GiB，需要 " + gib1(t.carve_bytes) + "。" + name + " 末尾有不能移动的文件时会这样，"
                    "可以先关闭休眠（管理员运行 powercfg /h off）、删除系统还原点，重启后再试");
        c.require(plan.shrink + kCarveReserve <= free_after, "给原系统留的空间", name + " 分出后还剩 " +
                  gib1(free_after > plan.shrink ? free_after - plan.shrink : 0) + " 可用，至少要留 " + gib1(kCarveReserve));
    }
    if (notes) {
        if (space.gap >= (1ULL << 30)) c.note(name + " 后面已有 " + gib1(space.gap) + " 未分配空间，先用它");
        c.note((plan.shrink ? name + " 会从 " + gib1(length) + " 缩小到 " + gib1(plan.source_length) : name + " 不用缩小") +
               "，后面新建 " + gib1(plan.length) + " 的分区。" + name + " 里的系统和文件都保留");
        if (plan.shrink) c.note("缩小 " + name + " 之前，请先保存并关闭其他程序");
    }
    return plan;
}

// bcdboot replaces the boot manager and edits the BCD on the shared boot partition. BitLocker with
// a TPM measures both, so a protected Windows may ask for its recovery key on the next start.
// Suspending protection first avoids that. An encrypted target is only wiped when the task says so
// and it is unlocked; formatting then removes the encryption, which run_install verifies.
void check_encryption(const Task& t, const Roles& r, System& s, const Options& o, Checker& c, bool notes) {
    auto known = [&](const Partition& p, const char* role) {
        const auto e = s.encryption(p);
        if (e == Encryption::unknown) {
            const auto text = std::string(role) + "：读不到加密状态，需要管理员权限";
            if (o.execute) throw Refusal("BitLocker：" + text);
            if (notes) c.note("BitLocker · " + text + "。执行前会再次检查");
        }
        return e;
    };
    const auto target = carving(t) ? Encryption::none : known(r.target, "目标分区");
    if (const auto why = target_encryption_problem(r.target, target, t.allow_encrypted); !why.empty())
        throw Refusal("BitLocker：" + why + (t.mode == "dual" && target_encryption_problem(r.target, target, true).empty()
                      ? "。不需要里面的内容时，也可以在任务的 [target] 中写 allow_encrypted = yes 直接清空" : ""));
    Encryption keep = Encryption::none;
    if (r.has_keep) {
        keep = known(r.keep, "要保留的系统");
        if (const auto why = carving(t) ? carve_encryption_problem(r.keep, keep) : keep_encryption_problem(r.keep, keep); !why.empty())
            throw Refusal("BitLocker：" + why);
    }
    if (!t.from_medium && s.encryption(r.image) == Encryption::locked)
        throw Refusal("BitLocker：安装文件所在分区 " + name_of(r.image) + " 已锁定，请先解锁");
    if (o.prepare_pe && s.encryption(r.image) != Encryption::none)   // neither the boot manager nor WinPE could read it
        throw Refusal("BitLocker：安装文件所在分区 " + name_of(r.image) + " 已加密或读不到加密状态，重启后无法读取");
    if (target != Encryption::unknown && keep != Encryption::unknown)
        c.require(true, "BitLocker", std::string(carving(t) ? "目标是新分区" : is_encrypted(target) ? "目标分区已加密、已解锁，可以直接清空" : "目标分区未加密") +
                                     (!r.has_keep ? "" : keep == Encryption::suspended ? "；原系统已暂停保护" : "；要保留的系统未加密"));
    if (!notes) return;
    if (is_encrypted(target))
        c.note("目标分区 " + name_of(r.target) + " 已加密，里面的内容会全部清空，加密也会一起去掉，不用先解密");
    if (keep == Encryption::suspended)
        c.note("原系统的 BitLocker 已暂停，期间其他系统能直接读取它的分区。请确认手里有恢复密钥；装好后尽快进一次原系统，保护一般会自动恢复，请检查一下");
    std::string others;
    for (const auto& p : r.others) {
        const auto e = s.encryption(p);
        if (e == Encryption::active || e == Encryption::locked) others += (others.empty() ? "" : "、") + name_of(p);
    }
    if (!others.empty())
        c.note("其他分区开启了 BitLocker：" + others + "。如果其中有另一套 Windows 共用这个引导分区，它下次启动可能要求恢复密钥，请先暂停它的保护");
}

// The payload: one file, or all parts of a split image.
std::vector<std::wstring> payload_files(const Task& t, const Roles& r) {
    return part_paths(r.payload_root + widen(t.image_path.substr(1)), static_cast<unsigned>(t.more_parts.size() + 1));
}

std::vector<ImagePart> payload_parts(const Task& t) {
    std::vector<ImagePart> all{{t.image_size, t.image_sha256}};
    all.insert(all.end(), t.more_parts.begin(), t.more_parts.end());
    return all;
}

void check_image(const Task& t, const Roles& r, System& s, const Reporter& report, Checker& c) {
    const auto files = payload_files(t, r);
    const auto parts = payload_parts(t);
    const bool split = parts.size() > 1;
    const auto name = [&](size_t i) { return narrow(part_path(widen(t.image_path), static_cast<unsigned>(i + 1))); };
    const auto of = [&](size_t i) { return split ? name(i) + "：" : std::string(); };   // which file a line is about
    std::vector<unsigned long long> sizes;
    unsigned long long total = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        if (!s.file_exists(files[i])) c.require(false, "安装载荷", (t.from_medium ? "安装介质里没有 " : "载荷分区里没有 ") + name(i));
        const auto size = s.file_size(files[i]);
        if (size != parts[i].size) c.require(false, "载荷大小", of(i) + std::to_string(size) + " 字节，任务记录 " + std::to_string(parts[i].size));
        sizes.push_back(size);
        total += size;
    }
    c.require(true, "安装载荷", (t.from_medium ? "在安装介质里找到 " : "在载荷分区找到 ") + t.image_path + (split ? " 等 " + std::to_string(files.size()) + " 个分卷" : ""));
    c.require(true, "载荷大小", std::to_string(total) + " 字节" + (split ? "（全部分卷）" : "") + "，与任务一致");
    const auto header = s.wim_header(files[0]);
    c.require(header.valid, "WIM 文件头", header.valid ? "格式受支持" : "不是受支持的 WIM/ESD/SWM");
    c.require(header.part == 1 && header.parts == files.size(), "镜像分卷",
              header.part != 1 ? name(0) + " 是第 " + std::to_string(header.part) + " 个分卷，任务里要写第一个" :
              header.parts == 1 ? (split ? "镜像只有一个文件，任务记录 " + std::to_string(files.size()) + " 个分卷" : "单个文件") : "一共 " + std::to_string(header.parts) + " 个，任务记录 " + std::to_string(files.size()) + " 个");
    for (size_t i = 1; i < files.size(); ++i) {
        const auto why = part_problem(header, s.wim_header(files[i]), static_cast<unsigned>(i + 1));
        if (!why.empty()) c.require(false, "镜像分卷", name(i) + " " + why);
    }
    c.require(t.image_index <= header.image_count, "镜像索引",
              "索引 " + std::to_string(t.image_index) + "，文件包含 " + std::to_string(header.image_count) + " 个");
    // With the component that applies it later: a compression this Windows cannot read must not
    // show up only after the target has been formatted.
    const auto unreadable = s.image_problem(files);
    c.require(unreadable.empty(), "打开镜像", unreadable.empty() ? "本机的安装组件能读取这个镜像" : unreadable);
    report("正在计算载荷 SHA-256，大文件需要数分钟……");
    int shown = -1;
    const Progress progress = [&](int percent) {
        if (percent / 25 != shown) { shown = percent / 25; report("  校验进度 " + std::to_string(percent) + "%"); }
    };
    for (size_t i = 0; i < files.size(); ++i)
        if (s.sha256(files[i], part_progress(sizes, i, progress)) != parts[i].sha256)
            c.require(false, "载荷摘要", of(i) + "SHA-256 与任务不一致，载荷可能被替换或损坏");
    c.require(true, "载荷摘要", split ? "全部分卷的 SHA-256 一致" : "SHA-256 一致");
}

std::string mib(unsigned long long b) { return std::to_string((b + (1 << 20) - 1) >> 20) + " MB"; }

// Drivers of the running Windows: they are copied before the target is touched, and in WinPE they
// must already be there.
void check_drivers(const Task& t, const Roles& r, System& s, const Options& o, const Environment& env, Checker& c) {
    if (!t.copy_drivers) return;
    if (env.winpe) {
        const auto n = s.exported_drivers(r.image.volume + driver_folder(t));
        if (n == 0 && o.old_system_gone) c.note("找不到导出的驱动，这次不带驱动继续安装");
        else c.require(n > 0, "驱动", n ? "已导出 " + std::to_string(n) + " 个" : "找不到从原系统导出的驱动");
        return;
    }
    c.require(env.arch == t.image_architecture, "驱动", env.arch == t.image_architecture ? "新系统与当前系统都是 " + env.arch
              : "当前系统是 " + env.arch + "，镜像是 " + t.image_architecture + "，驱动不能通用。请取消带上驱动");
    const auto d = s.driver_packages();
    c.require(d.count > 0, "驱动数量", d.count ? "当前系统有 " + std::to_string(d.count) + " 个第三方驱动，共 " + mib(d.bytes)
              : "当前系统没有第三方驱动，请取消带上驱动");
    const auto free = s.free_bytes(r.image.volume), need = d.bytes + (1ULL << 30);
    c.require(free >= need, "驱动暂存空间", "安装文件所在分区需要 " + mib(need) + "，可用 " + mib(free));
}

RegistryValue dword(const wchar_t* subkey, const wchar_t* name) {
    RegistryValue v;
    v.subkey = subkey;
    v.name = name;
    v.dword = 1;
    return v;
}

// Clears the disk, creates the two partitions and makes the task and the roles point at them. The boot
// partition is formatted here as well. Throws NothingWritten when the disk could not be had.
void rebuild(Task& t, Roles& r, System& s, const Options& o, const std::function<void(const std::string&)>& log) {
    log("开始 · 清空 " + disk_name(r.disk) + " 并重新分区");
    const auto guid = s.rebuild_disk(r.disk, r.layout);
    const auto image_volume = lower(r.image.volume);
    Partition boot, system;
    if (const auto why = verify_portable(s.inventory(), guid, r.layout, boot, system); !why.empty()) throw std::runtime_error("核对没有通过：" + why);
    s.format_fat32(boot.volume);
    t.boot_partition = token(boot);
    t.target_partition = token(system);
    t.target_disk.clear();
    r = resolve_roles(t, s, o);
    r.target.gpt_type = kGptBasicData;   // what it becomes as soon as it is formatted
    if (lower(r.image.volume) != image_volume) throw std::runtime_error("核对没有通过：安装文件所在的卷变了");
    const Reporter quiet = [](const std::string&) {};
    Checker c(quiet);
    check_roles(t, r, s, o, c, /*notes=*/false);   // the full set of rules for a target, now that there is one
    log("完成 · 重新分区：启动分区 " + gib1(static_cast<unsigned long long>(boot.length)) + "，系统分区 " + gib1(static_cast<unsigned long long>(system.length)));
}

// For the message after a failed attempt: what the disk looks like now and how to go on.
std::string carve_state(const Roles& before, const CarvePlan& plan, System& s) {
    const auto name = name_of(before.keep);
    try {
        bool shrunk = false, created = false;
        for (const auto& p : s.inventory()) {
            if (p.disk != before.keep.disk) continue;
            if (p.id == before.keep.id) shrunk = p.length < before.keep.length;
            else created = created || (static_cast<unsigned long long>(p.offset) == plan.offset &&
                std::none_of(before.all.begin(), before.all.end(), [&](const Partition& b) { return b.id == p.id && b.offset == p.offset; }));
        }
        if (created) return name + " 后面已经建好新分区。重试时在列表里选它作为目标就行，不用再分空间";
        if (shrunk) return name + " 已经缩小，让出的空间还没有建分区。再演练一次会直接用它；不想装了，可以在「磁盘管理」里用「扩展卷」还给 " + name;
        return "分区没有改动";
    } catch (const std::exception&) { return "读不到分区的当前状态，请打开「磁盘管理」查看"; }
}

// Shrinks the running Windows' partition if needed, creates the target behind it and makes the task and
// the roles point at the partitions as they are from now on. Throws when anything is not as planned.
void carve(Task& t, Roles& r, const CarvePlan& plan, System& s, const Options& o, const std::function<void(const std::string&)>& log) {
    const auto before = r;
    const auto name = name_of(before.keep);
    const auto expect = [](const std::string& problem) { if (!problem.empty()) throw std::runtime_error("核对没有通过：" + problem); };
    Partition source = before.keep, created;
    if (plan.shrink) {
        log("开始 · 把 " + name + " 缩小 " + gib1(plan.shrink) + "。可能要几分钟，需要移动文件时会更久，请不要关机");
        s.shrink_partition(before.keep, plan.source_length, [&](const std::string& line) { log("  " + line); });
        expect(verify_carve(before.all, s.inventory(), before.keep, plan, source, nullptr));
        log("完成 · " + name + " 现在是 " + gib1(static_cast<unsigned long long>(source.length)));
    }
    log("开始 · 新建 " + gib1(plan.length) + " 的分区");
    s.create_partition(source, plan.offset, plan.length);
    expect(verify_carve(before.all, s.inventory(), before.keep, plan, source, &created));

    // The size is part of an identity, so everything that lives on the shrunk partition has a new one.
    for (auto* role : {&t.image_partition, &t.boot_partition, &t.keep_partition}) if (*role == t.carve_from) *role = token(source);
    t.target_partition = token(created);
    t.carve_from.clear();
    r = resolve_roles(t, s, o);
    if (lower(r.image.volume) != lower(before.image.volume) || lower(r.boot.volume) != lower(before.boot.volume) || lower(r.keep.volume) != lower(before.keep.volume))
        throw std::runtime_error("核对没有通过：载荷、引导或原系统的卷变了");
    const Reporter quiet = [](const std::string&) {};
    Checker c(quiet);
    check_roles(t, r, s, o, c, /*notes=*/false);   // the full set of rules for a target, now that there is one
    log("完成 · 新建分区：磁盘 " + std::to_string(created.disk) + " 分区 " + std::to_string(created.number) + "，其他分区没有变化");
}

}  // namespace

const char* const kPortableNote =
    "在别的电脑上用它之前，先把那台电脑的 Windows 完全关机：按住 Shift 再点「关机」，不要休眠。"
    "否则在移动系统里改动那台电脑硬盘上的文件，可能会丢失或损坏";

// Windows Setup (setup.exe) checks TPM 2.0, Secure Boot, RAM, storage and CPU.
// jy_install applies the image directly and never runs setup.exe, so these keys
// only matter later: in-place upgrades and repair installs started inside the
// new system. They cannot add missing CPU instructions (e.g. POPCNT/SSE4.2
// required by 24H2+); such a machine still cannot run the system.
std::vector<std::pair<std::wstring, std::vector<RegistryValue>>> win11_bypass_values() {
    RegistryValue hwreq;
    hwreq.subkey = L"Microsoft\\Windows NT\\CurrentVersion\\AppCompatFlags\\HwReqChk";
    hwreq.name = L"HwReqChkVars";
    hwreq.type = RegistryValue::Type::multi_sz;
    hwreq.strings = {L"SQ_SecureBootCapable=TRUE", L"SQ_SecureBootEnabled=TRUE", L"SQ_TpmVersion=2", L"SQ_RamMB=8192"};
    return {
        {L"Windows\\System32\\config\\SYSTEM",
         {dword(L"Setup\\LabConfig", L"BypassTPMCheck"), dword(L"Setup\\LabConfig", L"BypassSecureBootCheck"),
          dword(L"Setup\\LabConfig", L"BypassRAMCheck"), dword(L"Setup\\LabConfig", L"BypassStorageCheck"),
          dword(L"Setup\\LabConfig", L"BypassCPUCheck"),
          dword(L"Setup\\MoSetup", L"AllowUpgradesWithUnsupportedTPMOrCPU")}},
        {L"Windows\\System32\\config\\SOFTWARE", {hwreq}},
    };
}

// Home editions have no "Manage BitLocker" page, so also give the command, which works on every edition.
std::string or_command(const Partition& p, const std::string& command) {
    return p.letter.empty() ? "" : "（或以管理员身份运行 manage-bde " + command + " " + narrow(p.letter) + "）";
}

std::string revocation_list_date(const std::string& file) {
    // The first UTCTime (tag 17, 13 characters) is the list's own date, the certificates come after it.
    const auto at = file.find("\x17\x0D");
    if (file.empty() || file[0] != '\x30' || at == std::string::npos || at + 15 > file.size()) return {};
    const auto date = file.substr(at + 2, 13);
    return date.find_first_not_of("0123456789") == 12 && date[12] == 'Z' ? date : std::string{};
}

bool without_boot_files(System& s, const std::wstring& root) {
    if (s.file_exists(root + L"Boot\\BCD")) return false;   // \\Boot itself is a folder, the other names are files
    return std::none_of(boot_files().begin(), boot_files().end(), [&](const std::wstring& name) { return s.file_exists(root + name); });
}

bool is_encrypted(Encryption state) { return state != Encryption::none && state != Encryption::unknown; }

std::string target_encryption_problem(const Partition& target, Encryption state, bool allow_encrypted) {
    if (!is_encrypted(state)) return {};
    // `active` also stands for "encrypted, details unavailable", so being unlocked needs its own proof:
    // Windows can read the file system.
    if (state == Encryption::locked || target.filesystem.empty())
        return "目标分区 " + name_of(target) + " 已加密并锁定，看不到里面有什么，不能清空。请先在「此电脑」中双击它，用密码或恢复密钥解锁，然后重试";
    if (allow_encrypted) return {};
    // Windows 11 encrypts its own partition without asking, so the user may not know.
    return "目标分区 " + name_of(target) + " 已加密（可能是上面的 Windows 自动开启的）。请先在「管理 BitLocker」中关闭它的 BitLocker" +
           or_command(target, "-off") + "，等解密完成后重试";
}

std::string keep_encryption_problem(const Partition& keep, Encryption state) {
    if (state != Encryption::active && state != Encryption::locked) return {};
    return "要保留的系统 " + name_of(keep) + " 开启了 BitLocker。安装会修改启动文件，原系统下次启动可能要求恢复密钥。"
           "请先保存恢复密钥，再在「管理 BitLocker」中暂停保护" + or_command(keep, "-protectors -disable") + "，然后重试";
}

// Measured with Windows' own Resize-Partition: while an encrypted volume is being shrunk, most writes fail
// with "disk full" and what was being saved is left truncated. Without encryption none failed. Suspending
// protection does not help, the volume stays encrypted. The user decided: decrypt first, even when
// unallocated space alone would do.
std::string carve_encryption_problem(const Partition& source, Encryption state) {
    if (!is_encrypted(state)) return {};
    return name_of(source) + " 有 BitLocker 加密，必须先进行解密再分出空间安装。"   // the user's own wording
           "请在「管理 BitLocker」中关闭，或在设置中关闭系统加密，在解密完成后重试";
}

std::wstring driver_folder(const Task& t) { return L"JY\\drivers\\" + widen(t.id) + L"\\"; }

int exit_code(Outcome outcome) {
    switch (outcome) {
    case Outcome::rehearsed:
    case Outcome::prepared:
    case Outcome::installed: return 0;
    case Outcome::refused: return 2;
    case Outcome::failed: return 3;
    }
    return 1;
}

Result run_install(const Task& task, System& s, const Options& o, const Reporter& report) {
    Task t = task;   // creating the target gives it its partition
    const bool carved = carving(t), portable = whole_disk(t);
    // Explorer offers to format whatever gets a drive letter without having a file system. So such a target,
    // new or left over from an attempt that was cut off, is formatted through its volume and mounted afterwards.
    bool mount_late = carved || portable;
    CarvePlan plan;
    Checker c(report);
    Roles roles;
    std::wstring log_path;
    auto log = [&](const std::string& line) {
        report(line);
        if (!log_path.empty()) {
            try { s.append_log(log_path, line); } catch (...) { report("（日志写入失败，继续显示在控制台）"); }
        }
    };

    // ---------- Phase 1: read-only checks ----------
    try {
        if (o.prepare_pe && (o.execute || t.mode != "replace")) throw Refusal("准备安装环境只用于覆盖当前系统的演练");
        report("任务 " + t.id + " · 模式 " + (t.mode == "dual" ? "保留原系统，安装第二个系统" : portable ? "安装到移动硬盘" : "覆盖当前系统") +
               " · " + (o.execute ? "执行" : "演练（不写入）"));
        check_environment(t, s.environment(), o, c);
        roles = resolve_roles(t, s, o);
        if (portable) {
            report("通过 · 硬盘身份：要安装到的移动硬盘唯一匹配");
            check_portable(roles, t, s, o, c);
        } else {
            report("通过 · 分区身份：" + std::string(t.from_medium ? "" : "载荷、") + "目标、引导" + std::string(roles.has_keep ? "、保留系统" : "") + "均唯一匹配");
            check_roles(t, roles, s, o, c);
            check_encryption(t, roles, s, o, c, true);
        }
        check_drivers(t, roles, s, o, s.environment(), c);
        if (carved) plan = check_carve(t, roles, s, c);
        check_image(t, roles, s, report, c);
    } catch (const Refusal& e) {
        report("停止 · " + std::string(e.what()));
        report("未对任何磁盘执行写入。");
        return {Outcome::refused, e.what()};
    } catch (const std::exception& e) {
        report("停止 · 检查过程出错：" + std::string(e.what()));
        report("未对任何磁盘执行写入。");
        return {Outcome::refused, e.what()};
    }

    if (!o.execute) {
        report(std::string("演练完成：全部检查通过。") + (carved || portable ? "未改动分区、" : "") + "未格式化、未写入镜像、未修改引导。");
        report(std::string("将会执行：") + (plan.shrink ? "缩小 " + name_of(roles.keep) + " → " : "") + (carved ? "新建分区 → " : "") + (o.prepare_pe ? "制作安装环境 → 重启 → " : "") + (portable ? "清空整块 " + disk_name(roles.disk) + "，新建启动分区和系统分区" : t.clear_files ? "删除目标分区上除" + kept_files(t) + "以外的全部内容" : "格式化目标分区为 NTFS") + " → 应用索引 " + std::to_string(t.image_index) +
               (t.bypass_win11_checks ? " → 写入跳过 Win11 硬件限制的离线注册表设置" : "") +
               (portable ? std::string(" → 设为可以在不同电脑上使用，") + (t.local_disks ? "启动后显示电脑自己的硬盘" : "启动后不显示电脑自己的硬盘") : "") +
               (t.copy_drivers ? " → 装入当前系统的驱动" : "") +
               " → 用 bcdboot 配置" + (t.firmware == "uefi" ? " UEFI " : " BIOS ") + "启动" +
               (t.mode == "dual" ? "（保留现有默认启动项）" : "") +
               (t.boot_menu == "legacy" ? " → 启动菜单设为传统模式" : "") +
               (t.boot_name.empty() ? "" : " → 启动菜单中新系统显示为「" + t.boot_name + "」") +
               (t.boot_locale.empty() ? "" : " → 启动菜单语言设为 " + t.boot_locale));
        return {Outcome::rehearsed, {}};
    }

    // ---------- Phase 2: re-verify right before the first destructive step ----------
    std::wstring target_root, boot_root;
    // Exported here, so also removed here, however this ends. WinPE keeps them until it is finished.
    struct Drivers {
        System& s;
        std::wstring root;
        ~Drivers() { if (!root.empty()) try { s.remove_drivers(root); } catch (const std::exception&) {} }
    } drivers{s, {}};
    try {
        log_path = (t.from_medium ? o.medium_logs : roles.image.volume + L"JY\\logs\\") + widen(t.id) + L".log";
        s.append_log(log_path, "JY install task " + t.id + " started");
        if (t.copy_drivers && !s.environment().winpe) {
            // While the old system is still complete: when this fails, nothing has been lost.
            log("开始 · 从当前系统导出驱动");
            drivers.root = s.mount_root(roles.image);
            s.remove_drivers(drivers.root);   // left from an attempt that was cut off
            int shown = -1;
            s.export_drivers(drivers.root + driver_folder(t), [&](int percent) {
                if (percent / 25 != shown) { shown = percent / 25; log("  导出进度 " + std::to_string(percent) + "%"); }
            });
            log("完成 · 从当前系统导出驱动（" + std::to_string(s.exported_drivers(drivers.root + driver_folder(t))) + " 个）");
        }
        const auto again = resolve_roles(t, s, o);
        if (!same_roles(roles, again)) throw Refusal("写入前复核：分区身份或卷在检查后发生变化");
        if (portable) check_portable(again, t, s, o, c, /*notes=*/false);
        else {
            check_roles(t, again, s, o, c, /*notes=*/false);   // the hint was already shown; logged once below
            check_encryption(t, again, s, o, c, /*notes=*/false);
        }
        if (portable) {
            log("通过 · 写入前复核：" + disk_name(roles.disk) + " 没有变化");
        } else if (carved) {
            const auto now = check_carve(t, again, s, c, /*notes=*/false);
            if (now.offset != plan.offset || now.source_length != plan.source_length) throw Refusal("写入前复核：原系统后面的空间在检查后发生变化");
            roles.all = again.all;
            log("通过 · 写入前复核：身份和空间未变化");
        } else {
            mount_late = !t.clear_files && roles.target.filesystem.empty();
            target_root = mount_late ? roles.target.volume : s.mount_root(roles.target);
            boot_root = s.mount_root(roles.boot);
            log("通过 · 写入前复核：身份未变化；目标 " + narrow(target_root) + "，引导 " + narrow(boot_root));
        }
    } catch (const std::exception& e) {
        log("停止 · " + std::string(e.what()));
        log(portable ? "移动硬盘还没有改动。" : carved ? "分区还没有改动。" : "目标分区还没有改动。");
        return {Outcome::refused, e.what()};
    }

    // ---------- Phase 3: writes ----------
    // How to go on after a failed attempt. The computer itself is as it was.
    const bool removable = portable && roles.disk.removable;   // afterwards the roles only know the partitions
    const std::string portable_again = "电脑自己的硬盘没有改动。移动硬盘上原来的内容已经清空，重新演练一次就可以再装";
    if (portable) {
        try {
            rebuild(t, roles, s, o, log);
            target_root = roles.target.volume;
            boot_root = s.mount_root(roles.boot);
        } catch (const NothingWritten& e) {
            log("停止 · " + std::string(e.what()));
            log("移动硬盘还没有改动。");
            return {Outcome::refused, e.what()};
        } catch (const std::exception& e) {
            log("失败 · 清空移动硬盘并分区：" + std::string(e.what()));
            log(portable_again + "。");
            return {Outcome::failed, "清空移动硬盘并分区：" + std::string(e.what()) + "。\n\n" + portable_again};
        }
    }
    if (carved) {
        const auto before = roles;
        try {
            carve(t, roles, plan, s, o, log);
            target_root = roles.target.volume;
            boot_root = s.mount_root(roles.boot);
        } catch (const std::exception& e) {
            log("失败 · 分出空间：" + std::string(e.what()));
            const auto state = carve_state(before, plan, s) + "。原来的系统和文件都在，启动菜单没有改动";
            log(state);
            return {Outcome::failed, "分出空间：" + std::string(e.what()) + "。\n\n" + state};
        }
    }
    if (o.before_write) {
        try { o.before_write(boot_root); }
        catch (const std::exception& e) { log(std::string("警告 · 没能登记断电后重试：") + e.what()); }
    }
    // Logs are kept on the payload partition. A medium has none, and WinPE forgets everything when it ends.
    const std::string log_place = t.from_medium ? "目标分区" : "载荷分区";
    bool target_usable = false;
    auto keep_log = [&] {
        if (!t.from_medium || !target_usable) return;
        try { s.copy_file(log_path, target_root + L"JY\\logs\\" + widen(t.id) + L".log", [](int) {}); }
        catch (const std::exception& e) { report(std::string("警告 · 日志没有复制到新系统：") + e.what()); }
    };
    std::string step;
    try {
        if (roles.target.disk != roles.boot.disk) log(std::string("提示 · ") + kCrossDiskNote);
        step = t.clear_files ? "清空目标分区（保留" + kept_files(t) + "）" : "格式化目标分区";
        const auto kept_boot = boot_on_target(t) ? boot_files() : std::vector<std::wstring>{};
        log("开始 · " + step);
        if (t.clear_files) {
            auto keep = kept_boot;
            if (payload_on_target(t)) keep.insert(keep.begin(), L"JY");
            const auto n = s.clear_files(target_root, keep, widen(t.target_label), [&](unsigned long long done) { log("  已删除 " + std::to_string(done) + " 项"); });
            const auto files = payload_files(t, roles);
            const auto parts = payload_parts(t);
            for (size_t i = 0; i < files.size(); ++i)
                if (!s.file_exists(files[i]) || s.file_size(files[i]) != parts[i].size) throw std::runtime_error("清空后找不到完整的安装文件");
            if (boot_on_target(t) && !has_boot_files(s, target_root)) throw std::runtime_error("清空后找不到启动文件");
            log("  共删除 " + std::to_string(n) + " 项");
        } else s.format_ntfs(target_root, widen(t.target_label));
        if (portable) s.reveal_partition(roles.target);
        Partition after;
        if (resolve(s.inventory(), t.target_partition, after) != Match::match || lower(after.volume) != lower(roles.target.volume))
            throw std::runtime_error("清空后目标分区身份不一致");
        // A new partition can lie exactly where an encrypted one used to be.
        if ((t.allow_encrypted || carved || portable) && s.encryption(after) != Encryption::none)
            throw std::runtime_error("格式化后目标分区仍处于加密状态，不能继续安装");
        if (portable && upper(after.gpt_type) != kGptBasicData) throw std::runtime_error("系统分区的类型没有改过来");
        log("完成 · " + step);
        if (mount_late) {
            target_root = s.mount_root(roles.target);
            log("目标分区临时使用盘符 " + narrow(target_root) + "，引导 " + narrow(boot_root));
        }

        target_usable = true;

        step = "应用镜像";
        log("开始 · " + step + " 索引 " + std::to_string(t.image_index));
        int shown = -1;
        // A captured custom image can carry its own \\Boot, which knows nothing of this computer.
        // Neither a disc nor the RAM disk of WinPE has room for temporary files; the target does.
        s.apply_image(payload_files(t, roles), t.image_index, target_root, (t.from_medium ? target_root : roles.image.volume) + L"JY\\scratch\\", kept_boot,
                      [&](int percent) {
                          if (percent / 10 != shown) { shown = percent / 10; log("  应用进度 " + std::to_string(percent) + "%"); }
                      });
        if (!s.file_exists(target_root + L"Windows\\System32\\config\\SYSTEM"))
            throw std::runtime_error("应用后找不到 Windows\\System32\\config\\SYSTEM");
        if (t.from_medium) try { s.remove_work_files(target_root, true); } catch (const std::exception&) {}   // only space
        const auto boot_source = t.firmware == "uefi" ? L"Windows\\Boot\\EFI\\bootmgfw.efi" : L"Windows\\Boot\\PCAT\\bootmgr";
        if (!s.file_exists(target_root + boot_source))
            throw std::runtime_error("应用后找不到启动文件 " + narrow(boot_source));
        log("完成 · " + step);

        if (t.bypass_win11_checks) {
            step = "写入跳过 Windows 11 硬件限制的设置";
            log("开始 · " + step);
            for (const auto& [hive, values] : win11_bypass_values()) {
                const auto file = target_root + hive;
                if (!s.file_exists(file)) throw std::runtime_error("找不到离线注册表 " + narrow(hive));
                s.write_offline_registry(file, values);
            }
            log("完成 · " + step + "（TPM、安全启动、内存、存储、CPU 检查及升级检查）");
        }

        if (portable) {
            step = "写入移动系统的设置";
            log("开始 · " + step);
            for (const auto& [hive, values] : portable_values(t.local_disks)) s.write_offline_registry(target_root + hive, values);
            log("完成 · " + step + "（" + (t.local_disks ? "启动后显示电脑自己的硬盘" : "启动后不显示电脑自己的硬盘") + "；关闭休眠和快速启动；不自动加密）");
        }

        if (t.copy_drivers) {
            // Not a reason to give up: the system itself is in place and most hardware works without.
            const auto root = s.mount_root(roles.image), folder = root + driver_folder(t);
            const auto total = s.exported_drivers(folder);
            const auto dism_log = "JY\\logs\\" + t.id + "-dism.log";
            try {
                if (total == 0) throw std::runtime_error("找不到导出的驱动");
                log("开始 · 装入驱动（" + std::to_string(total) + " 个）");
                int percent_shown = -1;
                const auto added = s.add_drivers(target_root, folder, root + L"JY\\scratch\\", root + widen(dism_log), [&](int percent) {
                    if (percent / 10 != percent_shown) { percent_shown = percent / 10; log("  装入进度 " + std::to_string(percent) + "%"); }
                });
                log("完成 · 装入驱动" + (added < total ? "（新增 " + std::to_string(added) + " 个，其余镜像里已有）" : std::string()));
            } catch (const std::exception& e) {
                log(std::string("警告 · 驱动没有全部装进新系统：") + e.what() + "。新系统照常安装，缺的驱动可以进系统后再装；详见载荷分区的 \\" + dism_log);
            }
        }

        step = "配置启动";
        log("开始 · " + step);
        if (t.mode == "replace" && !new_boot_partition(t)) {
            // The old Windows on this partition is gone; its menu entries would otherwise stay as duplicates.
            try {
                if (const int n = s.remove_target_entries(boot_root, t.firmware, target_root)) log("完成 · 移除旧系统的启动项（" + std::to_string(n) + " 项）");
            } catch (const std::exception& e) { log(std::string("警告 · 旧系统的启动项没有清理：") + e.what()); }
        }
        s.configure_boot(target_root + L"Windows", boot_root, t.firmware, t.mode == "dual");
        if (portable) {
            // Other computers know nothing of this disk and only look for this name.
            const auto any = boot_root + L"EFI\\Boot\\bootx64.efi";
            if (!s.file_exists(any)) s.copy_file(boot_root + L"EFI\\Microsoft\\Boot\\bootmgfw.efi", any, [](int) {});
            // Windows leaves the computer's boot entries alone when it knows it is portable, but it forgets that
            // on removable media. Every computer the disk was used on would then look for it first.
            if (removable) try { s.leave_firmware_alone(boot_root); }
            catch (const std::exception& e) {
                log(std::string("警告 · 没能让新系统不改动电脑的启动顺序：") + e.what() + "。用过之后，电脑可能会先从移动硬盘启动；拔掉它，或在固件设置里改回来");
            }
        }
        log("完成 · " + step);
        // Not for a disk that goes to other computers: many do not know the certificate of 2023 yet.
        if (s.environment().winpe && t.firmware == "uefi" && !portable) {
            try {
                if (const auto done = s.renew_boot_manager(boot_root); !done.empty()) log("完成 · " + done);
            } catch (const std::exception& e) {
                log(std::string("警告 · 没能换上 2023 签名的启动文件：") + e.what() + "。如果重启时提示安全启动或签名错误，请回到 PE 运行「引导修复 (UEFI)」");
            }
        }
    } catch (const std::exception& e) {
        log("失败 · " + step + "：" + e.what());
        log("目标分区可能已部分写入。日志位于" + log_place + " \\JY\\logs\\" + t.id + ".log");
        keep_log();
        const std::string again = portable ? portable_again : carved ? "新分区已经建好。重试时在列表里选它作为目标就行，不用再分空间" : "";
        if (!again.empty()) log(again + "。");
        return {Outcome::failed, step + "：" + e.what() + (again.empty() ? "" : "。\n\n" + again)};
    }

    // Menu style is cosmetic/behavioural: the system is already installed and bootable, so a
    // failure here is a warning rather than a failed install.
    if (t.boot_menu == "legacy") {
        try {
            s.set_boot_menu_policy(boot_root, t.firmware, true);
            log("完成 · 启动菜单设为传统模式（开机即显示文字菜单，可按 F8 进入高级选项）");
        } catch (const std::exception& e) {
            log(std::string("警告 · 启动菜单样式未能设为传统模式：") + e.what() + "。系统已安装，菜单保持标准样式");
        }
    }
    // Same reasoning: a wrong menu caption is cosmetic, the system already boots.
    if (!t.boot_name.empty() || !t.boot_locale.empty()) {
        try {
            const int n = s.set_boot_entry(boot_root, t.firmware, target_root, widen(t.boot_name), t.boot_locale);
            const auto count = n > 1 ? "（" + std::to_string(n) + " 项）" : std::string();
            if (!t.boot_name.empty()) log("完成 · 启动菜单中新系统显示为「" + t.boot_name + "」" + count);
            if (!t.boot_locale.empty()) log("完成 · 启动菜单与新系统启动项语言设为 " + t.boot_locale + count);
        } catch (const std::exception& e) {
            log(std::string("警告 · 启动项未能改名或设置语言：") + e.what() + "。系统已安装，菜单中沿用 bcdboot 写入的名称和语言");
        }
    }
    if (carved) log("新分区在原系统里可能没有盘符，需要时可以在「磁盘管理」里分配。");
    if (portable) {
        log("安装完成。要用它时，把移动硬盘插到 64 位 UEFI 电脑上，开机时从启动设备菜单里选它。");
        if (t.local_disks) log("提示 · " + std::string(kPortableNote));
        keep_log();
        try { s.release_partition(roles.target); }   // last: nothing is written to it afterwards
        catch (const std::exception& e) { log(std::string("警告 · 移动硬盘没有完全收尾：") + e.what() + "。请先在任务栏里安全弹出，再拔下"); }
        return {Outcome::installed, {}};
    }
    log(t.mode == "replace" ? "安装完成。重启后进入新系统完成首次设置。" : "安装完成。重启后从引导菜单进入新系统完成首次设置。");
    keep_log();
    return {Outcome::installed, {}};
}

}  // namespace jy
