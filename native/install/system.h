// Everything jy_install needs from the machine, behind one interface.
//
// The engine only talks to this interface. The self-test binary links a fake
// implementation and contains no code that can write to a disk. The real
// implementation (win_system.cpp) is linked only into jy_install.exe.
#pragma once
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "../common/jy_identity.h"

namespace jy {

struct Environment {
    bool winpe = false;
    std::string arch;          // OS architecture: "x86", "x64", "arm64", "unknown"
    std::string firmware;      // "uefi", "bios", "unknown"
    bool elevated = false;
    std::wstring windows_volume;   // \\?\Volume{...}\ of the running Windows (X: ramdisk in WinPE)
    bool cpu_x64 = false;          // the CPU can run 64-bit Windows, whatever is running now
    bool emulated = false;         // this is the 32-bit program on 64-bit Windows: System32 would be the wrong one
    bool on_battery = false;       // a laptop that is not plugged in
};

struct WimImage {
    unsigned index = 0;
    std::wstring name, edition;
    std::string architecture;      // "x86", "x64", "arm64", "unknown"
    unsigned long long total_bytes = 0;   // expanded size, 0 if unknown
    std::wstring language;                // default UI language, e.g. "zh-CN"; empty if unknown (kept late: aggregate inits stay valid)
    std::wstring display_name;            // localised name, e.g. "Windows 11 专业版"; empty if missing
};

// Parses the UTF-16 XML of a WIM (already decoded). Pure function, testable.
std::vector<WimImage> parse_wim_xml(const std::wstring& xml);

// Default name for the boot menu. An unmodified Microsoft image gets just the product, as Windows
// itself does: "Windows 11 Pro" -> "Windows 11". Anything else in the name (or in the display name)
// means a customised system, which keeps its own full name: "ZFY OS Alpha", "Windows 11 X Edition".
std::wstring default_menu_name(const WimImage& image);

struct WimHeader {
    bool valid = false;        // MSWIM magic, 208-byte header, sensible part numbers
    unsigned image_count = 0;
    unsigned boot_index = 0;   // the image a disc with this boot.wim starts, 0 when it is not bootable
    unsigned part = 1, parts = 1;   // split image: this file is number `part` of `parts`
    std::string set_id;             // the same in all parts of one split image
};

using Progress = std::function<void(int percent)>;

// A value written into an offline registry hive of the newly applied system.
struct RegistryValue {
    std::wstring subkey;                  // relative to the hive root, e.g. L"Setup\\LabConfig"
    std::wstring name;
    enum class Type { dword, sz, multi_sz } type = Type::dword;   // sz: strings[0]
    unsigned long dword = 0;
    std::vector<std::wstring> strings;
};

// A WinPE image made from an ISO's boot.wim: a private copy with our files added.
struct PeImage {
    std::wstring source;                  // boot.wim on the mounted ISO, only read
    unsigned index = 1;
    std::wstring directory;               // "D:\\JY\\pe\\": receives boot.wim, used for scratch
    std::vector<std::pair<std::wstring, std::wstring>> files;   // local file -> path inside the image
    std::vector<std::pair<std::wstring, std::string>> texts;    // path inside the image -> content
    bool needs_dism = false;              // refuse an image without DISM and its driver support
    std::vector<RegistryValue> system_values;                   // for the image's SYSTEM hive
};

// Driver packages that did not come with Windows (oem*.inf), as they lie in the driver store.
struct DriverPackages { unsigned count = 0; unsigned long long bytes = 0; };

// Room for a new partition directly behind an existing one (carve.h).
struct CarveSpace {
    std::string problem;              // why no partition can be put there, empty when it can
    unsigned long long gap = 0;       // bytes already unallocated behind it
    unsigned long long shrink = 0;    // bytes Windows can take off its end at the moment
};

// Where the two partitions of a cleared USB hard disk go (portable.h).
struct PortableLayout {
    unsigned long long boot_offset = 0, boot_length = 0;       // EFI system partition
    unsigned long long system_offset = 0, system_length = 0;   // Windows
};

// A write step that gave up before it changed anything.
struct NothingWritten : std::runtime_error { using std::runtime_error::runtime_error; };

// BitLocker state of a partition.
//   unknown    could not be read (needs administrator rights)
//   none       not encrypted
//   suspended  encrypted, but protection is off (key stored in the clear)
//   active     encrypted and protected; also used when encrypted but the details are unavailable
//   locked     encrypted and not unlocked
enum class Encryption { unknown, none, suspended, active, locked };

class System {
public:
    virtual ~System() = default;

