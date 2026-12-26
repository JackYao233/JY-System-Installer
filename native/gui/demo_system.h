// Fictional machine for `jy_install_gui --demo`. Everything happens in memory: no disk,
// volume, BCD or registry is touched. Used to preview and test the GUI on the physical host.
#pragma once
#include <windows.h>
#include <algorithm>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>
#include "../install/system.h"
#include "../install/text.h"

namespace jy {

class DemoSystem final : public System {
public:
    static constexpr long long GiB = 1024LL * 1024 * 1024;
    const std::wstring V_ESP = L"\\\\?\\Volume{demo-esp}\\", V_WIN = L"\\\\?\\Volume{demo-win}\\",
                       V_DATA = L"\\\\?\\Volume{demo-data}\\", V_NEW = L"\\\\?\\Volume{demo-new}\\",
                       V_SMALL = L"\\\\?\\Volume{demo-small}\\", V_CRYPT = L"\\\\?\\Volume{demo-bitlocker}\\",
                       V_LOCKED = L"\\\\?\\Volume{demo-locked}\\", V_CARVED = L"\\\\?\\Volume{demo-carved}\\",
                       V_USB = L"\\\\?\\Volume{demo-usb}\\", V_STICK = L"\\\\?\\Volume{demo-stick}\\";

    DemoSystem() {
        const std::string d0 = "{0000DE30-0000-0000-0000-000000000000}", d1 = "{0000DE31-0000-0000-0000-000000000000}";
        add(d0, "{DE300001-0000-0000-0000-000000000000}", 0, 1, 1 * 1024 * 1024, 100 * 1024 * 1024, kGptEsp, "FAT32", V_ESP, L"", L"");
        add(d0, "{DE300003-0000-0000-0000-000000000000}", 0, 3, 1 * GiB, 120 * GiB, kGptBasicData, "NTFS", V_WIN, L"C:", L"Windows 10");
        add(d1, "{DE310001-0000-0000-0000-000000000000}", 1, 2, 16 * 1024 * 1024, 200 * GiB, kGptBasicData, "NTFS", V_DATA, L"D:", L"数据");
        add(d1, "{DE310002-0000-0000-0000-000000000000}", 1, 3, 201 * GiB, 100 * GiB, kGptBasicData, "NTFS", V_NEW, L"T:", L"新系统");
        add(d1, "{DE310003-0000-0000-0000-000000000000}", 1, 4, 302 * GiB, 20 * GiB, kGptBasicData, "NTFS", V_SMALL, L"E:", L"小分区");
        add(d1, "{DE310004-0000-0000-0000-000000000000}", 1, 5, 323 * GiB, 80 * GiB, kGptBasicData, "NTFS", V_CRYPT, L"G:", L"加密分区");
        add(d1, "{DE310005-0000-0000-0000-000000000000}", 1, 6, 404 * GiB, 80 * GiB, kGptBasicData, "", V_LOCKED, L"H:", L"");
        add("{0000DE32-0000-0000-0000-000000000000}", "{DE320001-0000-0000-0000-000000000000}", 2, 1, 1024 * 1024, 900 * GiB, kGptBasicData, "NTFS", V_USB, L"J:", L"照片备份");
        add("{0000DE33-0000-0000-0000-000000000000}", "{DE330001-0000-0000-0000-000000000000}", 3, 1, 1024 * 1024, 28 * GiB, kGptBasicData, "FAT32", V_STICK, L"K:", L"U 盘");
        for (auto& p : parts_) p.usb = p.disk >= 2;
        disks_ = {disk(0, 477, "Demo NVMe SSD", "0001", false, false), disk(1, 932, "Demo SATA HDD", "0002", false, false),
                  disk(2, 931, "Demo Portable SSD", "0003", true, false), disk(3, 29, "Demo USB Stick", "0004", true, true)};
        files_[V_WIN + L"Windows\\System32\\config\\SYSTEM"] = 1;
        files_[V_DATA + L"JY\\install.wim"] = 5'000'000'000ULL;
        for (const auto& folder : {V_DATA, std::wstring(L"D:\\")})
            for (const wchar_t* name : {L"install.swm", L"install2.swm", L"install3.swm"}) files_[folder + L"JY\\" + name] = 1'700'000'000ULL;
        files_[L"F:\\sources\\boot.wim"] = 600'000'000ULL;
        files_[L"F:\\boot\\boot.sdi"] = 3'000'000ULL;
        files_[L"F:\\sources\\install.wim"] = 5'000'000'000ULL;   // the demo ISO, "mounted" at F:
    }