    // ---- read-only ----
    virtual Environment environment() = 0;
    virtual std::vector<Partition> inventory() = 0;
    // All disks, also those without partitions.
    virtual std::vector<Disk> disks() { return {}; }
    virtual Encryption encryption(const Partition& p) = 0;
    // Volume (\\?\Volume{...}\) that holds a path; empty if unknown.
    virtual std::wstring volume_of_path(const std::wstring& path) = 0;
    // Volumes that are in use by the running system/executor and must never be formatted.
    virtual std::vector<std::wstring> volumes_in_use() = 0;
    // The partition with the boot files that started the running system; empty if unknown.
    virtual std::wstring boot_volume() { return {}; }
    virtual bool file_exists(const std::wstring& path) = 0;
    virtual unsigned long long file_size(const std::wstring& path) = 0;   // throws if missing
    virtual WimHeader wim_header(const std::wstring& path) = 0;
    // `files`: the image file, or all parts of a split one in order (split_image.h).
    // Opens the image read-only with the component that will apply it. Empty, or why it cannot be read.
    virtual std::string image_problem(const std::vector<std::wstring>& files) = 0;
    virtual std::string sha256(const std::wstring& path, const Progress& progress) = 0;   // lower-case hex
    // Read-only helpers used by the GUI. Defaults keep older implementations (self-test) compiling.
    virtual std::vector<WimImage> wim_images(const std::wstring&) { return {}; }
    // Splits a file path into the volume holding it and the path relative to that volume's root ("\JY\install.wim").
    virtual bool locate(const std::wstring&, std::wstring& /*volume*/, std::wstring& /*relative*/) { return false; }
    // ISO support for the GUI. mount_iso attaches the ISO read-only and returns its root ("E:\\"); it stays
    // attached until unmount_iso or until this System object is destroyed.
    virtual std::wstring mount_iso(const std::wstring&) { throw std::runtime_error("不支持挂载 ISO"); }
    virtual void unmount_iso(const std::wstring&) {}
    // Drives that may hold an install medium ("E:\\"), without the one the system runs from, and the one WinPE
    // says it was started from (empty: unknown).
    virtual std::vector<std::wstring> drive_roots() { return {}; }
    virtual std::wstring boot_medium() { return {}; }
    virtual unsigned long long free_bytes(const std::wstring& /*volume*/) { return 0; }
    // True when `to` exists with the same size and last-write time as `from` (a previous copy).
    virtual bool same_copy(const std::wstring& /*from*/, const std::wstring& /*to*/) { return false; }
    // Copies a file, creating the destination folders. Only used to stage the payload outside the target.
    virtual void copy_file(const std::wstring&, const std::wstring&, const Progress&) { throw std::runtime_error("不支持复制"); }
    // Third-party drivers of the running Windows.
    virtual DriverPackages driver_packages() { return {}; }
    // Packages in a folder written by export_drivers (it ends with '\\'), 0 when it does not exist.
    virtual unsigned exported_drivers(const std::wstring& /*folder*/) { return 0; }
    // Needs administrator rights and can take a while: Windows looks for files it cannot move.
    virtual CarveSpace carve_space(const Partition&) { return {"不支持分出空间", 0, 0}; }
    // Copies every package of driver_packages() into its own subfolder of `folder`. Never touches the target.
    virtual void export_drivers(const std::wstring& /*folder*/, const Progress&) { throw std::runtime_error("不支持导出驱动"); }
    // Deletes <root>JY\\drivers, whatever task it came from.
    virtual void remove_drivers(const std::wstring& /*root*/) {}