    Environment environment() override {
        Environment e;
        e.winpe = winpe; e.arch = "x64"; e.firmware = "uefi"; e.elevated = true; e.windows_volume = winpe ? L"" : V_WIN; e.cpu_x64 = true;
        return e;
    }
    static inline bool winpe = false;   // --pe: preview what WinPE shows, with the demo ISO as the drive it came from
    std::vector<std::wstring> drive_roots() override { return {L"D:\\", L"F:\\"}; }
    std::vector<Partition> inventory() override { return parts_; }
    std::vector<Disk> disks() override { return disks_; }
    std::string rebuild_disk(const Disk& d, const PortableLayout& l) override {
        Sleep(800);
        parts_.erase(std::remove_if(parts_.begin(), parts_.end(), [&](const Partition& p) { return p.disk == d.number; }), parts_.end());
        const std::string id = "{0000DE3F-0000-0000-0000-000000000000}";
        add(id, "{DE3F0001-0000-0000-0000-000000000000}", d.number, 1, static_cast<long long>(l.boot_offset), static_cast<long long>(l.boot_length), kGptEsp, "", V_STICK, L"", L"");
        add(id, "{DE3F0002-0000-0000-0000-000000000000}", d.number, 2, static_cast<long long>(l.system_offset), static_cast<long long>(l.system_length), kGptEsp, "", V_CARVED, L"", L"");
        return id;
    }
    void reveal_partition(const Partition& p) override { for (auto& x : parts_) if (x.volume == p.volume) x.gpt_type = kGptBasicData; }
    void format_fat32(const std::wstring& volume) override { Sleep(300); for (auto& p : parts_) if (p.volume == volume) p.filesystem = "FAT32"; }
    Encryption encryption(const Partition& p) override {
        return p.volume == V_LOCKED ? Encryption::locked : p.volume == V_CRYPT && !formatted_ ? Encryption::active : Encryption::none;
    }
    std::wstring volume_of_path(const std::wstring& path) override { return path.rfind(L"F:", 0) == 0 ? L"" : V_DATA; }
    std::vector<std::wstring> volumes_in_use() override { return {V_WIN}; }
    bool file_exists(const std::wstring& path) override { return files_.count(path) > 0; }
    unsigned long long file_size(const std::wstring& path) override {
        const auto it = files_.find(path);
        if (it == files_.end()) throw std::runtime_error("演示：文件不存在");
        return it->second;
    }
    // "install.swm" is a split image of three files, to preview that case: --demo D:\\JY\\install.swm
    WimHeader wim_header(const std::wstring& path) override {
        WimHeader h{true, 2};
        if (path.size() > 4 && path.compare(path.size() - 4, 4, L".swm") == 0) {
            const wchar_t c = path[path.size() - 5];
            h.parts = 3;
            h.part = c == L'2' ? 2 : c == L'3' ? 3 : 1;
        }
        return h;
    }
    std::string image_problem(const std::vector<std::wstring>&) override { return {}; }
    std::string sha256(const std::wstring&, const Progress& progress) override {
        for (int p = 0; p <= 100; p += 10) { progress(p); Sleep(60); }
        return std::string(64, 'a');
    }
    std::wstring mount_iso(const std::wstring&) override { Sleep(300); return L"F:\\"; }
    void unmount_iso(const std::wstring&) override {}
    unsigned long long free_bytes(const std::wstring& volume) override {
        return volume.find(L"win") != std::wstring::npos ? 60 * static_cast<unsigned long long>(GiB) : 150 * static_cast<unsigned long long>(GiB);
    }
    bool same_copy(const std::wstring&, const std::wstring&) override { return false; }
    void copy_file(const std::wstring& from, const std::wstring& to, const Progress& progress) override {
        for (int p = 0; p <= 100; p += 10) { Sleep(80); progress(p); }
        files_[to] = files_.count(from) ? files_[from] : 5'000'000'000ULL;
    }
    std::vector<WimImage> wim_images(const std::wstring&) override {
        WimImage a{1, L"Windows 11 家庭版", L"Core", "x64", 18 * static_cast<unsigned long long>(GiB), L"zh-CN"};
        WimImage b{2, L"Windows 11 专业版", L"Professional", "x64", 19 * static_cast<unsigned long long>(GiB), L"zh-CN"};
        return {a, b};
    }
    DriverPackages driver_packages() override { return {23, 612ULL << 20}; }
    unsigned exported_drivers(const std::wstring&) override { return 23; }
    void export_drivers(const std::wstring&, const Progress& progress) override { for (int p = 0; p <= 100; p += 10) { Sleep(80); progress(p); } }
    unsigned add_drivers(const std::wstring&, const std::wstring&, const std::wstring&, const std::wstring&, const Progress& progress) override {
        for (int p = 0; p <= 100; p += 10) { Sleep(80); progress(p); }
        return 21;
    }
    bool locate(const std::wstring& path, std::wstring& volume, std::wstring& relative) override {
        if (path.size() < 4 || (path[0] != L'D' && path[0] != L'd') || path[1] != L':') return false;
        volume = V_DATA;
        relative = path.substr(2);
        return true;
    }