    // ---- writes (only reached after every check passed and --execute was given) ----
    virtual void append_log(const std::wstring& path, const std::string& utf8_line) = 0;
    // Shrinks the file system and the partition together; the files stay. `say` gets a line now and
    // then: moving files out of the way can take long.
    virtual void shrink_partition(const Partition&, unsigned long long /*new_length*/, const std::function<void(const std::string&)>& /*say*/) {
        throw std::runtime_error("不支持缩小分区");
    }
    // Creates an ordinary data partition without a drive letter, and returns once Windows shows its volume.
    virtual void create_partition(const Partition& /*behind*/, unsigned long long /*offset*/, unsigned long long /*length*/) {
        throw std::runtime_error("不支持新建分区");
    }
    // Deletes everything on a whole disk and creates the two partitions, both without a drive letter and
    // without a file system. Takes the disk away from everything that uses it first, and throws NothingWritten
    // when that is not possible. Returns the new disk GUID once Windows shows both volumes.
    virtual std::string rebuild_disk(const Disk&, const PortableLayout&) { throw std::runtime_error("不支持清空整块硬盘"); }
    virtual void format_fat32(const std::wstring& /*volume*/) { throw std::runtime_error("不支持格式化为 FAT32"); }
    // Both partitions start out as EFI partitions, which Windows gives no drive letter: Explorer would ask to
    // format the Windows partition otherwise. Makes it an ordinary one, once it has a file system.
    virtual void reveal_partition(const Partition&) { throw std::runtime_error("不支持修改分区类型"); }
    // The last step for such a disk: other computers may give the partition a drive letter from now on, and
    // everything is written to the disk before anybody unplugs it.
    virtual void release_partition(const Partition&) {}
    // Returns a root like L"T:\\"; may assign a temporary drive letter that is removed on destruction.
    virtual std::wstring mount_root(const Partition& p) = 0;
    // `root` is a drive (L"T:\\") or the volume itself (Partition::volume), which needs no letter.
    virtual void format_ntfs(const std::wstring& root, const std::wstring& label) = 0;
    // Instead of formatting: deletes everything on the volume except these names in its root. The first
    // one must be an existing folder.
    virtual unsigned long long clear_files(const std::wstring& root, const std::vector<std::wstring>& keep, const std::wstring& label,
                                           const std::function<void(unsigned long long)>& progress) = 0;
    // Whatever the image has under the names in `skip` in its root is left out.
    virtual void apply_image(const std::vector<std::wstring>& files, unsigned index, const std::wstring& root, const std::wstring& scratch_dir,
                             const std::vector<std::wstring>& skip, const Progress& progress) = 0;
    // Loads a hive file of the target (never of the running system), writes the values, unloads it.
    virtual void write_offline_registry(const std::wstring& hive_file, const std::vector<RegistryValue>& values) = 0;
    // Installs the exported packages into the applied system. Returns how many it now has more than
    // before; throws when some could not be installed, the others are in place then.
    virtual unsigned add_drivers(const std::wstring& /*target_root*/, const std::wstring& /*folder*/, const std::wstring& /*scratch_dir*/,
                                 const std::wstring& /*log_file*/, const Progress&) { throw std::runtime_error("不支持装入驱动"); }
    virtual void configure_boot(const std::wstring& windows_dir, const std::wstring& boot_root,
                                const std::string& firmware, bool keep_existing_default) = 0;
    // UEFI, in a WinPE that brings a boot manager signed with "Windows UEFI CA 2023" (JYPE): puts it on the boot
    // partition if this computer trusts that certificate and what bcdboot wrote is older. A computer that has
    // revoked the 2011 certificate does not start without it. Returns what was done, empty when nothing was.
    virtual std::string renew_boot_manager(const std::wstring& /*boot_root*/) { return {}; }
    // Deletes the OS loaders whose Windows lives on the target, before that partition gets a new one.
    // Returns how many were deleted.
    virtual int remove_target_entries(const std::wstring& boot_root, const std::string& firmware, const std::wstring& target_root) = 0;

    // ---- starting WinPE once, for replacing the running system ----
    virtual void build_pe(const PeImage&, const Progress&) { throw std::runtime_error("不支持制作安装环境"); }
    // The entry boots <image_root>JY\pe\boot.wim as a RAM disk. It is not added to the boot menu.
    virtual void create_pe_entry(const std::wstring& /*boot_root*/, const std::string& /*firmware*/, const std::wstring& /*image_root*/,
                                 const std::string& /*loader_id*/, const std::string& /*device_id*/) { throw std::runtime_error("不支持"); }
    // Deletes <root>JY\\pe, and with `all` also the staged image and scratch space.
    virtual void remove_work_files(const std::wstring& /*root*/, bool /*all*/) {}
    virtual void arm_pe_entry(const std::wstring& /*boot_root*/, const std::string& /*firmware*/, const std::string& /*loader_id*/) {
        throw std::runtime_error("不支持");
    }
    virtual void remove_pe_entry(const std::wstring& /*boot_root*/, const std::string& /*firmware*/, const std::string& /*loader_id*/,
                                 const std::string& /*device_id*/) { throw std::runtime_error("不支持"); }

    // Sets bootmenupolicy (Legacy/Standard) on every OS loader in the BCD store of the boot partition.
    virtual void set_boot_menu_policy(const std::wstring& boot_root, const std::string& firmware, bool legacy) = 0;
    // A running Windows makes itself the first entry of the computer's firmware. This keeps the Windows started
    // from this (UEFI) boot partition from doing so. The price: that Windows removes the computer's own "Windows
    // Boot Manager" entry instead, until the computer's Windows runs again and puts it back. So only for disks
    // where PortableOperatingSystem does not last. Throws when the setting is not there afterwards.
    virtual void leave_firmware_alone(const std::wstring& /*boot_root*/) { throw std::runtime_error("不支持修改启动管理器"); }
    // Sets description and/or locale (either may be empty = leave as is) on the OS loader(s) in that
    // BCD store whose device is the target partition; a locale is also set on {bootmgr}, whose locale
    // picks the menu's language and font (bcdboot without /l writes en-us, so CJK names show as boxes
    // until the new system's first boot fixes it). Returns how many entries were changed; throws if none matched.
    virtual int set_boot_entry(const std::wstring& boot_root, const std::string& firmware, const std::wstring& target_root,
                               const std::wstring& name, const std::string& locale) = 0;
};

}  // namespace jy