    void append_log(const std::wstring&, const std::string&) override {}
    CarveSpace carve_space(const Partition&) override { Sleep(500); return {"", 0, 75ULL * GiB}; }
    void shrink_partition(const Partition& p, unsigned long long length, const std::function<void(const std::string&)>& say) override {
        Sleep(1500);
        say("仍在缩小，已用 15 秒");
        for (auto& x : parts_) if (x.id == p.id) x.length = static_cast<long long>(length);
    }
    void create_partition(const Partition& behind, unsigned long long offset, unsigned long long length) override {
        Sleep(500);
        auto p = behind;
        p.id = p.id.substr(0, p.id.rfind('/')) + "/{DE300004-0000-0000-0000-000000000000}";
        p.offset = static_cast<long long>(offset); p.length = static_cast<long long>(length); p.number = 4;
        p.filesystem.clear(); p.volume = V_CARVED; p.letter.clear(); p.label.clear();
        parts_.push_back(p);
    }
    std::wstring mount_root(const Partition& p) override { return p.volume == V_CARVED ? L"W:\\" : p.letter.empty() ? L"S:\\" : p.letter + L"\\"; }
    void format_ntfs(const std::wstring& root, const std::wstring&) override { Sleep(400); formatted_ = formatted_ || root == L"G:\\"; }
    void apply_image(const std::vector<std::wstring>&, unsigned, const std::wstring& root, const std::wstring&, const std::vector<std::wstring>&, const Progress& progress) override {
        for (int p = 0; p <= 100; p += 5) { progress(p); Sleep(80); }
        for (const wchar_t* f : {L"Windows\\System32\\config\\SYSTEM", L"Windows\\System32\\config\\SOFTWARE",
                                 L"Windows\\Boot\\EFI\\bootmgfw.efi", L"Windows\\Boot\\PCAT\\bootmgr"})
            files_[root + f] = 1;
    }
    void write_offline_registry(const std::wstring&, const std::vector<RegistryValue>&) override { Sleep(200); }
    void configure_boot(const std::wstring&, const std::wstring&, const std::string&, bool) override { Sleep(300); }
    void set_boot_menu_policy(const std::wstring&, const std::string&, bool) override { Sleep(100); }
    void leave_firmware_alone(const std::wstring&) override { Sleep(100); }
    unsigned long long clear_files(const std::wstring&, const std::vector<std::wstring>&, const std::wstring&, const std::function<void(unsigned long long)>&) override { Sleep(400); return 1; }
    int remove_target_entries(const std::wstring&, const std::string&, const std::wstring&) override { return 1; }
    void build_pe(const PeImage&, const Progress& progress) override { for (int p = 0; p <= 100; p += 10) { Sleep(80); progress(p); } }
    void create_pe_entry(const std::wstring&, const std::string&, const std::wstring&, const std::string&, const std::string&) override {}
    void arm_pe_entry(const std::wstring&, const std::string&, const std::string&) override {}
    void remove_pe_entry(const std::wstring&, const std::string&, const std::string&, const std::string&) override {}
    int set_boot_entry(const std::wstring&, const std::string&, const std::wstring&, const std::wstring&, const std::string&) override {
        Sleep(100);
        return 1;
    }

private:
    std::vector<Disk> disks_;
    static Disk disk(unsigned long number, unsigned long long gib, const char* model, const char* serial, bool usb, bool removable) {
        Disk d;
        d.number = number; d.size = gib << 30; d.style = "GPT"; d.id = "{0000DE3" + std::to_string(number) + "-0000-0000-0000-000000000000}";
        d.model = model; d.serial = serial; d.usb = usb; d.removable = removable;
        return d;
    }
    bool formatted_ = false;   // formatting the encrypted partition removes its encryption
    void add(const std::string& disk, const std::string& part, unsigned long disk_no, unsigned long number,
             long long offset, long long length, const char* type, const char* fs, const std::wstring& volume,
             const std::wstring& letter, const std::wstring& label) {
        Partition p;
        p.id = "JY1/GPT/" + disk + "/" + part;
        p.offset = offset; p.length = length; p.disk = disk_no; p.number = number;
        p.style = "GPT"; p.gpt_type = type; p.filesystem = fs; p.volume = volume; p.letter = letter; p.label = label;
        parts_.push_back(p);
    }
    std::vector<Partition> parts_;
    // Shared by all instances: the GUI makes a new System for every step.
    static inline std::map<std::wstring, unsigned long long> files_;
};

}  // namespace jy
