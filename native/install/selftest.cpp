// Self-test for jy_install's engine and task parser against a fully simulated machine.
// This binary does not link win_system.cpp, so it cannot touch any real disk.
#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include <windows.h>
#include "carve.h"
#include "engine.h"
#include "iso_layout.h"
#include "pe_prepare.h"
#include "portable.h"
#include "split_image.h"
#include "staging.h"
#include "task.h"
#include "text.h"
#include "setup/pack_format.h"

using namespace jy;

namespace {

constexpr long long GiB = 1024LL * 1024 * 1024;
const std::string kSha(64, 'a');

Partition gpt(const std::string& disk, const std::string& part, long long offset, long long length,
              const std::string& type, const std::string& fs, const std::wstring& volume) {
    Partition p;
    p.id = "JY1/GPT/" + disk + "/" + part;
    p.offset = offset;
    p.length = length;
    p.style = "GPT";
    p.gpt_type = type;
    p.filesystem = fs;
    p.volume = volume;
    return p;
}

Partition mbr(unsigned long signature, long long offset, long long length, unsigned char type, bool active,
              const std::string& fs, const std::wstring& volume) {
    Partition p;
    p.id = "JY1/MBR/" + std::to_string(signature) + "/" + std::to_string(offset);
    p.offset = offset;
    p.length = length;
    p.style = "MBR";
    p.mbr_type = type;
    p.mbr_active = active;
    p.filesystem = fs;
    p.volume = volume;
    return p;
}

const std::string D0 = "{00000000-0000-0000-0000-0000000000D0}";
const std::wstring V_ESP = L"\\\\?\\Volume{esp}\\", V_WIN = L"\\\\?\\Volume{win}\\",
                   V_DATA = L"\\\\?\\Volume{data}\\", V_NEW = L"\\\\?\\Volume{new}\\",
                   V_UOLD = L"\\\\?\\Volume{uold}\\", V_UESP = L"\\\\?\\Volume{uesp}\\", V_UWIN = L"\\\\?\\Volume{uwin}\\";

struct FakeFile { unsigned long long size; std::string sha; WimHeader header; };

class FakeSystem : public System {
public:
    Environment env{false, "x64", "uefi", true, L"", true, false};
    std::vector<Partition> parts{
        gpt(D0, "{P-ESP}", 1 * 1024 * 1024, 100 * 1024 * 1024, kGptEsp, "FAT32", V_ESP),
        gpt(D0, "{P-WIN}", 1 * GiB, 120 * GiB, kGptBasicData, "NTFS", V_WIN),
        gpt(D0, "{P-DATA}", 121 * GiB, 200 * GiB, kGptBasicData, "NTFS", V_DATA),
        gpt(D0, "{P-NEW}", 321 * GiB, 100 * GiB, kGptBasicData, "NTFS", V_NEW),
    };
    std::map<std::wstring, FakeFile> files{{V_DATA + L"JY\\install.wim", {5000, kSha, {true, 2}}}};
    std::vector<std::wstring> in_use{V_WIN};
    std::map<std::wstring, std::wstring> letters{{V_NEW, L"T:\\"}, {V_ESP, L"S:\\"}, {V_WIN, L"C:\\"}, {V_DATA, L"D:\\"}};
    std::function<void(int, std::vector<Partition>&)> mutate;   // simulate changes on the n-th inventory
    std::wstring task_volume = V_DATA;
    bool keep_encryption = false;   // formatting does not remove BitLocker
    bool fail_format = false, fail_apply = false, apply_writes_windows = true;
    int inventory_calls = 0;
    std::vector<std::string> writes;     // destructive or state-changing operations, in order
    std::vector<std::string> log;

    Environment environment() override { return env; }
    std::vector<Partition> inventory() override {
        auto copy = parts;
        if (mutate) mutate(++inventory_calls, copy);
        return copy;
    }
    std::map<std::wstring, Encryption> bitlocker;   // volumes not listed are not encrypted
    Encryption encryption(const Partition& p) override {
        const auto it = bitlocker.find(p.volume);
        return it == bitlocker.end() ? Encryption::none : it->second;
    }
    std::map<std::wstring, std::wstring> volume_by_root;   // "E:\\" -> volume; everything else is on task_volume
    std::wstring volume_of_path(const std::wstring& path) override {
        for (const auto& [root, volume] : volume_by_root) if (path.rfind(root, 0) == 0) return volume;
        return task_volume;
    }
    std::vector<std::wstring> drives;
    std::wstring started_from;
    std::vector<std::wstring> drive_roots() override { return drives; }
    std::wstring boot_medium() override { return started_from; }
    std::vector<std::wstring> volumes_in_use() override { return in_use; }
    bool file_exists(const std::wstring& path) override { return files.count(path) > 0; }
    unsigned long long file_size(const std::wstring& path) override { return files.at(path).size; }
    WimHeader wim_header(const std::wstring& path) override { return files.at(path).header; }
    std::string unreadable;          // what the apply component says about the image
    std::string image_problem(const std::vector<std::wstring>&) override { return unreadable; }
    std::string sha256(const std::wstring& path, const Progress& progress) override {
        progress(50);
        progress(100);
        return files.at(path).sha;
    }
    std::wstring log_volume = V_DATA;
    void append_log(const std::wstring& path, const std::string& line) override {
        if (path.rfind(log_volume, 0) != 0) throw std::runtime_error("log outside payload partition");
        log.push_back(line);
    }
    std::wstring mount_root(const Partition& p) override {
        writes.push_back("mount " + narrow(letters.at(p.volume)));
        return letters.at(p.volume);
    }
    void format_ntfs(const std::wstring& root, const std::wstring& label) override {
        writes.push_back("format " + narrow(root) + " " + narrow(label));
        if (fail_format) throw std::runtime_error("simulated format failure");
        for (const auto& [volume, letter] : letters) if ((letter == root || volume == root) && !keep_encryption) bitlocker.erase(volume);
    }
    void apply_image(const std::vector<std::wstring>& image, unsigned index, const std::wstring& root,
                     const std::wstring& scratch, const std::vector<std::wstring>& skip, const Progress& progress) override {
        writes.push_back("apply " + names(image) + " #" + std::to_string(index) + " -> " + narrow(root) +
                         " scratch " + narrow(scratch) + (skip.empty() ? "" : " skip " + names(skip)));
        if (fail_apply) throw std::runtime_error("simulated apply failure");
        progress(100);
        if (apply_writes_windows) {
            files[root + L"Windows\\System32\\config\\SYSTEM"] = {1, "", {}};
            files[root + L"Windows\\System32\\config\\SOFTWARE"] = {1, "", {}};
            files[root + L"Windows\\Boot\\EFI\\bootmgfw.efi"] = {1, "", {}};
            files[root + L"Windows\\Boot\\PCAT\\bootmgr"] = {1, "", {}};
        }
    }
    std::vector<RegistryValue> registry;   // every value written, across hives
    void write_offline_registry(const std::wstring& hive, const std::vector<RegistryValue>& values) override {
        writes.push_back("registry " + narrow(hive));
        registry.insert(registry.end(), values.begin(), values.end());
    }
    bool fail_menu = false;
    void leave_firmware_alone(const std::wstring& boot_root) override {
        writes.push_back("leave-firmware " + narrow(boot_root));
        if (fail_firmware) throw std::runtime_error("simulated boot manager failure");
    }
    void set_boot_menu_policy(const std::wstring& boot_root, const std::string& firmware, bool legacy) override {
        writes.push_back("bootmenu " + narrow(boot_root) + " " + firmware + (legacy ? " legacy" : " standard"));
        if (fail_menu) throw std::runtime_error("simulated bcdedit failure");
    }
    static std::string names(const std::vector<std::wstring>& list) {
        std::string all;
        for (const auto& n : list) all += (all.empty() ? "" : ",") + narrow(n);
        return all;
    }
    unsigned long long clear_files(const std::wstring& root, const std::vector<std::wstring>& keep, const std::wstring& label,
                                   const std::function<void(unsigned long long)>&) override {
        writes.push_back("clear-files " + narrow(root) + " keep " + names(keep) + " " + narrow(label));
        if (lose_boot) files.erase(root + L"Boot\\BCD");
        if (lose_payload) files.clear();
        return 7;
    }
    bool lose_payload = false, lose_boot = false;
    // Making room for a new partition. The changes really happen to `parts`.
    std::string no_carve;                        // why no partition can be created
    unsigned long long shrinkable = 150ULL * GiB, disk_end = 500ULL * GiB;
    bool fail_shrink = false, fail_create = false;
    std::function<void(std::vector<Partition>&)> after_shrink, after_create;   // what goes wrong besides
    // Clearing a whole USB disk. The changes really happen to `parts` and `usb`.
    std::vector<Disk> usb;                       // disks(): only what the test puts here
    std::wstring started_volume;                 // boot_volume()
    bool disk_busy = false, fail_rebuild = false, fail_fat = false, fail_release = false, fail_reveal = false, fail_firmware = false, keep_type = false, no_fallback = false;
    std::function<void(std::vector<Partition>&)> after_rebuild;
    std::vector<Disk> disks() override { return usb; }
    std::wstring boot_volume() override { return started_volume; }
    std::string rebuild_disk(const Disk& d, const PortableLayout& l) override {
        if (disk_busy) throw NothingWritten("simulated busy disk");
        writes.push_back("rebuild-disk " + std::to_string(d.number));
        parts.erase(std::remove_if(parts.begin(), parts.end(), [&](const Partition& p) { return p.disk == d.number; }), parts.end());
        if (fail_rebuild) throw std::runtime_error("simulated rebuild failure");
        const auto add = [&](const char* id, unsigned long long offset, unsigned long long length, const char* type, const std::wstring& volume, const std::wstring& letter) {
            auto p = gpt("{NEWDISK}", id, static_cast<long long>(offset), static_cast<long long>(length), type, "", volume);
            p.disk = d.number;
            p.usb = true;
            parts.push_back(p);
            letters[volume] = letter;
        };
        add("{U-ESP}", l.boot_offset, l.boot_length, kGptEsp, V_UESP, L"Y:\\");
        add("{U-WIN}", l.system_offset, l.system_length, kGptEsp, V_UWIN, L"X:\\");
        if (after_rebuild) after_rebuild(parts);
        return "{NEWDISK}";
    }
    void format_fat32(const std::wstring& volume) override {
        writes.push_back("format-fat32 " + narrow(letters.at(volume)));
        if (fail_fat) throw std::runtime_error("simulated FAT32 failure");
        for (auto& p : parts) if (p.volume == volume) p.filesystem = "FAT32";
    }
    void reveal_partition(const Partition& p) override {
        writes.push_back("reveal " + narrow(p.volume));
        if (fail_reveal) throw std::runtime_error("simulated type failure");
        for (auto& x : parts) if (x.volume == p.volume && !keep_type) x.gpt_type = kGptBasicData;
    }
    void release_partition(const Partition& p) override {
        writes.push_back("release " + narrow(letters.at(p.volume)));
        if (fail_release) throw std::runtime_error("simulated flush failure");
    }
    CarveSpace carve_space(const Partition& p) override {
        std::vector<std::pair<unsigned long long, unsigned long long>> others;
        for (const auto& x : parts) if (x.disk == p.disk && x.id != p.id) others.push_back({x.offset, x.length});
        return {no_carve, gap_behind(p.offset + p.length, disk_end, others), shrinkable};
    }
    void shrink_partition(const Partition& p, unsigned long long length, const std::function<void(const std::string&)>& say) override {
        writes.push_back("shrink " + narrow(letters.at(p.volume)) + " to " + std::to_string(length));
        say("仍在缩小，已用 15 秒");
        if (fail_shrink) throw std::runtime_error("simulated shrink failure");
        for (auto& x : parts) if (token(x) == token(p)) x.length = static_cast<long long>(length);
        if (after_shrink) after_shrink(parts);
    }
    void create_partition(const Partition& behind, unsigned long long offset, unsigned long long length) override {
        writes.push_back("create " + std::to_string(offset) + " " + std::to_string(length));
        if (fail_create) throw std::runtime_error("simulated create failure");
        auto p = behind;
        p.offset = static_cast<long long>(offset);
        p.length = static_cast<long long>(length);
        p.id = p.style == "GPT" ? "JY1/GPT/" + std::string("{D}") + "/{P-CARVED}" : "JY1/MBR/4660/" + std::to_string(offset);
        p.volume = L"\\\\?\\Volume{carved}\\";
        p.filesystem.clear();
        p.letter.clear();
        p.number = 9;
        p.mbr_active = false;
        parts.push_back(p);
        letters[p.volume] = L"W:\\";
        if (after_create) after_create(parts);
    }
    // Drivers. Exports are kept by volume path, whichever way the folder is written.
    DriverPackages packages{3, 200};
    unsigned long long free = 500ULL * GiB;
    std::map<std::wstring, unsigned> exported;
    std::string driver_problem;      // what add_drivers fails with
    bool fail_export = false;
    std::wstring by_volume(const std::wstring& path) const {
        for (const auto& [volume, letter] : letters) if (path.rfind(letter, 0) == 0) return volume + path.substr(letter.size());
        return path;
    }
    DriverPackages driver_packages() override { return packages; }
    unsigned long long free_bytes(const std::wstring&) override { return free; }
    unsigned exported_drivers(const std::wstring& folder) override {
        const auto it = exported.find(by_volume(folder));
        return it == exported.end() ? 0 : it->second;
    }
    void export_drivers(const std::wstring& folder, const Progress& progress) override {
        writes.push_back("export-drivers " + narrow(folder));
        if (fail_export) throw std::runtime_error("simulated export failure");
        progress(100);
        exported[by_volume(folder)] = packages.count;
    }
    void remove_drivers(const std::wstring& root) override {
        const auto prefix = by_volume(root + L"JY\\drivers\\");
        for (auto it = exported.begin(); it != exported.end();)
            if (it->first.rfind(prefix, 0) == 0) { it = exported.erase(it); writes.push_back("remove-drivers " + narrow(root)); } else ++it;
    }
    unsigned add_drivers(const std::wstring& target_root, const std::wstring& folder, const std::wstring&, const std::wstring& log_file, const Progress&) override {
        writes.push_back("add-drivers " + narrow(target_root) + " " + narrow(folder) + " log " + narrow(log_file));
        if (!driver_problem.empty()) throw std::runtime_error(driver_problem);
        return exported_drivers(folder);
    }
    void remove_work_files(const std::wstring& root, bool all) override { writes.push_back("remove-work " + narrow(root) + (all ? " all" : "")); }
    int remove_target_entries(const std::wstring& boot_root, const std::string&, const std::wstring& target_root) override {
        writes.push_back("remove-entries " + narrow(boot_root) + " " + narrow(target_root));
        return 1;
    }
    std::string fail_pe;             // name of the PE step that fails
    PeImage pe;
    void pe_step(const std::string& name, const std::string& what) {
        writes.push_back(name + " " + what);
        if (fail_pe == name) throw std::runtime_error("simulated " + name + " failure");
    }
    std::map<std::wstring, std::string> arch_of;   // by path; everything else is pe_arch
    std::vector<WimImage> wim_images(const std::wstring& path) override {
        std::vector<WimImage> images;
        for (unsigned i = 1; i <= std::max(1u, files.count(path) ? files[path].header.image_count : 1u); ++i)
            images.push_back({i, L"PE", L"", arch_of.count(path) ? arch_of[path] : pe_arch, 1, L"", L""});
        return images;
    }
    std::string pe_arch = "x64";
    std::wstring mount_iso(const std::wstring&) override { writes.push_back("mount-iso"); return L"I:\\"; }
    void unmount_iso(const std::wstring&) override { writes.push_back("unmount-iso"); }
    void copy_file(const std::wstring& from, const std::wstring& to, const Progress&) override { writes.push_back("copy " + narrow(from) + " " + narrow(to)); }
    void build_pe(const PeImage& p, const Progress& progress) override { pe = p; progress(100); pe_step("build-pe", narrow(p.directory)); }
    void create_pe_entry(const std::wstring& b, const std::string&, const std::wstring& image, const std::string& l, const std::string&) override {
        pe_step("create-entry", narrow(b) + " " + narrow(image) + " " + l);
    }
    void arm_pe_entry(const std::wstring& b, const std::string&, const std::string& l) override { pe_step("arm-entry", narrow(b) + " " + l); }
    void remove_pe_entry(const std::wstring& b, const std::string&, const std::string& l, const std::string&) override { pe_step("remove-entry", narrow(b) + " " + l); }
    bool fail_name = false;
    int set_boot_entry(const std::wstring& boot_root, const std::string& firmware, const std::wstring& target_root,
                       const std::wstring& name, const std::string& locale) override {
        writes.push_back("bootname " + narrow(boot_root) + " " + firmware + " " + narrow(target_root) + " " + narrow(name) +
                         (locale.empty() ? "" : " locale=" + locale));
        if (fail_name) throw std::runtime_error("simulated rename failure");
        return 1;
    }
    void configure_boot(const std::wstring& windows_dir, const std::wstring& boot_root,
                        const std::string& firmware, bool keep_default) override {
        writes.push_back("bcdboot " + narrow(windows_dir) + " /s " + narrow(boot_root) + " " + firmware +
                         (keep_default ? " keep-default" : ""));
        if (!no_fallback) files[boot_root + L"EFI\\Boot\\bootx64.efi"] = {1, "", {}};
    }
    bool has_new_boot_manager = false, fail_boot_manager = false;
    std::string renew_boot_manager(const std::wstring& boot_root) override {
        if (fail_boot_manager) throw std::runtime_error("disk full");
        if (!has_new_boot_manager) return {};
        writes.push_back("boot-manager " + narrow(boot_root));
        return "boot manager renewed";
    }

    std::string tok(const std::wstring& volume) const {
        for (const auto& p : parts) if (p.volume == volume) return token(p);
        throw std::runtime_error("no such fake volume");
    }
};

// Builds a task from defaults; an override with an empty value removes the key.
std::string task_text(const FakeSystem& s, std::map<std::string, std::string> overrides = {}) {
    // Machines without one of the usual partitions override that key.
    const auto usual = [&](const std::wstring& volume) { for (const auto& p : s.parts) if (p.volume == volume) return token(p); return std::string(); };
    std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> sections{
        {"task", {{"id", "selftest-01"}, {"mode", "dual"}, {"firmware", "uefi"}, {"confirm_code", "7F3A9C21"}, {"bypass_win11_checks", ""},
                  // Older scenarios predate the option; they pin "standard" so their write lists stay exact.
                  {"boot_menu", "standard"}, {"copy_drivers", ""}}},
        {"image", {{"partition", overrides.count("image.medium") ? "" : usual(V_DATA)}, {"medium", ""}, {"path", "\\JY\\install.wim"}, {"index", "1"},
                   {"architecture", "x64"}, {"size", "5000"}, {"sha256", kSha}, {"part2", ""}, {"part3", ""}}},
        {"target", {{"partition", usual(V_NEW)}, {"label", "ZFY OS"}, {"required_bytes", std::to_string(38 * GiB)}, {"boot_name", ""}, {"clear", ""}, {"allow_encrypted", ""},
                    {"boot_locale", ""}, {"carve_from", ""}, {"carve_bytes", ""}, {"disk", ""}, {"local_disks", ""}}},
        {"boot", {{"partition", overrides.count("boot.partition") ? "" : s.tok(V_ESP)}}},
        {"keep", {{"partition", s.tok(V_WIN)}}},
    };
    std::string text = "JY-PE-TASK 1\n; synthetic self-test task\n";
    for (auto& [name, keys] : sections) {
        std::string body;
        for (auto& [key, value] : keys) {
            const auto it = overrides.find(name + "." + key);
            const auto v = it == overrides.end() ? value : it->second;
            if (!v.empty()) body += key + " = " + v + "\n";
        }
        if (!body.empty()) text += "[" + name + "]\n" + body;
    }
    return text;
}

int failures = 0, passed = 0;

void check(bool ok, const std::string& name) {
    if (ok) { ++passed; return; }
    ++failures;
    std::printf("FAIL: %s\n", name.c_str());
}

Result run(FakeSystem& s, const std::string& text, bool execute, const std::string& code = "7F3A9C21",
           std::vector<std::string>* lines = nullptr) {
    Options o;
    o.execute = execute;
    o.confirm_code = code;
    o.task_path = L"D:\\JY\\task.jytask";
    return run_install(parse_task(text), s, o, [&](const std::string& l) { if (lines) lines->push_back(l); });
}

bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

bool parse_rejects(const std::string& text) {
    try { parse_task(text); return false; } catch (const std::runtime_error&) { return true; }
}

void expect_refused(FakeSystem& s, const std::string& text, bool execute, const std::string& name,
                    const std::string& code = "7F3A9C21") {
    const auto r = run(s, text, execute, code);
    check(r.outcome == Outcome::refused, name + ": refused");
    bool formatted = false;
    for (const auto& w : s.writes) formatted = formatted || w.rfind("format", 0) == 0 || w.rfind("rebuild", 0) == 0 || w.rfind("apply", 0) == 0 || w.rfind("bcdboot", 0) == 0;
    check(!formatted, name + ": no destructive write");
}

void test_parser() {
    FakeSystem s;
    check(!parse_rejects(task_text(s)), "parser: valid dual task");
    check(parse_rejects("{\"simulation_only\": true, \"executable\": false}"), "parser: JSON report rejected");
    check(parse_rejects("JY-PE-TASK 2\n"), "parser: wrong version");
    auto t = task_text(s);
    check(parse_rejects(t + "[task]\nid = x\n"), "parser: duplicate section");
    check(parse_rejects(task_text(s, {{"task.mode", "format-everything"}})), "parser: bad mode");
    check(parse_rejects(t + "[image]\n"), "parser: duplicate image section");
    check(parse_rejects(task_text(s, {{"image.path", "\\JY\\..\\x.wim"}})), "parser: path traversal");
    check(parse_rejects(task_text(s, {{"image.path", "C:\\x.wim"}})), "parser: absolute path");
    check(parse_rejects(task_text(s, {{"image.path", "\\JY\\setup.exe"}})), "parser: not wim/esd");
    check(parse_rejects(task_text(s, {{"image.sha256", "abc"}})), "parser: short sha");
    check(parse_rejects(task_text(s, {{"task.confirm_code", "zz"}})), "parser: bad confirm code");
    check(parse_rejects(task_text(s, {{"keep.partition", ""}})), "parser: dual without keep");
    check(parse_rejects(task_text(s, {{"task.mode", "replace"}})), "parser: replace with keep");
    check(!parse_rejects(task_text(s, {{"task.mode", "replace"}, {"keep.partition", ""}})), "parser: replace without keep");
    check(parse_rejects(task_text(s, {{"target.partition", s.tok(V_ESP)}})), "parser: target == boot");
    check(parse_rejects(task_text(s, {{"target.partition", s.tok(V_DATA)}})), "parser: payload on target");
    check(parse_rejects(task_text(s, {{"target.partition", s.tok(V_WIN)}})), "parser: target == keep");
    check(parse_rejects(task_text(s, {{"target.partition", "C:"}})), "parser: drive letter instead of identity");
    check(parse_rejects(task_text(s, {{"target.label", "a;b"}})), "parser: bad label");
    check(parse_rejects(t + "[target]\nunknown = 1\n"), "parser: unknown key");
    check(parse_rejects(task_text(s, {{"image.index", "0"}})), "parser: index 0");
    std::string bom = "\xEF\xBB\xBF" + t;
    check(!parse_rejects(bom), "parser: UTF-8 BOM accepted");
}

void test_success_paths() {
    {
        FakeSystem s;
        std::vector<std::string> lines;
        const auto r = run(s, task_text(s), false, "", &lines);
        check(r.outcome == Outcome::rehearsed, "dual rehearsal passes");
        check(s.writes.empty() && s.log.empty(), "rehearsal writes nothing, not even a log");
    }
    {
        FakeSystem s;
        const auto r = run(s, task_text(s), true);
        check(r.outcome == Outcome::installed, "dual execute installs: " + r.reason);
        check(s.writes.size() == 5, "dual execute: mount, mount, format, apply, bcdboot");
        if (s.writes.size() == 5) {
            check(s.writes[2] == "format T:\\ ZFY OS", "dual execute formats only the target");
            check(s.writes[3].find("#1 -> T:\\") != std::string::npos, "dual execute applies index 1 to target");
            check(s.writes[3].find("scratch \\\\?\\Volume{data}\\JY\\scratch\\") != std::string::npos, "scratch on payload partition");
            check(s.writes[4] == "bcdboot T:\\Windows /s S:\\ uefi keep-default", "dual keeps existing default boot entry");
        }
        check(!s.log.empty(), "execute writes a log on the payload partition");
    }
    {
        FakeSystem s;
        s.env.winpe = true;
        s.in_use = {L"\\\\?\\Volume{ramdisk}\\"};
        const auto text = task_text(s, {{"task.mode", "replace"}, {"keep.partition", ""}, {"target.partition", s.tok(V_WIN)}});
        s.letters[V_WIN] = L"T:\\";
        const auto r = run(s, text, true);
        check(r.outcome == Outcome::installed, "replace in WinPE installs: " + r.reason);
        check(!s.writes.empty() && s.writes.back() == "bcdboot T:\\Windows /s S:\\ uefi", "replace does not keep old default");
    }
    {
        FakeSystem s;
        s.env.firmware = "bios";
        s.parts = {mbr(0x1234, 1048576, 500 * 1024 * 1024, 0x07, true, "NTFS", V_ESP),
                   mbr(0x1234, 600 * 1024 * 1024, 120 * GiB, 0x07, false, "NTFS", V_WIN),
                   mbr(0x1234, 121 * GiB, 200 * GiB, 0x07, false, "NTFS", V_DATA),
                   mbr(0x1234, 321 * GiB, 100 * GiB, 0x07, false, "NTFS", V_NEW)};
        const auto r = run(s, task_text(s, {{"task.firmware", "bios"}}), true);
        check(r.outcome == Outcome::installed, "BIOS/MBR dual installs: " + r.reason);
        check(!s.writes.empty() && s.writes.back() == "bcdboot T:\\Windows /s S:\\ bios keep-default", "BIOS bcdboot");
        const auto t32 = task_text(s, {{"task.firmware", "bios"}, {"image.architecture", "x86"}}), t64 = task_text(s, {{"task.firmware", "bios"}});
        check(run(s, t32, true).outcome == Outcome::installed, "BIOS: 32-bit image from 64-bit Windows");
        s.env.arch = "x86";
        s.env.cpu_x64 = false;
        check(run(s, t32, true).outcome == Outcome::installed, "BIOS: 32-bit image on a 32-bit CPU");
        check(run(s, t64, true).outcome == Outcome::refused, "BIOS: 64-bit image needs a 64-bit CPU");
        s.env.cpu_x64 = true;
        check(run(s, t64, true).outcome == Outcome::installed, "BIOS: 64-bit image from 32-bit Windows on a 64-bit CPU");
    }
    {
        FakeSystem s;
        s.env.arch = "x86";
        check(run(s, task_text(s, {{"image.architecture", "x86"}}), true).outcome == Outcome::installed, "32-bit UEFI: 32-bit image installs");
    }
}

void test_refusals() {
    { FakeSystem s; expect_refused(s, task_text(s, {{"task.mode", "replace"}, {"keep.partition", ""}, {"target.partition", s.tok(V_WIN)}}), true,
                                   "replace outside WinPE"); }
    { FakeSystem s; s.env.winpe = true; s.in_use = {V_NEW};
      expect_refused(s, task_text(s), true, "target in use by running system"); }
    { FakeSystem s; s.task_volume = V_NEW;
      s.files[V_DATA + L"JY\\install.wim"] = {5000, kSha, {true, 2}};
      expect_refused(s, task_text(s), true, "task file on target"); }
    { FakeSystem s; const auto t = task_text(s); s.parts.pop_back(); expect_refused(s, t, true, "target missing"); }
    { FakeSystem s; const auto t = task_text(s); s.parts.push_back(s.parts.back()); s.parts.back().volume = L"\\\\?\\Volume{clone}\\";
      expect_refused(s, t, true, "duplicate identity (clone)"); }
    { FakeSystem s; const auto t = task_text(s); s.parts.back().length -= GiB; expect_refused(s, t, true, "target resized"); }
    { FakeSystem s; const auto t = task_text(s); s.parts[2].offset += 4096; expect_refused(s, t, true, "payload partition moved"); }
    { FakeSystem s; const auto t = task_text(s); s.parts.erase(s.parts.begin() + 1); expect_refused(s, t, true, "kept Windows missing"); }
    { FakeSystem s; const auto t = task_text(s); s.parts.back().volume.clear(); expect_refused(s, t, true, "target without volume"); }
    { FakeSystem s; s.env.firmware = "bios"; expect_refused(s, task_text(s), true, "firmware mismatch"); }
    {   // Different identities, same volume: the reason names what the target is also used for, not the sentence of a passed check.
        const auto clash = [](size_t part, const char* reason, const char* name) {
            FakeSystem s;
            const auto t = task_text(s);
            s.parts[part].volume = V_NEW;
            const auto r = run(s, t, true);
            check(r.outcome == Outcome::refused && s.writes.empty() && has(r.reason, reason) && !has(r.reason, "互不相同"), name);
        };
        clash(0, "目标分区就是引导分区", "target is also the boot partition: says so");
        clash(1, "目标分区就是要保留的系统所在的分区", "target is also the kept Windows: says so");
        clash(2, "目标分区就是安装文件所在的分区", "target is also the payload partition: says so");
    }
    { FakeSystem s; expect_refused(s, task_text(s, {{"image.architecture", "x86"}}), true, "x86 image on x64 UEFI"); }
    { FakeSystem s; s.env.arch = "arm64"; expect_refused(s, task_text(s), true, "arm64 environment"); }
    { FakeSystem s; s.env.arch = "x86"; s.env.cpu_x64 = true; expect_refused(s, task_text(s), true, "x64 image on 32-bit UEFI"); }
    { FakeSystem s; s.env.emulated = true; expect_refused(s, task_text(s), true, "32-bit program on 64-bit Windows"); }
    { FakeSystem s; s.unreadable = "error 11"; expect_refused(s, task_text(s), false, "unreadable image found by the rehearsal"); }
    { FakeSystem s; s.unreadable = "error 11"; expect_refused(s, task_text(s), true, "unreadable image found before formatting"); }
    { FakeSystem s; expect_refused(s, task_text(s, {{"target.required_bytes", std::to_string(101 * GiB)}}), true, "capacity too small"); }
    { FakeSystem s; s.parts[0].gpt_type = kGptBasicData; expect_refused(s, task_text(s), true, "boot is not ESP"); }
    { FakeSystem s; s.parts[0].filesystem = "NTFS"; expect_refused(s, task_text(s), true, "ESP not FAT32"); }
    { FakeSystem s; s.parts[3].gpt_type = kGptEsp; expect_refused(s, task_text(s), true, "target is a system-type partition"); }
    { FakeSystem s; s.parts[3].style = "MBR"; s.parts[3].gpt_type.clear(); expect_refused(s, task_text(s), true, "UEFI target on MBR"); }
    { FakeSystem s; s.files.clear(); expect_refused(s, task_text(s), true, "payload missing"); }
    { FakeSystem s; s.files.begin()->second.size = 4999; expect_refused(s, task_text(s), true, "payload size changed"); }
    { FakeSystem s; s.files.begin()->second.sha = std::string(64, 'b'); expect_refused(s, task_text(s), true, "payload digest changed"); }
    { FakeSystem s; s.files.begin()->second.header = {false, 0}; expect_refused(s, task_text(s), true, "not a WIM"); }
    { FakeSystem s; expect_refused(s, task_text(s, {{"image.index", "3"}}), true, "index beyond image count"); }
    { FakeSystem s; expect_refused(s, task_text(s), true, "wrong confirm code", "00000000"); }
    { FakeSystem s; s.env.elevated = false; expect_refused(s, task_text(s), true, "not elevated"); }
    {
        // Identity changes between the checks and the write: the second inventory sees a different disk.
        FakeSystem s;
        s.mutate = [](int call, std::vector<Partition>& parts) { if (call >= 2) parts.back().length -= 1; };
        const auto r = run(s, task_text(s), true);
        check(r.outcome == Outcome::refused, "identity changed before write: refused");
        check(s.writes.empty(), "identity changed before write: nothing mounted or formatted");
    }
    {
        // Rehearsal of a bad task must also write nothing.
        FakeSystem s;
        s.files.begin()->second.sha = std::string(64, 'b');
        run(s, task_text(s), false);
        check(s.writes.empty() && s.log.empty(), "failed rehearsal writes nothing");
    }
}

bool has_dword(const FakeSystem& s, const std::wstring& subkey, const std::wstring& name) {
    for (const auto& v : s.registry)
        if (v.subkey == subkey && v.name == name && v.type == RegistryValue::Type::dword && v.dword == 1) return true;
    return false;
}

void test_win11_bypass() {
    {
        FakeSystem s;
        check(!parse_rejects(task_text(s, {{"task.bypass_win11_checks", "yes"}})), "bypass: yes accepted");
        check(parse_rejects(task_text(s, {{"task.bypass_win11_checks", "true"}})), "bypass: only yes/no");
        check(!parse_task(task_text(s)).bypass_win11_checks, "bypass: off by default");
    }
    {
        FakeSystem s;
        const auto r = run(s, task_text(s, {{"task.bypass_win11_checks", "yes"}}), true);
        check(r.outcome == Outcome::installed, "bypass: install succeeds: " + r.reason);
        check(s.writes.size() == 7, "bypass: mount, mount, format, apply, 2 hives, bcdboot");
        if (s.writes.size() == 7) {
            check(s.writes[4] == "registry T:\\Windows\\System32\\config\\SYSTEM", "bypass: target SYSTEM hive only");
            check(s.writes[5] == "registry T:\\Windows\\System32\\config\\SOFTWARE", "bypass: target SOFTWARE hive only");
            check(s.writes[6].rfind("bcdboot", 0) == 0, "bypass: written before boot configuration");
        }
        for (const auto* name : {L"BypassTPMCheck", L"BypassSecureBootCheck", L"BypassRAMCheck", L"BypassStorageCheck", L"BypassCPUCheck"})
            check(has_dword(s, L"Setup\\LabConfig", name), "bypass: LabConfig " + narrow(name));
        check(has_dword(s, L"Setup\\MoSetup", L"AllowUpgradesWithUnsupportedTPMOrCPU"), "bypass: MoSetup upgrade flag");
        bool hwreq = false;
        for (const auto& v : s.registry)
            hwreq = hwreq || (v.name == L"HwReqChkVars" && v.type == RegistryValue::Type::multi_sz && v.strings.size() == 4);
        check(hwreq, "bypass: HwReqChkVars multi-string");
    }
    {
        FakeSystem s;
        run(s, task_text(s), true);
        check(s.registry.empty(), "no bypass: registry untouched");
    }
    {
        FakeSystem s;
        std::vector<std::string> lines;
        run(s, task_text(s, {{"task.bypass_win11_checks", "yes"}}), false, "", &lines);
        check(s.writes.empty() && !lines.empty() && lines.back().find("Win11") != std::string::npos,
              "bypass rehearsal: announced, nothing written");
    }
}

bool any_contains(const std::vector<std::string>& lines, const std::string& text) {
    for (const auto& l : lines) if (l.find(text) != std::string::npos) return true;
    return false;
}

void test_cross_disk_note() {
    {
        FakeSystem s;
        s.parts[3].disk = 1;   // target on a second disk, ESP on disk 0 (the VMware round-1 layout)
        std::vector<std::string> lines;
        const auto r = run(s, task_text(s), true, "7F3A9C21", &lines);
        check(r.outcome == Outcome::installed, "cross-disk: still installs (hint, not refusal)");
        check(any_contains(lines, "不在同一块磁盘"), "cross-disk: hint shown on console");
        check(any_contains(s.log, "不在同一块磁盘"), "cross-disk: hint written to log");
    }
    {
        FakeSystem s;
        std::vector<std::string> lines;
        run(s, task_text(s), true, "7F3A9C21", &lines);
        check(!any_contains(lines, "不在同一块磁盘") && !any_contains(s.log, "不在同一块磁盘"), "same disk: no hint");
    }
}

void test_boot_menu() {
    {
        FakeSystem s;
        check(parse_task(task_text(s, {{"task.boot_menu", ""}})).boot_menu == "legacy", "boot menu: legacy by default");
        check(parse_rejects(task_text(s, {{"task.boot_menu", "classic"}})), "boot menu: only legacy/standard");
    }
    {
        FakeSystem s;
        const auto r = run(s, task_text(s, {{"task.boot_menu", ""}}), true);
        check(r.outcome == Outcome::installed, "boot menu default: installs");
        check(s.writes.size() == 6 && s.writes[4].rfind("bcdboot", 0) == 0 &&
              s.writes[5] == "bootmenu S:\\ uefi legacy", "boot menu default: set legacy on boot partition after bcdboot");
        check(any_contains(s.log, "传统模式"), "boot menu default: logged");
    }
    {
        FakeSystem s;
        run(s, task_text(s), true);
        bool touched = false;
        for (const auto& w : s.writes) touched = touched || w.rfind("bootmenu", 0) == 0;
        check(!touched, "boot menu standard: BCD menu policy untouched");
    }
    {
        FakeSystem s;
        s.fail_menu = true;
        const auto r = run(s, task_text(s, {{"task.boot_menu", "legacy"}}), true);
        check(r.outcome == Outcome::installed, "boot menu failure: install still reported as installed");
        check(any_contains(s.log, "警告 · 启动菜单样式"), "boot menu failure: warning logged");
    }
    {
        FakeSystem s;
        s.fail_apply = true;
        run(s, task_text(s, {{"task.boot_menu", "legacy"}}), true);
        bool touched = false;
        for (const auto& w : s.writes) touched = touched || w.rfind("bootmenu", 0) == 0;
        check(!touched, "boot menu: not touched when install failed earlier");
    }
}

void test_boot_name() {
    {
        FakeSystem s;
        check(parse_task(task_text(s)).boot_name.empty(), "boot name: optional, empty by default");
        check(parse_task(task_text(s, {{"target.boot_name", "ZFY OS 预览版"}})).boot_name == "ZFY OS 预览版", "boot name: UTF-8 accepted");
        check(parse_rejects(task_text(s, {{"target.boot_name", "a\"b"}})), "boot name: double quote rejected");
        check(parse_rejects(task_text(s, {{"target.boot_name", "a;b"}})), "boot name: semicolon rejected");
        check(parse_rejects(task_text(s, {{"target.boot_name", std::string(65, 'x')}})), "boot name: over 64 bytes rejected");
        check(parse_rejects(task_text(s, {{"target.boot_name", "bad\xC3"}})), "boot name: broken UTF-8 rejected");
        check(parse_rejects(task_text(s, {{"target.boot_name", "a\x01b"}})), "boot name: control character rejected");
    }
    {
        FakeSystem s;
        std::vector<std::string> lines;
        run(s, task_text(s, {{"target.boot_name", "ZFY OS Alpha"}}), false, "7F3A9C21", &lines);
        check(any_contains(lines, "显示为「ZFY OS Alpha」"), "boot name: rehearsal announces the rename");
        check(s.writes.empty(), "boot name: rehearsal writes nothing");
    }
    {
        FakeSystem s;
        const auto r = run(s, task_text(s, {{"task.boot_menu", "legacy"}, {"target.boot_name", "ZFY OS Alpha"}}), true);
        check(r.outcome == Outcome::installed, "boot name: installs");
        check(s.writes.size() == 7 && s.writes[4].rfind("bcdboot", 0) == 0 && s.writes[5].rfind("bootmenu", 0) == 0 &&
              s.writes[6] == "bootname S:\\ uefi T:\\ ZFY OS Alpha", "boot name: renames the target's entry after bcdboot");
        check(any_contains(s.log, "完成 · 启动菜单中新系统显示为「ZFY OS Alpha」"), "boot name: logged");
    }
    {
        FakeSystem s;
        run(s, task_text(s), true);
        bool touched = false;
        for (const auto& w : s.writes) touched = touched || w.rfind("bootname", 0) == 0;
        check(!touched, "boot name: untouched when not requested");
    }
    {
        FakeSystem s;
        s.fail_name = true;
        const auto r = run(s, task_text(s, {{"target.boot_name", "ZFY OS Alpha"}}), true);
        check(r.outcome == Outcome::installed && any_contains(s.log, "警告 · 启动项未能改名"), "boot name failure: warning only");
    }
    {
        FakeSystem s;
        check(parse_task(task_text(s, {{"target.boot_locale", "zh-CN"}})).boot_locale == "zh-CN", "boot locale: zh-CN accepted");
        check(!parse_rejects(task_text(s, {{"target.boot_locale", "zh-Hant-TW"}})), "boot locale: script subtag accepted");
        check(parse_rejects(task_text(s, {{"target.boot_locale", "zh_CN"}})), "boot locale: underscore rejected");
        check(parse_rejects(task_text(s, {{"target.boot_locale", "x"}})), "boot locale: too short rejected");
        check(parse_rejects(task_text(s, {{"target.boot_locale", "zh-CN\" /set"}})), "boot locale: injection rejected");
    }
    {
        FakeSystem s;
        const auto r = run(s, task_text(s, {{"target.boot_name", "测试系统"}, {"target.boot_locale", "zh-CN"}}), true);
        check(r.outcome == Outcome::installed && s.writes.back() == "bootname S:\\ uefi T:\\ 测试系统 locale=zh-CN",
              "boot locale: set together with the name");
        check(any_contains(s.log, "语言设为 zh-CN"), "boot locale: logged");
    }
    {
        FakeSystem s;
        run(s, task_text(s, {{"target.boot_locale", "zh-CN"}}), true);
        check(s.writes.back() == "bootname S:\\ uefi T:\\  locale=zh-CN", "boot locale: works without a name");
    }
    {
        FakeSystem s;
        s.fail_apply = true;
        run(s, task_text(s, {{"target.boot_name", "ZFY OS Alpha"}}), true);
        bool touched = false;
        for (const auto& w : s.writes) touched = touched || w.rfind("bootname", 0) == 0;
        check(!touched, "boot name: not touched when install failed earlier");
    }
}

void test_bitlocker() {
    {
        FakeSystem s;
        std::vector<std::string> lines;
        check(run(s, task_text(s), false, "7F3A9C21", &lines).outcome == Outcome::rehearsed && any_contains(lines, "通过 · BitLocker"),
              "bitlocker: nothing encrypted -> passes and says so");
    }
    for (const auto e : {Encryption::active, Encryption::suspended, Encryption::locked}) {
        for (const bool execute : {false, true}) {
            FakeSystem s;
            s.bitlocker[V_NEW] = e;
            expect_refused(s, task_text(s), execute, "bitlocker: encrypted target");
            check(s.writes.empty(), "bitlocker: encrypted target: nothing touched");
        }
    }
    for (const auto e : {Encryption::active, Encryption::locked}) {
        FakeSystem s;
        s.bitlocker[V_WIN] = e;
        expect_refused(s, task_text(s), true, "bitlocker: protected kept system");
    }
    {
        Partition p;
        p.letter = L"E:";
        p.filesystem = "NTFS";
        check(has(target_encryption_problem(p, Encryption::suspended, false), "manage-bde -off E:"), "bitlocker: target message names the command");
        for (const bool allow : {false, true})
            check(has(target_encryption_problem(p, Encryption::locked, allow), "解锁，然后重试"), "bitlocker: locked target must be unlocked first");
        check(target_encryption_problem(p, Encryption::active, true).empty() && target_encryption_problem(p, Encryption::suspended, true).empty(),
              "bitlocker: unlocked target may be wiped when allowed");
        p.filesystem.clear();
        check(has(target_encryption_problem(p, Encryption::active, true), "已加密并锁定"),
              "bitlocker: unreadable encrypted target counts as locked");
        p.filesystem = "NTFS";
        check(has(keep_encryption_problem(p, Encryption::active), "manage-bde -protectors -disable E:"), "bitlocker: kept system message names the command");
        p.letter.clear();
        check(!has(target_encryption_problem(p, Encryption::active, false), "manage-bde"), "bitlocker: no command without a drive letter");
        check(keep_encryption_problem(p, Encryption::suspended).empty() && target_encryption_problem(p, Encryption::none, false).empty(),
              "bitlocker: allowed states give no message");
    }
    {
        FakeSystem s;
        s.bitlocker[V_WIN] = Encryption::suspended;
        std::vector<std::string> lines;
        check(run(s, task_text(s), true, "7F3A9C21", &lines).outcome == Outcome::installed, "bitlocker: suspended kept system installs");
        check(any_contains(lines, "恢复密钥"), "bitlocker: suspended kept system is reminded about the recovery key");
    }
    {
        FakeSystem s;
        s.bitlocker[V_DATA] = Encryption::active;   // unlocked payload partition: readable, untouched
        check(run(s, task_text(s), true).outcome == Outcome::installed, "bitlocker: unlocked payload partition is fine");
        FakeSystem l;
        l.bitlocker[V_DATA] = Encryption::locked;
        expect_refused(l, task_text(l), true, "bitlocker: locked payload partition");
    }
    {
        FakeSystem s;
        const std::wstring other = L"\\\\?\\Volume{other}\\";
        s.parts.push_back(gpt(D0, "{P-OTHER}", 500 * GiB, 50 * GiB, kGptBasicData, "NTFS", other));
        s.parts.back().letter = L"X:";
        s.bitlocker[other] = Encryption::active;
        std::vector<std::string> lines;
        check(run(s, task_text(s), false, "7F3A9C21", &lines).outcome == Outcome::rehearsed && any_contains(lines, "其他分区开启了 BitLocker：X:"),
              "bitlocker: unrelated protected partition is only a hint");
    }
    {
        FakeSystem s;
        s.bitlocker[V_NEW] = Encryption::unknown;
        std::vector<std::string> lines;
        check(run(s, task_text(s), false, "7F3A9C21", &lines).outcome == Outcome::rehearsed && any_contains(lines, "读不到加密状态"),
              "bitlocker: unknown state: rehearsal passes with a hint");
        check(!any_contains(lines, "通过 · BitLocker"), "bitlocker: unknown state is not reported as passed");
        expect_refused(s, task_text(s), true, "bitlocker: unknown state refuses execution");
    }
    {
        FakeSystem s;   // protection switched on between the checks and the first write
        s.mutate = [&s](int call, std::vector<Partition>&) { if (call == 2) s.bitlocker[V_WIN] = Encryption::active; };
        expect_refused(s, task_text(s), true, "bitlocker: re-checked right before writing");
        check(any_contains(s.log, "BitLocker"), "bitlocker: late refusal is logged");
    }
}

// allow_encrypted = yes: an encrypted but unlocked target is formatted without decrypting it first.
void test_encrypted_target() {
    const std::map<std::string, std::string> allow{{"target.allow_encrypted", "yes"}};
    for (const auto e : {Encryption::active, Encryption::suspended}) {
        FakeSystem s;
        s.bitlocker[V_NEW] = e;
        std::vector<std::string> lines;
        check(run(s, task_text(s, allow), false, "7F3A9C21", &lines).outcome == Outcome::rehearsed && s.writes.empty(), "encrypted target: rehearsal passes, nothing written");
        check(any_contains(lines, "已加密，里面的内容会全部清空"), "encrypted target: rehearsal says that everything on it is lost");
        lines.clear();
        check(run(s, task_text(s, allow), true, "7F3A9C21", &lines).outcome == Outcome::installed, "encrypted target: installs");
        check(!s.writes.empty() && any_contains(s.writes, "format T:\\") && !any_contains(s.writes, "clear-files"), "encrypted target: is formatted, not emptied file by file");
    }
    {
        FakeSystem s;   // the task has to say so: a partition that became encrypted later is not wiped
        s.bitlocker[V_NEW] = Encryption::active;
        std::vector<std::string> lines;
        check(run(s, task_text(s), true, "7F3A9C21", &lines).outcome == Outcome::refused && s.writes.empty(), "encrypted target: refused without the task key");
        check(any_contains(lines, "allow_encrypted = yes"), "encrypted target: refusal names the task key");
        check(run(s, task_text(s, {{"target.allow_encrypted", "no"}}), true).outcome == Outcome::refused, "encrypted target: allow_encrypted = no refuses");
    }
    for (const bool execute : {false, true}) {
        FakeSystem s;
        s.bitlocker[V_NEW] = Encryption::locked;
        std::vector<std::string> lines;
        check(run(s, task_text(s, allow), execute, "7F3A9C21", &lines).outcome == Outcome::refused && s.writes.empty(), "encrypted target: locked is always refused");
        check(!any_contains(lines, "allow_encrypted"), "encrypted target: no way around a locked partition is offered");
        FakeSystem u;   // details unavailable and nothing readable: treated as locked
        u.bitlocker[V_NEW] = Encryption::active;
        u.parts.back().filesystem.clear();
        check(run(u, task_text(u, allow), execute).outcome == Outcome::refused && u.writes.empty(), "encrypted target: unreadable is refused");
    }
    {
        FakeSystem s;   // locked between the checks and the first write
        s.bitlocker[V_NEW] = Encryption::active;
        s.mutate = [&s](int call, std::vector<Partition>&) { if (call == 2) s.bitlocker[V_NEW] = Encryption::locked; };
        check(run(s, task_text(s, allow), true).outcome == Outcome::refused && !any_contains(s.writes, "format"), "encrypted target: re-checked right before writing");
    }
    {
        FakeSystem s;
        s.bitlocker[V_NEW] = Encryption::active;
        s.keep_encryption = true;
        const auto r = run(s, task_text(s, allow), true);
        check(r.outcome == Outcome::failed && r.reason.find("仍处于加密状态") != std::string::npos && !any_contains(s.writes, "apply"),
              "encrypted target: stops before applying when formatting left it encrypted");
    }
    {
        FakeSystem s;   // the kept system's rules do not change
        s.bitlocker[V_NEW] = s.bitlocker[V_WIN] = Encryption::active;
        check(run(s, task_text(s, allow), true).outcome == Outcome::refused && s.writes.empty(), "encrypted target: protected kept system still refused");
        FakeSystem plain;   // decrypted in the meantime: nothing special
        check(run(plain, task_text(plain, allow), true).outcome == Outcome::installed, "encrypted target: allowed but not encrypted installs normally");
    }
    {
        FakeSystem s;
        auto rejected = [&](std::map<std::string, std::string> o) { try { parse_task(task_text(s, std::move(o))); return false; } catch (const std::exception&) { return true; } };
        check(!parse_task(task_text(s)).allow_encrypted && parse_task(task_text(s, allow)).allow_encrypted, "encrypted target: off by default");
        check(rejected({{"target.allow_encrypted", "true"}}), "encrypted target: only yes and no");
        check(rejected({{"target.allow_encrypted", "yes"}, {"task.mode", "replace"}, {"keep.partition", ""}}) &&
              !rejected({{"task.mode", "replace"}, {"keep.partition", ""}}), "encrypted target: not for replacing the current system");
    }
}

void test_menu_names() {
    auto name = [](const wchar_t* n, const wchar_t* d = L"") { WimImage i; i.name = n; i.display_name = d; return default_menu_name(i); };
    // Names as found in Microsoft's own images.
    for (const auto* n : {L"Windows 11 Home", L"Windows 11 Home Single Language", L"Windows 11 Pro", L"Windows 11 Pro N for Workstations", L"Windows 11 Pro Education N",
                          L"Windows 11 Education", L"Windows 11 Enterprise LTSC 2024", L"Windows 11 家庭版", L"Windows 11 专业工作站版", L"Windows 11"})
        check(name(n) == L"Windows 11", "menu name: stock " + narrow(n));
    for (const auto* n : {L"Windows 10 Pro", L"Windows 10 Enterprise LTSC 2021", L"Windows 10 企业版 LTSC"}) check(name(n) == L"Windows 10", "menu name: stock " + narrow(n));
    check(name(L"Windows 8.1 Pro") == L"Windows 8.1" && name(L"Windows 7 HOMEPREMIUM", L"Windows 7 家庭高级版") == L"Windows 7", "menu name: older stock images");
    check(name(L"Windows Server 2025 SERVERDATACENTER", L"Windows Server 2025 Datacenter (Desktop Experience)") == L"Windows Server 2025", "menu name: server");
    check(name(L"Windows 11 Pro", L"Windows 11 专业版") == L"Windows 11", "menu name: stock with localised display name");
    // Customised systems keep their own name, in full.
    for (const auto* n : {L"ZFY OS Alpha", L"Windows 11 X-Lite", L"Windows 11 Pro 精简版", L"Windows 10 Pro 22H2", L"Windows 12 Pro", L"MyWindows 11 Pro", L"Windows"})
        check(name(n) == n, "menu name: custom " + narrow(n));
    check(name(L"Windows 11 Pro", L"某某定制版") == L"某某定制版", "menu name: only the display name was customised");
    check(name(L"", L"Only Display") == L"Only Display" && name(L"").empty(), "menu name: missing names");
    const auto images = parse_wim_xml(L"<WIM><IMAGE INDEX=\"1\"><NAME>Windows 11 Pro</NAME><DISPLAYNAME>Windows 11 专业版</DISPLAYNAME></IMAGE></WIM>");
    check(images.size() == 1 && images[0].name == L"Windows 11 Pro" && images[0].display_name == L"Windows 11 专业版", "wim xml: display name");
}

void test_single_partition() {
    auto machine = [] {   // everything on the running Windows' partition
        FakeSystem s;
        s.env.windows_volume = V_WIN;
        s.log_volume = V_WIN;
        s.files[V_WIN + L"JY\\staging\\x-install.wim"] = {5000, kSha, {true, 2}};
        s.files[L"I:\\sources\\boot.wim"] = {1000, "", {true, 1}};
        s.files[L"C:\\tools\\jy_install_pe.exe"] = s.files[L"C:\\tools\\x86\\jy_install_pe.exe"] = {1, "", {}};
        s.files[L"I:\\boot\\boot.sdi"] = {10, "", {}};
        return s;
    };
    auto text = [](FakeSystem& s, std::map<std::string, std::string> more = {}) {
        std::map<std::string, std::string> m{{"task.mode", "replace"}, {"keep.partition", ""}, {"target.partition", s.tok(V_WIN)}, {"image.partition", s.tok(V_WIN)},
                                             {"image.path", "\\JY\\staging\\x-install.wim"}, {"target.clear", "files"}};
        for (auto& [k, v] : more) m[k] = v;
        return task_text(s, m);
    };
    {
        auto s = machine();
        check(!parse_rejects(text(s)) && parse_task(text(s)).clear_files, "single partition: task accepted");
        check(parse_rejects(text(s, {{"target.clear", ""}})) && parse_rejects(text(s, {{"target.clear", "format"}})), "single partition: formatting over the payload stays impossible");
        check(parse_rejects(text(s, {{"target.clear", "everything"}})), "single partition: unknown value");
        check(parse_rejects(text(s, {{"image.path", "\\Users\\x.wim"}})) && parse_rejects(text(s, {{"image.path", "\\JYother\\x.wim"}})), "single partition: payload must be inside \\JY");
        check(parse_rejects(text(s, {{"image.partition", s.tok(V_DATA)}})), "single partition: with a separate payload partition the target is formatted");
        check(parse_rejects(text(s, {{"task.mode", "dual"}, {"keep.partition", s.tok(V_DATA)}})), "single partition: never for dual");
        check(!parse_task(task_text(s)).clear_files, "single partition: formatting is the default");
    }
    auto in_pe = [&](FakeSystem& s) {
        s.env.winpe = true;
        s.env.windows_volume.clear();
        s.in_use.clear();
        Options o;
        o.execute = true;
        o.confirm_code = "7F3A9C21";
        return run_install(parse_task(text(s)), s, o, [](const std::string&) {});
    };
    {
        auto s = machine();
        PeRequest q;
        q.iso = L"C:\\x.iso"; q.tool_dir_x64 = L"C:\\tools\\"; q.confirm_code = "7F3A9C21";
        q.loader_id = "{11111111-1111-1111-1111-111111111111}"; q.device_id = "{22222222-2222-2222-2222-222222222222}";
        const auto r = prepare_pe(text(s), s, q, [](const std::string&) {});
        check(r.outcome == Outcome::prepared && s.pe.directory == L"C:\\JY\\pe\\", "single partition: prepares on C: " + r.reason);
        for (const auto& w : s.writes) check(w.rfind("clear", 0) != 0 && w.rfind("format", 0) != 0, "single partition: preparing deletes nothing");
        cancel_pe(text(s), s, q);
        check(s.writes.back() == "remove-work C:\\", "single partition: cancelling removes the WinPE files, keeps the staged image");
    }
    {
        auto s = machine();
        const auto r = in_pe(s);
        check(r.outcome == Outcome::installed, "single partition: installs: " + r.reason);
        std::vector<std::string> order;
        for (const auto& w : s.writes) { const auto k = w.substr(0, w.find(' ')); if (k != "mount") order.push_back(k); }
        check(order == std::vector<std::string>{"clear-files", "apply", "remove-entries", "bcdboot"}, "single partition: cleared instead of formatted");
        for (const auto& w : s.writes) if (w.rfind("clear-files", 0) == 0) check(w == "clear-files C:\\ keep JY ZFY OS", "single partition: keeps exactly \\JY");
    }
    { auto s = machine(); s.lose_payload = true; const auto r = in_pe(s);
      check(r.outcome == Outcome::failed && s.writes.back().rfind("clear-files", 0) == 0, "single partition: stops if the payload did not survive"); }
    { auto s = machine(); s.parts[1].filesystem = "ReFS"; check(in_pe(s).outcome == Outcome::refused, "single partition: NTFS only"); }
    { auto s = machine(); s.bitlocker[V_WIN] = Encryption::suspended; check(in_pe(s).outcome == Outcome::refused, "single partition: encrypted partition refused"); }
}

// Old BIOS layout: Windows, bootmgr and \\Boot on one active partition.
void test_boot_on_target() {
    auto machine = [] {
        FakeSystem s;
        s.env.windows_volume = V_WIN;
        s.env.firmware = "bios";
        s.parts = {mbr(0x1234, 1048576, 120 * GiB, 0x07, true, "NTFS", V_WIN), mbr(0x1234, 121 * GiB, 200 * GiB, 0x07, false, "NTFS", V_DATA),
                   mbr(0x1234, 321 * GiB, 100 * GiB, 0x07, false, "NTFS", V_NEW)};
        for (const auto& root : {V_WIN, std::wstring(L"C:\\")}) s.files[root + L"bootmgr"] = s.files[root + L"Boot\\BCD"] = {1, "", {}};
        s.files[V_WIN + L"JY\\staging\\x-install.wim"] = {5000, kSha, {true, 2}};
        s.files[L"I:\\sources\\boot.wim"] = {1000, "", {true, 1}};
        s.files[L"C:\\tools\\jy_install_pe.exe"] = s.files[L"C:\\tools\\x86\\jy_install_pe.exe"] = {1, "", {}};
        s.files[L"I:\\boot\\boot.sdi"] = {10, "", {}};
        return s;
    };
    using Changes = std::map<std::string, std::string>;
    auto text = [](FakeSystem& s, const Changes& more = {}) {
        Changes m{{"task.mode", "replace"}, {"task.firmware", "bios"}, {"keep.partition", ""}, {"target.partition", s.tok(V_WIN)},
                  {"boot.partition", s.tok(V_WIN)}, {"target.clear", "files"}};
        for (auto& [k, v] : more) m[k] = v;
        return task_text(s, m);
    };
    auto here = [](FakeSystem& s) { return Changes{{"image.partition", s.tok(V_WIN)}, {"image.path", "\\JY\\staging\\x-install.wim"}}; };
    {
        auto s = machine();
        check(!parse_rejects(text(s)) && !parse_rejects(text(s, here(s))), "boot on target: task accepted, payload elsewhere or beside it");
        check(run(s, text(s, {{"target.clear", ""}}), false).outcome == Outcome::refused && run(s, text(s, {{"target.clear", "format"}}), false).outcome == Outcome::refused, "boot on target: never formatted");
        check(parse_rejects(text(s, {{"task.firmware", "uefi"}})), "boot on target: BIOS only");
        check(parse_rejects(text(s, {{"task.mode", "dual"}, {"keep.partition", s.tok(V_DATA)}})), "boot on target: never for dual");
        auto outside = here(s); outside["image.path"] = "\\x.wim";
        check(parse_rejects(text(s, outside)), "boot on target: payload beside it must be inside \\JY");
    }
    PeRequest q;
    q.iso = L"D:\\x.iso"; q.tool_dir_x64 = L"C:\\tools\\"; q.confirm_code = "7F3A9C21";
    q.loader_id = "{11111111-1111-1111-1111-111111111111}"; q.device_id = "{22222222-2222-2222-2222-222222222222}";
    {
        auto s = machine();
        std::string all;
        const auto r = prepare_pe(text(s), s, q, [&](const std::string& l) { all += l + "\n"; });
        check(r.outcome == Outcome::prepared && s.pe.directory == L"D:\\JY\\pe\\", "boot on target: prepares: " + r.reason);
        check(all.find("除启动文件以外的全部内容") != std::string::npos && all.find("格式化目标分区为") == std::string::npos, "boot on target: the plan says what stays");
        for (const auto& w : s.writes) check(w.rfind("clear", 0) != 0 && w.rfind("format", 0) != 0, "boot on target: preparing deletes nothing");
    }
    {   // marked active, but the computer starts from another disk
        auto s = machine(); s.files.erase(V_WIN + L"Boot\\BCD");
        const auto r = prepare_pe(text(s), s, q, [](const std::string&) {});
        check(r.outcome == Outcome::refused && r.reason.find("改选引导分区") != std::string::npos && s.writes.empty(), "boot on target: active partition without boot files refused");
        s.env.elevated = false;      // cannot look inside \\Boot: not a reason to refuse a rehearsal
        Options o; o.prepare_pe = true;
        check(run_install(parse_task(text(s)), s, o, [](const std::string&) {}).outcome == Outcome::rehearsed, "boot on target: rehearsal without elevation");
    }
    auto in_pe = [&](FakeSystem& s, const Changes& more = {}) {
        const auto t = text(s, more);
        s.env.winpe = true;
        s.env.windows_volume.clear();
        s.in_use.clear();
        if (more.count("image.partition")) s.log_volume = V_WIN;
        Options o;
        o.execute = true;
        o.confirm_code = "7F3A9C21";
        return run_install(parse_task(t), s, o, [](const std::string&) {});
    };
    auto wrote = [](const FakeSystem& s, const std::string& start) {
        for (const auto& w : s.writes) if (w.rfind(start, 0) == 0) return w;
        return std::string();
    };
    const std::string boot = "Boot,bootmgr,BOOTNXT,ntldr,NTDETECT.COM,boot.ini,bootfont.bin";
    for (const bool payload_here : {false, true}) {
        auto s = machine();
        const std::string what = payload_here ? "boot and payload on target: " : "boot on target: ";
        const auto r = in_pe(s, payload_here ? here(s) : Changes{});
        check(r.outcome == Outcome::installed, what + "installs: " + r.reason);
        std::vector<std::string> order;
        for (const auto& w : s.writes) { const auto k = w.substr(0, w.find(' ')); if (k != "mount") order.push_back(k); }
        check(order == std::vector<std::string>{"clear-files", "apply", "remove-entries", "bcdboot"}, what + "cleared instead of formatted");
        check(wrote(s, "clear-files") == "clear-files C:\\ keep " + std::string(payload_here ? "JY," : "") + boot + " ZFY OS", what + "keeps what is needed to come back");
        check(wrote(s, "apply").find(" skip " + boot) != std::string::npos, what + "the image does not replace the boot files");
        check(wrote(s, "bcdboot") == "bcdboot C:\\Windows /s C:\\ bios", what + "bcdboot updates them in place");
    }
    {   // JYPE has just partitioned an empty disk: one active partition, nothing on it
        auto s = machine();
        for (const auto& root : {V_WIN, std::wstring(L"C:\\")}) { s.files.erase(root + L"bootmgr"); s.files.erase(root + L"Boot\\BCD"); }
        const auto fresh = s;
        check(prepare_pe(text(s, {{"target.clear", ""}}), s, q, [](const std::string&) {}).outcome == Outcome::refused && s.writes.empty(), "new boot partition: only from WinPE");
        const auto r = in_pe(s, {{"target.clear", ""}});
        std::vector<std::string> order;
        for (const auto& w : s.writes) { const auto k = w.substr(0, w.find(' ')); if (k != "mount") order.push_back(k); }
        check(r.outcome == Outcome::installed && order == std::vector<std::string>{"format", "apply", "bcdboot"}, "new boot partition: formatted, then bcdboot creates the boot files: " + r.reason);
        check(wrote(s, "apply").find(" skip " + boot) != std::string::npos, "new boot partition: boot files inside the image are left out");
        for (const wchar_t* one : {L"bootmgr", L"ntldr", L"Boot\\BCD"}) {
            auto left = fresh;
            left.files[V_WIN + one] = {1, "", {}};
            check(in_pe(left, {{"target.clear", ""}}).outcome == Outcome::refused && wrote(left, "format").empty(), "new boot partition: anything that starts the computer is not formatted away");
        }
    }
    { auto s = machine(); s.lose_boot = true;
      check(in_pe(s).outcome == Outcome::failed && wrote(s, "apply").empty(), "boot on target: stops if the boot files did not survive"); }
    { auto s = machine(); s.files.erase(V_WIN + L"bootmgr"); check(in_pe(s).outcome == Outcome::refused && wrote(s, "clear-files").empty(), "boot on target: checked again before deleting"); }
    { auto s = machine(); s.parts[0].mbr_active = false; check(in_pe(s).outcome == Outcome::refused, "boot on target: partition must be active"); }
    {   // the kept Windows holds the boot files, the second system goes elsewhere
        auto s = machine();
        s.log_volume = V_DATA;
        const auto r = run(s, task_text(s, {{"task.firmware", "bios"}, {"boot.partition", s.tok(V_WIN)}}), true);
        check(r.outcome == Outcome::installed && wrote(s, "format") == "format T:\\ ZFY OS" && wrote(s, "clear-files").empty() && wrote(s, "apply").find(" skip ") == std::string::npos &&
              wrote(s, "bcdboot") == "bcdboot T:\\Windows /s C:\\ bios keep-default", "boot on kept system: dual formats only the target: " + r.reason);
    }
}

void test_replace_running() {
    const std::string L1 = "{11111111-1111-1111-1111-111111111111}", D1 = "{22222222-2222-2222-2222-222222222222}";
    auto machine = [] {
        FakeSystem s;
        s.env.windows_volume = V_WIN;
        s.files[L"I:\\sources\\boot.wim"] = {1000, "", {true, 1}};
        s.files[L"C:\\tools\\jy_install_pe.exe"] = s.files[L"C:\\tools\\x86\\jy_install_pe.exe"] = {1, "", {}};
        s.files[L"I:\\boot\\boot.sdi"] = {10, "", {}};
        return s;
    };
    auto text = [](FakeSystem& s, std::map<std::string, std::string> more = {}) {
        std::map<std::string, std::string> m{{"task.mode", "replace"}, {"keep.partition", ""}, {"target.partition", s.tok(V_WIN)}};
        for (auto& [k, v] : more) m[k] = v;
        return task_text(s, m);
    };
    auto request = [&] { PeRequest q; q.iso = L"D:\\x.iso"; q.tool_dir_x64 = L"C:\\tools\\"; q.tool_dir_x86 = L"C:\\tools\\x86\\"; q.confirm_code = "7F3A9C21"; q.loader_id = L1; q.device_id = D1; return q; };
    auto prepare = [&](FakeSystem& s, const std::string& t, PeRequest q) { return prepare_pe(t, s, q, [](const std::string&) {}); };
    auto wrote = [](const FakeSystem& s, const std::string& prefix) {
        for (const auto& w : s.writes) if (w.rfind(prefix, 0) == 0) return true;
        return false;
    };
    Options o;
    o.prepare_pe = true;
    auto rehearse = [&](FakeSystem& s, const std::string& t) { return run_install(parse_task(t), s, o, [](const std::string&) {}).outcome; };
    { auto s = machine(); check(rehearse(s, text(s)) == Outcome::rehearsed && s.writes.empty(), "replace running: rehearsal passes, writes nothing"); }
    { auto s = machine(); check(rehearse(s, text(s, {{"target.partition", s.tok(V_NEW)}})) == Outcome::refused, "replace running: only the running Windows"); }
    { auto s = machine(); check(rehearse(s, task_text(s)) == Outcome::refused, "replace running: not for dual tasks"); }
    { auto s = machine(); auto x = o; x.execute = true; x.confirm_code = "7F3A9C21";
      check(run_install(parse_task(text(s)), s, x, [](const std::string&) {}).outcome == Outcome::refused && s.writes.empty(), "replace running: preparing never executes"); }
    { auto s = machine(); s.bitlocker[V_WIN] = Encryption::suspended; check(rehearse(s, text(s)) == Outcome::refused, "replace running: encrypted target refused"); }
    { auto s = machine(); s.bitlocker[V_DATA] = Encryption::active; check(rehearse(s, text(s)) == Outcome::refused, "replace running: unlocked but encrypted payload refused"); }
    {
        auto s = machine();
        const auto t = text(s);
        const auto r = prepare(s, t, request());
        check(r.outcome == Outcome::prepared, "prepare: succeeds: " + r.reason);
        check(!wrote(s, "format") && !wrote(s, "apply") && !wrote(s, "bcdboot") && !wrote(s, "remove"), "prepare: target and boot files untouched");
        check(s.writes.size() >= 2 && s.writes[s.writes.size() - 2] == "create-entry S:\\ D:\\ " + L1 && s.writes.back() == "arm-entry S:\\ " + L1,
              "prepare: entry armed last, image on the payload partition");
        check(wrote(s, "unmount-iso"), "prepare: ISO detached");
        std::map<std::wstring, std::string> inside(s.pe.texts.begin(), s.pe.texts.end());
        check(inside[L"JY\\task.jytask"] == t, "prepare: image carries exactly the rehearsed task");
        const auto ticket = parse_ticket(inside[L"JY\\ticket.txt"]);
        check(ticket.loader_id == L1 && ticket.device_id == D1 && ticket.confirm_code == "7F3A9C21", "prepare: ticket round trip");
        check(s.pe.system_values.size() == 1 && s.pe.system_values[0].strings[0] == L"winpeshl.exe", "prepare: custom PE shells are replaced");
        check(s.pe.source == L"I:\\sources\\boot.wim" && s.pe.directory == L"D:\\JY\\pe\\", "prepare: image built outside the ISO and the target");
    }
    for (const char* step : {"create-entry", "arm-entry"}) {
        auto s = machine(); s.fail_pe = step;
        check(prepare(s, text(s), request()).outcome == Outcome::refused && wrote(s, "remove-entry") && s.writes.back() == "remove-work D:\\",
              std::string("prepare: ") + step + " failure removes the entry");
    }
    for (const auto& [boot_index, expected] : std::map<unsigned, unsigned>{{2, 2}, {1, 1}, {0, 1}, {9, 1}}) {
        auto s = machine(); s.files[L"I:\\sources\\boot.wim"].header = {true, 2, boot_index};
        check(prepare(s, text(s), request()).outcome == Outcome::prepared && s.pe.index == expected,
              "prepare: uses the image the disc starts, boot index " + std::to_string(boot_index));
    }
    { auto s = machine(); s.fail_pe = "build-pe";
      check(prepare(s, text(s), request()).outcome == Outcome::refused && !wrote(s, "create-entry") && wrote(s, "unmount-iso"), "prepare: build failure leaves boot alone"); }
    { auto s = machine(); s.files.erase(L"I:\\boot\\boot.sdi"); check(prepare(s, text(s), request()).outcome == Outcome::refused && !wrote(s, "build-pe"), "prepare: ISO without boot.sdi"); }
    {   // 32-bit Windows on BIOS: the program inside boot.wim follows boot.wim, not the running system
        auto bios = [&] {
            auto s = machine();
            s.env.firmware = "bios";
            s.parts = {mbr(0x1234, 1048576, 500 * 1024 * 1024, 0x07, true, "NTFS", V_ESP),
                       mbr(0x1234, 600 * 1024 * 1024, 120 * GiB, 0x07, false, "NTFS", V_WIN),
                       mbr(0x1234, 121 * GiB, 200 * GiB, 0x07, false, "NTFS", V_DATA),
                       mbr(0x1234, 321 * GiB, 100 * GiB, 0x07, false, "NTFS", V_NEW)};
            return s;
        };
        auto program = [](const FakeSystem& s) { return s.pe.files.empty() ? std::wstring() : s.pe.files[0].first; };
        auto s = bios(); s.pe_arch = "x86"; s.env.cpu_x64 = true;
        const auto t32 = text(s, {{"task.firmware", "bios"}, {"image.architecture", "x86"}}), t64 = text(s, {{"task.firmware", "bios"}});
        check(prepare(s, t32, request()).outcome == Outcome::prepared && program(s) == L"C:\\tools\\x86\\jy_install_pe.exe", "prepare: 32-bit boot.wim gets the 32-bit program");
        s = bios(); s.env.arch = "x86"; s.env.cpu_x64 = true;
        check(prepare(s, t64, request()).outcome == Outcome::prepared && program(s) == L"C:\\tools\\jy_install_pe.exe", "prepare: 64-bit boot.wim from 32-bit Windows");
        s = bios(); s.env.arch = "x86"; s.env.cpu_x64 = false;
        check(prepare(s, t32, request()).outcome == Outcome::refused && !wrote(s, "build-pe"), "prepare: 64-bit boot.wim needs a 64-bit CPU");
        s = bios(); s.pe_arch = "x86"; s.files.erase(L"C:\\tools\\x86\\jy_install_pe.exe");
        check(prepare(s, t32, request()).outcome == Outcome::refused && !wrote(s, "build-pe"), "prepare: missing 32-bit program");
        s = bios(); s.pe_arch = "x86";
        s.files[L"I:\\x86\\sources\\boot.wim"] = {1000, "", {true, 1}};
        auto q = request(); q.iso_prefix = L"x86\\";
        check(prepare(s, t32, q).outcome == Outcome::prepared && s.pe.source == L"I:\\x86\\sources\\boot.wim", "prepare: boot.wim of the chosen architecture");
    }
    {
        auto s = machine();
        const std::pair<std::wstring, std::wstring> font{V_WIN + L"Windows\\Fonts\\msyh.ttc", L"JY\\msyh.ttc"};
        auto has_font = [&] { return std::count(s.pe.files.begin(), s.pe.files.end(), font) == 1; };
        check(prepare(s, text(s), request()).outcome == Outcome::prepared && !has_font(), "prepare: works without the Chinese font");
        s.files[font.first] = {1, "", {}};
        check(prepare(s, text(s), request()).outcome == Outcome::prepared && has_font(), "prepare: brings a Chinese font for foreign media");
    }
    { auto s = machine(); s.pe_arch = "x86"; check(prepare(s, text(s), request()).outcome == Outcome::refused && !wrote(s, "build-pe"), "prepare: boot.wim of another architecture"); }
    { auto s = machine(); auto q = request(); q.confirm_code = "00000000"; check(prepare(s, text(s), q).outcome == Outcome::refused && s.writes.empty(), "prepare: wrong code"); }
    { auto s = machine(); s.env.elevated = false; check(prepare(s, text(s), request()).outcome == Outcome::refused && !wrote(s, "build-pe"), "prepare: needs administrator"); }
    for (const char* bad : {"", "JY-PE-TICKET 1\n", "JY-PE-TICKET 1\nloader = x\ndevice = y\ncode = z\n", "JY-PE-TICKET 1\nformat = C:\n"}) {
        bool threw = false;
        try { parse_ticket(bad); } catch (const std::exception&) { threw = true; }
        check(threw, "ticket: malformed text rejected");
    }
    {
        auto s = machine();
        const auto image = s.parts[2];
        check(pe_progress(s, image, "t1") == PeProgress::fresh, "progress: fresh");
        s.files[V_DATA + L"JY\\tasks\\t1.started"] = {1, "", {}};
        check(pe_progress(s, image, "t1") == PeProgress::interrupted && pe_progress(s, image, "t2") == PeProgress::fresh, "progress: interrupted, per task");
        s.files[V_DATA + L"JY\\tasks\\t1.done"] = {1, "", {}};
        check(pe_progress(s, image, "t1") == PeProgress::finished, "progress: finished wins over started");
        mark_pe_progress(s, image, "t1", PeProgress::finished);
        check(s.log.size() == 1, "progress: remembered on the payload partition");
    }
    {   // inside WinPE: re-armed before the first write, old entries removed before bcdboot
        auto s = machine();
        s.env.winpe = true;
        s.env.windows_volume.clear();
        s.in_use.clear();
        Options x;
        x.execute = true;
        x.confirm_code = "7F3A9C21";
        x.before_write = [&](const std::wstring& b) { s.arm_pe_entry(b, "uefi", L1); };
        check(run_install(parse_task(text(s)), s, x, [](const std::string&) {}).outcome == Outcome::installed, "in WinPE: installs");
        std::vector<std::string> order;
        for (const auto& w : s.writes) { const auto k = w.substr(0, w.find(' ')); if (k != "mount") order.push_back(k); }
        check(order == std::vector<std::string>{"arm-entry", "format", "apply", "remove-entries", "bcdboot"}, "in WinPE: order of writes");
        auto f = machine();
        f.env.winpe = true; f.env.windows_volume.clear(); f.in_use.clear(); f.fail_pe = "arm-entry";
        x.before_write = [&](const std::wstring& b) { f.arm_pe_entry(b, "uefi", L1); };
        check(run_install(parse_task(text(f)), f, x, [](const std::string&) {}).outcome == Outcome::installed && any_contains(f.log, "断电"), "in WinPE: failing to re-arm is only a warning");
    }
    { FakeSystem s; run(s, task_text(s), true); check(!wrote(s, "remove-entries"), "dual: never removes other systems' entries"); }
}

void test_staging() {
    FakeSystem s;
    const auto& parts = s.parts;   // ESP, WIN (running), DATA, NEW
    std::map<std::wstring, unsigned long long> free{{V_WIN, 40 * GiB}, {V_DATA, 150 * GiB}, {V_NEW, 90 * GiB}, {V_ESP, 50 * 1024 * 1024}};
    std::set<std::wstring> windows{V_WIN};
    auto f = [&](const Partition& p) { return free.count(p.volume) ? free.at(p.volume) : 0ULL; };
    auto w = [&](const Partition& p) { return windows.count(p.volume) > 0; };
    const auto wim = 8 * GiB;
    check(choose_staging(parts, V_WIN, wim, f, w).index == 1, "staging: running Windows preferred when it has room");
    free[V_WIN] = 8 * GiB;   // 8 GiB file + 1 GiB margin does not fit
    check(choose_staging(parts, V_WIN, wim, f, w).index == 2, "staging: else the roomiest partition without Windows");
    windows.insert(V_DATA);
    check(choose_staging(parts, V_WIN, wim, f, w).index == 3, "staging: partitions without Windows before ones with Windows");
    free[V_NEW] = 1 * GiB;
    check(choose_staging(parts, V_WIN, wim, f, w).index == 2, "staging: a Windows partition only as last resort");
    free[V_DATA] = 2 * GiB;
    const auto none = choose_staging(parts, V_WIN, wim, f, w);
    check(none.index == -1 && none.reason.find("9 GiB") != std::string::npos, "staging: nothing fits -> reason with sizes");
    check(choose_staging(parts, L"", wim, [](const Partition&) { return 100 * GiB; }, w).index != 0, "staging: never the ESP (FAT32)");

    check(staged_relative_path(L"G:\\ISO\\ZFY_OS_ALPHA.iso", L"sources\\install.wim") == L"\\JY\\staging\\ZFY_OS_ALPHA-install.wim",
          "staging path: wim keeps the ISO name");
    {
        const auto rel = staged_relative_path(L"D:\\x\\中文 系统..v2.iso", L"sources\\INSTALL.ESD");
        check(rel.find(L"..") == std::wstring::npos && rel.size() > 12 && rel.substr(rel.size() - 12) == L"-install.esd",
              "staging path: no '..', esd suffix kept");
    }
    {
        FakeSystem t;
        const auto rel = narrow(staged_relative_path(L"D:\\x\\中文 系统..v2.iso", L"sources\\install.esd"));
        check(!parse_rejects(task_text(t, {{"image.path", rel}})), "staging path: accepted by the task format");
    }
}

WimHeader split_header(unsigned part, unsigned parts, const char* set = "SET-A") {
    WimHeader h{true, 2};
    h.part = part; h.parts = parts; h.set_id = set;
    return h;
}

void test_split_image() {
    check(part_path(L"D:\\a.b\\install.swm", 1) == L"D:\\a.b\\install.swm" && part_path(L"D:\\a.b\\install.swm", 2) == L"D:\\a.b\\install2.swm" &&
              part_path(L"\\JY\\staging\\x-install.swm", 12) == L"\\JY\\staging\\x-install12.swm" && part_path(L"D:\\a.b\\install", 2) == L"D:\\a.b\\install2",
          "split: names of the parts");
    {
        std::vector<int> seen;
        const Progress whole = [&](int p) { seen.push_back(p); };
        const std::vector<unsigned long long> sizes{3000, 1000};
        part_progress(sizes, 0, whole)(0);
        part_progress(sizes, 0, whole)(100);
        part_progress(sizes, 1, whole)(50);
        part_progress(sizes, 1, whole)(100);
        check(seen == std::vector<int>{0, 75, 87, 100}, "split: one progress over all parts, weighted by size");
    }
    const std::wstring first = V_DATA + L"JY\\install.swm", second = V_DATA + L"JY\\install2.swm", third = V_DATA + L"JY\\install3.swm";
    const std::string sha2(64, 'b'), sha3(64, 'c');
    const auto fresh = [&] {
        FakeSystem s;
        s.files.clear();
        s.files[first] = {5000, kSha, split_header(1, 3)};
        s.files[second] = {5000, sha2, split_header(2, 3)};
        s.files[third] = {700, sha3, split_header(3, 3)};
        s.files[V_WIN + L"Windows\\System32\\config\\SYSTEM"] = {1, "", {}};
        return s;
    };
    const auto why = [&](FakeSystem& s, const std::wstring& file) {
        try { return std::to_string(image_files(s, file).size()); } catch (const std::exception& e) { return std::string(e.what()); }
    };
    {
        auto s = fresh();
        check(image_files(s, first) == std::vector<std::wstring>{first, second, third}, "split: all files found from the first");
        check(has(why(s, second), "第 2 个文件") && has(why(s, second), "install.swm"), "split: choosing install2.swm says what to choose");
        s.files[third].header = split_header(3, 3, "SET-B");
        check(has(why(s, first), "install3.swm") && has(why(s, first), "不是同一套"), "split: part of another image");
        s.files[third].header = split_header(2, 3);
        check(has(why(s, first), "install3.swm"), "split: part in the wrong place");
        s.files[third].header = {};
        check(has(why(s, first), "install3.swm"), "split: damaged part");
        s.files.erase(second);
        check(has(why(s, first), "缺少 install2.swm"), "split: missing part is named");
        s.files[first].header = split_header(1, 100);
        check(has(why(s, first), "100"), "split: too many parts");
        s.files[first].header = {true, 2};
        check(why(s, first) == "1", "split: a .swm with a single part is an ordinary image");
        s.files[V_DATA + L"JY\\renamed.wim"] = {5000, kSha, split_header(1, 3)};
        check(has(why(s, V_DATA + L"JY\\renamed.wim"), ".swm"), "split: parts under another extension refused");
    }
    // The task names every part; nothing is written unless all of them are right.
    FakeSystem base = fresh();
    const auto part = [](const std::string& size, const std::string& sha) { return size + " " + sha; };
    const auto text = [&](std::map<std::string, std::string> more) {
        std::map<std::string, std::string> o{{"image.path", "\\JY\\install.swm"}, {"image.part2", part("5000", sha2)}, {"image.part3", part("700", sha3)}};
        for (auto& [k, v] : more) o[k] = v;
        return task_text(base, o);
    };
    const auto good = text({});
    {
        const auto t = parse_task(good);
        check(t.more_parts.size() == 2 && t.more_parts[0].size == 5000 && t.more_parts[0].sha256 == sha2 && t.more_parts[1].size == 700 && t.more_parts[1].sha256 == sha3,
              "split task: parts read in order");
        check(parse_rejects(text({{"image.part2", ""}})), "split task: gap in the part numbers");
        check(parse_rejects(text({{"image.path", "\\JY\\install.wim"}})), "split task: parts need a .swm");
        check(parse_rejects(text({{"image.part3", "700"}})) && parse_rejects(text({{"image.part3", part("0", sha3)}})) &&
                  parse_rejects(text({{"image.part3", part("700", "abc")}})) && parse_rejects(text({{"image.part3", part("700", sha3) + " x"}})),
              "split task: malformed part");
        check(!parse_rejects(text({{"image.part2", ""}, {"image.part3", ""}})), "split task: a single .swm");
    }
    {
        auto s = fresh();
        std::vector<std::string> lines;
        const auto r = run(s, good, false, "", &lines);
        const auto count = std::count_if(lines.begin(), lines.end(), [&](const std::string& l) { return has(l, "3 个分卷"); });
        check(r.outcome == Outcome::rehearsed && s.writes.empty() && count == 1, "split: rehearsal passes without writing");
    }
    {
        auto s = fresh();
        const auto r = run(s, good, true);
        const auto applied = std::find_if(s.writes.begin(), s.writes.end(), [](const std::string& w) { return w.rfind("apply ", 0) == 0; });
        check(r.outcome == Outcome::installed && applied != s.writes.end() && has(*applied, "install.swm") && has(*applied, "install2.swm") && has(*applied, "install3.swm"),
              "split: all parts handed to the apply step");
    }
    const auto refused = [&](const char* name, const std::string& task, const std::function<void(FakeSystem&)>& change, const char* reason) {
        auto s = fresh();
        change(s);
        const auto r = run(s, task, true);
        const bool written = std::any_of(s.writes.begin(), s.writes.end(), [](const std::string& w) { return w.rfind("mount ", 0) != 0; });
        check(r.outcome == Outcome::refused && !written && has(r.reason, reason), std::string("split refused before writing: ") + name);
    };
    refused("missing part", good, [&](FakeSystem& s) { s.files.erase(second); }, "install2.swm");
    refused("part of another size", good, [&](FakeSystem& s) { s.files[third].size = 701; }, "install3.swm");
    refused("part with other content", good, [&](FakeSystem& s) { s.files[third].sha = sha2; }, "install3.swm");
    refused("part of another set", good, [&](FakeSystem& s) { s.files[second].header.set_id = "SET-B"; }, "不是同一套");
    refused("task lists too few parts", text({{"image.part3", ""}}), [](FakeSystem&) {}, "3 个");
    refused("parts under a plain task", text({{"image.part2", ""}, {"image.part3", ""}}), [](FakeSystem&) {}, "3 个");
    refused("single file under a task with parts", good, [&](FakeSystem& s) { s.files[first].header = split_header(1, 1); }, "只有一个文件，任务记录 3 个分卷");
    refused("task starts with another part", good, [&](FakeSystem& s) { s.files[first].header = split_header(2, 3); }, "是第 2 个分卷，任务里要写第一个");
    refused("component cannot read it", good, [](FakeSystem& s) { s.unreadable = "simulated"; }, "simulated");
}

void test_iso_layout() {
    auto reject = [](FakeSystem& s) { try { find_iso_payloads(s, L"I:\\"); return false; } catch (const std::exception&) { return true; } };
    {
        FakeSystem s;
        check(reject(s), "iso: nothing to install");
        s.files[L"I:\\sources\\install.swm"] = {1, "", {}};
        check(reject(s), "iso: damaged split image refused");
        s.files[L"I:\\sources\\install.esd"] = {4000, "", {}};
        s.files[L"I:\\sources\\boot.wim"] = {500, "", {}};
        auto found = find_iso_payloads(s, L"I:\\");
        check(found.size() == 1 && found[0].prefix.empty() && found[0].image == L"sources\\install.esd" && found[0].image_size == 4000 &&
                  found[0].boot_size == 500, "iso: esd");
        s.files[L"I:\\sources\\install.wim"] = {5000, "", {}};
        found = find_iso_payloads(s, L"I:\\");
        check(found.size() == 1 && found[0].image == L"sources\\install.wim" && found[0].parts == 1, "iso: wim preferred over esd");
    }
    {
        FakeSystem s;
        s.files[L"I:\\sources\\install.swm"] = {3000, "", split_header(1, 3)};
        s.files[L"I:\\sources\\install2.swm"] = {3000, "", split_header(2, 3)};
        check(reject(s), "iso: split image with a missing part refused");
        s.files[L"I:\\sources\\install3.swm"] = {500, "", split_header(3, 3)};
        const auto found = find_iso_payloads(s, L"I:\\");
        check(found.size() == 1 && found[0].image == L"sources\\install.swm" && found[0].parts == 3 && found[0].image_size == 6500, "iso: split image, size of all parts");
        check(staged_relative_path(L"D:\\ZFY.iso", found[0].image) == L"\\JY\\staging\\ZFY-install.swm", "iso: staged name keeps .swm");
    }
    {
        FakeSystem s;
        s.files[L"I:\\x64\\sources\\install.esd"] = {4000, "", {}};
        s.files[L"I:\\x86\\sources\\install.esd"] = {3000, "", {}};
        s.files[L"I:\\x86\\sources\\boot.wim"] = {300, "", {}};
        s.arch_of[L"I:\\x86\\sources\\install.esd"] = "x86";
        const auto found = find_iso_payloads(s, L"I:\\");
        check(found.size() == 2 && found[0].images[0].architecture == "x64" && found[1].images[0].architecture == "x86" &&
                  found[1].prefix == L"x86\\" && found[1].boot_size == 300 && found[0].boot_size == 0, "iso: media for both architectures");
        const auto a = staged_relative_path(L"D:\\w10.iso", found[0].image), b = staged_relative_path(L"D:\\w10.iso", found[1].image);
        check(a == L"\\JY\\staging\\w10-x64-install.esd" && b == L"\\JY\\staging\\w10-x86-install.esd", "iso: separate staged copies per architecture");
    }
    Environment e;
    auto ok = [&](const char* firmware, const char* running, bool cpu, const char* image) {
        e.firmware = firmware; e.arch = running; e.cpu_x64 = cpu;
        return architecture_problem(e, image).empty();
    };
    check(ok("uefi", "x64", true, "x64") && !ok("uefi", "x64", true, "x86"), "architecture: 64-bit UEFI");
    check(ok("uefi", "x86", true, "x86") && !ok("uefi", "x86", true, "x64"), "architecture: 32-bit UEFI, even with a 64-bit CPU");
    check(ok("bios", "x86", false, "x86") && !ok("bios", "x86", false, "x64") && ok("bios", "x86", true, "x64") && ok("bios", "x64", true, "x86"),
          "architecture: BIOS depends on the CPU only");
    check(!ok("bios", "x64", true, "arm64"), "architecture: arm64 unsupported");
}

// Installing in WinPE straight from the disc or USB drive it was started from.
void test_medium() {
    const std::wstring V_USB = L"\\\\?\\Volume{usb}\\";
    const auto pe = [&](FakeSystem& s) {
        s.env.winpe = true;
        s.in_use = {L"\\\\?\\Volume{ram}\\"};
        s.task_volume = L"\\\\?\\Volume{ram}\\";
        s.log_volume = L"X:\\";
        s.volume_by_root[L"E:\\"] = V_USB;
        s.files.clear();
        s.files[L"E:\\sources\\install.wim"] = {5000, kSha, {true, 2}};
    };
    const std::map<std::string, std::string> medium{{"image.medium", "yes"}, {"image.path", "\\sources\\install.wim"}};
    const auto with = [&](std::map<std::string, std::string> more) { for (const auto& m : medium) more.insert(m); return more; };
    const auto go = [&](FakeSystem& s, const std::string& text, bool execute, const std::wstring& root = L"E:\\", const std::wstring& file = L"") {
        Options o;
        o.execute = execute;
        o.confirm_code = "7F3A9C21";
        o.medium_root = root;
        o.medium_file = file;
        o.medium_logs = L"X:\\JY\\logs\\";
        return run_install(parse_task(text), s, o, [](const std::string&) {});
    };
    {
        FakeSystem s;
        check(!parse_rejects(task_text(s, medium)), "medium: accepted instead of a partition");
        check(parse_rejects(task_text(s, with({{"image.partition", s.tok(V_DATA)}}))), "medium: not together with a partition");
        check(parse_rejects(task_text(s, with({{"image.medium", "E:"}}))), "medium: a drive letter is no answer");
        check(parse_rejects(task_text(s, with({{"task.copy_drivers", "yes"}}))), "medium: no drivers");
        check(parse_rejects(task_text(s, with({{"target.partition", ""}, {"target.carve_from", s.tok(V_WIN)}, {"target.carve_bytes", std::to_string(60 * GiB)}}))), "medium: no taking space");
        check(parse_rejects(task_text(s, with({{"task.mode", "replace"}, {"keep.partition", ""}, {"target.clear", "files"}}))), "medium: nothing to keep on the target");
    }
    {
        FakeSystem s;
        pe(s);
        check(go(s, task_text(s, medium), false).outcome == Outcome::rehearsed && s.writes.empty() && s.log.empty(), "medium: rehearsal writes nothing");
        const auto r = go(s, task_text(s, medium), true);
        check(r.outcome == Outcome::installed, "medium: second system installed");
        check(s.writes == std::vector<std::string>{"mount T:\\", "mount S:\\", "format T:\\ ZFY OS",
                  "apply E:\\sources\\install.wim #1 -> T:\\ scratch T:\\JY\\scratch\\", "remove-work T:\\ all",
                  "bcdboot T:\\Windows /s S:\\ uefi keep-default", "copy X:\\JY\\logs\\selftest-01.log T:\\JY\\logs\\selftest-01.log"},
              "medium: temporary files on the target, log copied in the end");
        check(!s.log.empty(), "medium: logged in WinPE meanwhile");
    }
    {
        FakeSystem s;
        pe(s);
        const auto r = go(s, task_text(s, with({{"task.mode", "replace"}, {"keep.partition", ""}, {"target.partition", s.tok(V_WIN)}})), true);
        check(r.outcome == Outcome::installed && s.writes[2] == "format C:\\ ZFY OS", "medium: old Windows replaced from WinPE");
    }
    {   // the date inside boot.stl decides whether JYPE's list replaces the one on the disk
        const auto list = [](const std::string& date) { return std::string("\x30\x82\x2E\xE5\x06\x09sequence", 14) + "\x17\x0D" + date + "\x17\x0D" "350623220401Z"; };
        check(revocation_list_date(list("260518174441Z")) == "260518174441Z", "boot.stl: its own date, not that of a certificate");
        check(revocation_list_date(list("231201101010Z")) < revocation_list_date(list("260518174441Z")), "boot.stl: dates compare as text");
        check(revocation_list_date("").empty() && revocation_list_date("MZ\x17\x0D" "260518174441Z").empty() &&
              revocation_list_date(list("26051817444")).empty() && revocation_list_date("\x30\x17\x0D" "2605").empty(), "boot.stl: anything else has no date");
    }
    {   // JYPE brings a boot manager that computers without the old certificate need
        FakeSystem s;
        pe(s);
        s.has_new_boot_manager = true;
        check(go(s, task_text(s, medium), true).outcome == Outcome::installed && s.writes[5].find("bcdboot") == 0 && s.writes[6] == "boot-manager S:\\", "boot manager: renewed after bcdboot");
        FakeSystem w;
        w.has_new_boot_manager = true;
        run(w, task_text(w), true);
        check(!any_contains(w.writes, "boot-manager"), "boot manager: left alone in the full Windows");
        FakeSystem f;
        pe(f);
        f.fail_boot_manager = true;
        check(go(f, task_text(f, medium), true).outcome == Outcome::installed, "boot manager: only a warning when it fails");
    }
    {   // a folder on the disc, and a virtual drive that has no volume name
        FakeSystem s;
        pe(s);
        s.volume_by_root[L"E:\\"] = L"";
        s.files[L"E:\\ZFY\\sources\\install.wim"] = {5000, kSha, {true, 2}};
        check(go(s, task_text(s, medium), true, L"E:\\ZFY\\").outcome == Outcome::installed && s.writes[3].find("apply E:\\ZFY\\sources") == 0, "medium: folder, unnamed volume");
    }
    const auto refused = [&](const char* name, const std::function<void(FakeSystem&)>& change, const std::wstring& root = L"E:\\", const std::wstring& file = L"") {
        FakeSystem s;
        pe(s);
        change(s);
        check(go(s, task_text(s, medium), true, root, file).outcome == Outcome::refused && s.writes.empty(), std::string("medium: ") + name);
    };
    refused("refused in the full Windows", [](FakeSystem& s) { s.env.winpe = false; });
    refused("refused without knowing where it is", [](FakeSystem&) {}, L"");
    refused("another disc is not accepted", [](FakeSystem& s) { s.files[L"E:\\sources\\install.wim"].sha = std::string(64, 'b'); });
    refused("removed meanwhile", [](FakeSystem& s) { s.files.clear(); });
    refused("cannot be its own target", [](FakeSystem& s) { s.volume_by_root[L"E:\\"] = V_NEW; });
    {
        FakeSystem s;
        pe(s);
        s.volume_by_root[L"E:\\"] = V_NEW;
        check(has(go(s, task_text(s, medium), true).reason, "目标分区就是安装介质本身"), "medium: says that the target is the medium");
    }
    refused("ISO file on the target", [](FakeSystem& s) { s.volume_by_root[L"T:\\"] = V_NEW; }, L"E:\\", L"T:\\ZFY.iso");
    {
        FakeSystem s;
        pe(s);
        s.fail_apply = true;
        check(go(s, task_text(s, medium), true).outcome == Outcome::failed && s.writes.back().find("copy X:\\JY\\logs") == 0, "medium: log kept after a failure");
        FakeSystem f;
        pe(f);
        f.fail_format = true;
        check(go(f, task_text(f, medium), true).outcome == Outcome::failed && f.writes.back().find("format") == 0, "medium: no log on a target that was not formatted");
    }

    const auto disc = [](FakeSystem& s, const std::wstring& root) { s.files[root + L"sources\\install.esd"] = {1, "", {}}; };
    {
        FakeSystem s;
        s.files.clear();
        s.drives = {L"C:\\", L"E:\\", L"F:\\"};
        check(find_medium(s, L"E:\\", false).root.empty() && find_medium(s, L"X:\\JY\\", true).root.empty(), "find medium: none");
        disc(s, L"E:\\");
        check(find_medium(s, L"E:\\", false).root == L"E:\\" && find_medium(s, L"E:\\JY\\x86\\", false).root == L"E:\\", "find medium: the program's own disc");
        check(find_medium(s, L"C:\\Tools\\", false).root.empty(), "find medium: in Windows other drives are not searched");
        check(find_medium(s, L"X:\\Program Files\\JY\\", true).root == L"E:\\", "find medium: WinPE finds the only one");
        disc(s, L"D:\\ZFY\\");
        check(find_medium(s, L"D:\\ZFY\\", false).root == L"D:\\ZFY\\", "find medium: unpacked into a folder");
        disc(s, L"C:\\");
        const auto two = find_medium(s, L"X:\\JY\\", true);
        check(two.root.empty() && two.candidates == std::vector<std::wstring>{L"C:\\", L"E:\\"}, "find medium: two, no guessing");
        s.started_from = L"e:\\";
        check(find_medium(s, L"X:\\JY\\", true).root == L"E:\\", "find medium: two, the one WinPE was started from");
        s.started_from = L"G:\\";
        check(find_medium(s, L"X:\\JY\\", true).root.empty(), "find medium: started from something else, still no guessing");
        FakeSystem b;
        b.files.clear();
        b.files[L"E:\\x86\\sources\\install.swm"] = {1, "", {}};
        check(find_medium(b, L"E:\\", false).root == L"E:\\", "find medium: media for both architectures");
        check(find_medium(b, L"", false).root.empty() && find_medium(b, L"E:", false).root.empty(), "find medium: odd start folders");
    }
    {
        FakeSystem s;
        { const OpenMedium m(s, L"E:\\"); check(m.root() == L"E:\\" && s.writes.empty(), "open medium: a drive is used as it is"); }
        { const OpenMedium m(s, L"D:\\ZFY.iso"); check(m.root() == L"I:\\", "open medium: an ISO is attached"); }
        check(s.writes == std::vector<std::string>{"mount-iso", "unmount-iso"}, "open medium: and detached, only the ISO");
        check(staged_relative_path(L"E:\\", L"sources\\install.wim") == L"\\JY\\staging\\image-install.wim", "staging path: from a drive");
    }
}

// setup.exe carries the programs behind its own code.
void test_pack() {
    const auto damaged = [](const std::string& data) { try { read_pack(data); return false; } catch (const std::runtime_error&) { return true; } };
    const std::vector<PackedFile> files{{"jy_install_gui.exe", std::string("MZ\0\x01gui", 7)}, {"allow-write.flag", ""}, {"x86\\libstdc++-6.dll", std::string(300, 'x')}};
    const auto packed = append_pack("starter", files);
    const auto back = read_pack(packed);
    check(packed.rfind("starter", 0) == 0 && back.size() == 3, "pack: starter stays in front");
    bool same = back.size() == files.size();
    for (size_t i = 0; same && i < files.size(); ++i) same = back[i].name == files[i].name && back[i].data == files[i].data;
    check(same, "pack: every file comes back, empty ones too");
    check(damaged("") && damaged("starter") && damaged(append_pack("starter", {})), "pack: nothing inside");
    check(damaged(packed.substr(0, packed.size() - 1)) && damaged(packed + "x"), "pack: cut off or extended");
    bool all = true;
    for (size_t i = 7; i < packed.size(); ++i) { auto broken = packed; broken[i] = static_cast<char>(broken[i] ^ 0x40); all = all && damaged(broken); }
    check(all, "pack: any changed byte is noticed");
    for (const char* name : {"..\\x.dll", "\\x.dll", "C:\\x.dll", "x86\\", "a/b", "", "a\\\\b"}) {
        bool refused = false;
        try { append_pack("s", {{name, "x"}}); } catch (const std::runtime_error&) { refused = true; }
        check(refused, std::string("pack: name refused: ") + name);
    }
}

void test_wim_xml() {
    const std::wstring xml =
        L"<WIM><TOTALBYTES>1</TOTALBYTES>"
        L"<IMAGE INDEX=\"1\"><TOTALBYTES>19327352832</TOTALBYTES><WINDOWS><ARCH>9</ARCH><EDITIONID>Core</EDITIONID>"
        L"<LANGUAGES><LANGUAGE>zh-CN</LANGUAGE><DEFAULT>zh-CN</DEFAULT></LANGUAGES></WINDOWS>"
        L"<NAME>Windows 11 &amp; Home</NAME></IMAGE>"
        L"<IMAGE INDEX=\"2\"><WINDOWS><ARCH>0</ARCH></WINDOWS><NAME>Win10 x86</NAME></IMAGE>"
        L"<IMAGE INDEX=\"x\"><NAME>bad index</NAME></IMAGE>"
        L"<IMAGE INDEX=\"3\"><WINDOWS><ARCH>12</ARCH></WINDOWS></IMAGE></WIM>";
    const auto images = parse_wim_xml(xml);
    check(images.size() == 3, "wim xml: three valid images, bad index skipped");
    if (images.size() == 3) {
        check(images[0].index == 1 && images[0].architecture == "x64" && images[0].total_bytes == 19327352832ULL &&
              images[0].name == L"Windows 11 & Home" && images[0].edition == L"Core" && images[0].language == L"zh-CN",
              "wim xml: image 1 fields + entity + language");
        check(images[1].architecture == "x86" && images[1].total_bytes == 0, "wim xml: x86, unknown size");
        check(images[2].architecture == "arm64" && images[2].name.empty(), "wim xml: arm64, no name");
    }
    check(parse_wim_xml(L"not xml").empty(), "wim xml: garbage yields nothing");
}

void test_drivers() {
    const std::map<std::string, std::string> on{{"task.copy_drivers", "yes"}};
    auto order = [](const FakeSystem& s) {
        std::vector<std::string> kinds;
        for (const auto& w : s.writes) { const auto k = w.substr(0, w.find(' ')); if (k != "mount") kinds.push_back(k); }
        return kinds;
    };
    using Order = std::vector<std::string>;
    {
        FakeSystem s;
        check(!parse_task(task_text(s)).copy_drivers && parse_task(task_text(s, on)).copy_drivers, "drivers: off unless the task says so");
        check(parse_rejects(task_text(s, {{"task.copy_drivers", "maybe"}})), "drivers: only yes or no");
        run(s, task_text(s, {{"task.copy_drivers", "no"}}), true);
        check(order(s) == Order{"format", "apply", "bcdboot"}, "drivers: nothing happens without the option");
    }
    {
        FakeSystem s;
        std::vector<std::string> lines;
        check(run(s, task_text(s, on), false, "", &lines).outcome == Outcome::rehearsed && s.writes.empty(), "drivers: rehearsal writes nothing");
        check(any_contains(lines, "3 个第三方驱动") && any_contains(lines, "装入当前系统的驱动"), "drivers: rehearsal says how many and what will happen");
        lines.clear();
        check(run(s, task_text(s, on), true, "7F3A9C21", &lines).outcome == Outcome::installed, "drivers: dual installs");
        check(order(s) == Order{"export-drivers", "format", "apply", "add-drivers", "bcdboot", "remove-drivers"}, "drivers: exported before formatting, added after applying");
        check(any_contains(s.writes, "add-drivers T:\\ D:\\JY\\drivers\\selftest-01\\ log D:\\JY\\logs\\selftest-01-dism.log"), "drivers: added to the target from the payload partition");
        check(any_contains(lines, "完成 · 装入驱动") && s.exported.empty(), "drivers: reported, and the copy is removed");
    }
    {
        FakeSystem s;
        s.fail_export = true;
        check(run(s, task_text(s, on), true).outcome == Outcome::refused && !any_contains(s.writes, "format"), "drivers: a failed export stops before formatting");
    }
    {
        FakeSystem s;
        s.driver_problem = "simulated DISM failure";
        std::vector<std::string> lines;
        check(run(s, task_text(s, on), true, "7F3A9C21", &lines).outcome == Outcome::installed, "drivers: failing to add them does not fail the install");
        check(any_contains(lines, "警告 · 驱动没有全部装进新系统：simulated DISM failure") && order(s).back() == "remove-drivers" && any_contains(s.writes, "bcdboot"),
              "drivers: but it is a warning, and the system still gets its boot files");
    }
    {
        FakeSystem s;
        s.fail_apply = true;
        check(run(s, task_text(s, on), true).outcome == Outcome::failed && s.exported.empty(), "drivers: copy removed after a failed install as well");
    }
    { FakeSystem s; s.env.arch = "x86"; s.env.firmware = "bios";
      s.parts = {mbr(1, 1048576, 500 * 1024 * 1024, 0x07, true, "NTFS", V_ESP), mbr(1, 600 * 1024 * 1024, 120 * GiB, 0x07, false, "NTFS", V_WIN),
                 mbr(1, 121 * GiB, 200 * GiB, 0x07, false, "NTFS", V_DATA), mbr(1, 321 * GiB, 100 * GiB, 0x07, false, "NTFS", V_NEW)};
      const auto t = task_text(s, {{"task.copy_drivers", "yes"}, {"task.firmware", "bios"}});
      check(run(s, t, false).outcome == Outcome::refused, "drivers: not from 32-bit to 64-bit Windows");
      check(run(s, task_text(s, {{"task.firmware", "bios"}}), false).outcome == Outcome::rehearsed, "drivers: that install itself is fine without them"); }
    { FakeSystem s; s.packages = {}; check(run(s, task_text(s, on), false).outcome == Outcome::refused, "drivers: refused when there are none"); }
    { FakeSystem s; s.packages.bytes = 5 * GiB; s.free = 5 * GiB; expect_refused(s, task_text(s, on), true, "drivers: no room for the copy"); }

    // Replacing the running Windows: exported before the restart, installed in WinPE.
    auto replace = [&](FakeSystem& s) { return task_text(s, {{"task.mode", "replace"}, {"keep.partition", ""}, {"target.partition", s.tok(V_WIN)}, {"task.copy_drivers", "yes"}}); };
    auto machine = [] {
        FakeSystem s;
        s.env.windows_volume = V_WIN;
        s.files[L"I:\\sources\\boot.wim"] = {1000, "", {true, 1}};
        s.files[L"I:\\boot\\boot.sdi"] = {10, "", {}};
        s.files[L"C:\\tools\\jy_install_pe.exe"] = {1, "", {}};
        return s;
    };
    PeRequest q;
    q.iso = L"D:\\x.iso"; q.tool_dir_x64 = L"C:\\tools\\"; q.confirm_code = "7F3A9C21";
    q.loader_id = "{11111111-1111-1111-1111-111111111111}"; q.device_id = "{22222222-2222-2222-2222-222222222222}";
    const Reporter quiet = [](const std::string&) {};
    {
        auto s = machine();
        const auto t = replace(s);
        check(prepare_pe(t, s, q, quiet).outcome == Outcome::prepared && s.pe.needs_dism, "drivers: prepared, and WinPE must have DISM");
        check(order(s) == Order{"export-drivers", "mount-iso", "build-pe", "copy", "unmount-iso", "create-entry", "arm-entry"}, "drivers: exported while the old system runs");
        // The same machine after the restart.
        s.writes.clear();
        s.env.winpe = true; s.env.windows_volume.clear(); s.in_use.clear(); s.packages = {};
        Options x;
        x.execute = true;
        x.confirm_code = "7F3A9C21";
        check(run_install(parse_task(t), s, x, quiet).outcome == Outcome::installed, "drivers: WinPE installs");
        check(order(s) == Order{"format", "apply", "add-drivers", "remove-entries", "bcdboot"}, "drivers: WinPE adds them and keeps the copy for a retry");
        // Copy lost: before the first write that is a reason to go back, afterwards it is not.
        s.exported.clear();
        s.writes.clear();
        check(run_install(parse_task(t), s, x, quiet).outcome == Outcome::refused && order(s).empty(), "drivers: missing in WinPE, old system still there");
        x.old_system_gone = true;
        check(run_install(parse_task(t), s, x, quiet).outcome == Outcome::installed && !any_contains(s.writes, "add-drivers"), "drivers: missing after a power cut does not block the install");
    }
    {
        auto s = machine();
        const auto t = replace(s);
        prepare_pe(t, s, q, quiet);
        cancel_pe(t, s, q);
        check(s.exported.empty(), "drivers: cancelling removes the copy");
        s.fail_pe = "arm-entry";
        check(prepare_pe(t, s, q, quiet).outcome == Outcome::refused && s.exported.empty(), "drivers: so does a failed preparation");
        s.fail_pe.clear(); s.fail_export = true; s.writes.clear();
        check(prepare_pe(t, s, q, quiet).outcome == Outcome::refused && !any_contains(s.writes, "create-entry") && !any_contains(s.writes, "build-pe"), "drivers: failed export prepares nothing");
    }
    { auto s = machine(); prepare_pe(task_text(s, {{"task.mode", "replace"}, {"keep.partition", ""}, {"target.partition", s.tok(V_WIN)}}), s, q, quiet);
      check(!s.pe.needs_dism && !any_contains(s.writes, "drivers"), "drivers: WinPE needs no DISM without the option"); }
}

void test_failures_after_write() {
    {
        FakeSystem s;
        s.fail_apply = true;
        const auto r = run(s, task_text(s), true);
        check(r.outcome == Outcome::failed, "apply failure reported as failed");
        bool boot = false;
        for (const auto& w : s.writes) boot = boot || w.rfind("bcdboot", 0) == 0;
        check(!boot, "apply failure: boot configuration not touched");
        check(!s.log.empty() && s.log.back().find("日志") != std::string::npos, "apply failure: log names its location");
    }
    {
        FakeSystem s;
        s.apply_writes_windows = false;
        const auto r = run(s, task_text(s), true);
        check(r.outcome == Outcome::failed, "missing Windows after apply is a failure");
        check(s.writes.back().rfind("apply", 0) == 0, "missing Windows: stopped before bcdboot");
    }
    {
        FakeSystem s;
        s.fail_format = true;
        const auto r = run(s, task_text(s), true);
        check(r.outcome == Outcome::failed && s.writes.back().rfind("format", 0) == 0, "format failure stops before apply");
    }
    {
        FakeSystem s;
        s.mutate = [](int call, std::vector<Partition>& parts) { if (call >= 3) parts.back().volume = L"\\\\?\\Volume{other}\\"; };
        const auto r = run(s, task_text(s), true);
        check(r.outcome == Outcome::failed && s.writes.back().rfind("format", 0) == 0, "target changed after format stops before apply");
    }
    check(exit_code(Outcome::rehearsed) == 0 && exit_code(Outcome::installed) == 0 &&
          exit_code(Outcome::refused) == 2 && exit_code(Outcome::failed) == 3, "exit codes");
}

}  // namespace

void test_carve_plan() {
    constexpr unsigned long long G = 1ULL << 30, M = 1ULL << 20;
    check(gap_behind(100, 1000, {}) == 900, "gap: up to the end of the disk");
    check(gap_behind(100, 1000, {{500, 50}, {300, 10}, {0, 100}}) == 200, "gap: up to the nearest partition behind it");
    check(gap_behind(100, 1000, {{100, 50}}) == 0, "gap: none when the next partition follows directly");
    check(gap_behind(100, 100, {}) == 0 && gap_behind(101, 100, {}) == 0, "gap: none at the end of the disk");
    check(gap_behind(100, 1000, {{50, 100}}) == 0, "gap: none in an overlapping layout");

    const auto c = gpt("{D}", "{C}", static_cast<long long>(1 * G), static_cast<long long>(200 * G), kGptBasicData, "NTFS", V_WIN);
    auto p = plan_carve(c, 0, 60 * G);
    check(p.shrink == 60 * G && p.source_length == 140 * G && p.offset == 141 * G && p.length == 60 * G, "plan: everything from the partition");
    p = plan_carve(c, 100 * G, 60 * G);
    check(p.shrink == 0 && p.source_length == 200 * G && p.offset == 201 * G, "plan: enough space behind it, directly after it");
    p = plan_carve(c, 60 * G, 60 * G);
    check(p.shrink == 0 && p.offset == 201 * G, "plan: the space behind it fits exactly");
    p = plan_carve(c, 20 * G, 60 * G);
    check(p.shrink == 40 * G && p.offset == 161 * G && p.offset + p.length == 221 * G, "plan: only the difference is taken");
    auto odd = c;   // neither end on a whole MiB
    odd.length += 512 * 3;
    p = plan_carve(odd, 512, 60 * G);
    check(p.offset % M == 0 && 1 * G + p.source_length == p.offset && p.offset + p.length <= 201 * G + 512 * 4 && p.length == 60 * G, "plan: aligned, inside the space");
    p = plan_carve(odd, 60 * G, 60 * G);
    check(p.offset % M == 0 && p.offset + p.length <= 261 * G + 512 * 3 && p.shrink < M, "plan: aligning may cost less than a MiB of the partition");

    check(carve_limit_gib({"", 0, 100 * G}, 80 * G) == 69, "limit: keeps a reserve");
    check(carve_limit_gib({"", 0, 30 * G}, 80 * G) == 29, "limit: what Windows can shrink");
    check(carve_limit_gib({"", 50 * G, 30 * G}, 5 * G) == 49, "limit: space behind it needs no reserve");
    check(carve_limit_gib({"x", 50 * G, 30 * G}, 80 * G) == 0 && carve_limit_gib({"", 0, 0}, 80 * G) == 0, "limit: none");
}

// One disk that belongs to a single Windows, with a recovery partition behind it. The image is on C:.
FakeSystem one_disk() {
    FakeSystem s;
    s.env.windows_volume = V_WIN;
    s.parts = {gpt("{D}", "{ESP}", 1048576, 100 * 1048576, kGptEsp, "FAT32", V_ESP),
               gpt("{D}", "{C}", 1 * GiB, 200 * GiB, kGptBasicData, "NTFS", V_WIN),
               gpt("{D}", "{RE}", 201 * GiB, 1 * GiB, "{DE94BBA4-06D1-4D40-A16A-BFD50179D6AC}", "NTFS", L"\\\\?\\Volume{re}\\")};
    s.parts[1].letter = L"C:";
    s.disk_end = 202ULL * GiB;
    s.files = {{V_WIN + L"JY\\install.wim", {5000, kSha, {true, 2}}}};
    s.log_volume = s.task_volume = V_WIN;
    s.free = 150ULL * GiB;
    return s;
}

std::string carve_text(const FakeSystem& s, std::map<std::string, std::string> more = {}) {
    std::map<std::string, std::string> o{{"target.partition", ""}, {"target.carve_from", s.tok(V_WIN)}, {"target.carve_bytes", std::to_string(60 * GiB)}, {"image.partition", s.tok(V_WIN)}};
    for (const auto& [k, v] : more) o[k] = v;
    return task_text(s, o);
}

void test_carve() {
    {
        auto s = one_disk();
        const auto t = parse_task(carve_text(s));
        check(t.target_partition.empty() && t.carve_from == s.tok(V_WIN) && t.carve_bytes == 60ULL * GiB, "carve: task parses");
        check(parse_rejects(carve_text(s, {{"target.partition", s.tok(L"\\\\?\\Volume{re}\\")}})), "carve: not together with a partition");
        check(parse_rejects(carve_text(s, {{"target.carve_bytes", ""}})), "carve: needs a size");
        check(parse_rejects(carve_text(s, {{"target.carve_from", ""}})), "carve: needs a source");
        check(parse_rejects(carve_text(s, {{"target.carve_bytes", std::to_string(60 * GiB + 512)}})), "carve: whole MiB only");
        check(parse_rejects(carve_text(s, {{"target.carve_bytes", std::to_string(37 * GiB)}})), "carve: smaller than required");
        check(parse_rejects(carve_text(s, {{"task.mode", "replace"}, {"keep.partition", ""}})), "carve: dual only");
        check(parse_rejects(carve_text(s, {{"target.clear", "files"}})) && parse_rejects(carve_text(s, {{"target.allow_encrypted", "yes"}})), "carve: not with clear or allow_encrypted");
        check(parse_rejects(carve_text(s, {{"target.carve_from", s.tok(L"\\\\?\\Volume{re}\\")}})), "carve: only from the kept system");
        check(parse_rejects(carve_text(s, {{"target.carve_from", "C:"}})), "carve: source must be an identity");
    }
    {
        auto s = one_disk();
        std::vector<std::string> lines;
        check(run(s, carve_text(s), false, "", &lines).outcome == Outcome::rehearsed && s.writes.empty() && s.log.empty(), "carve: rehearsal writes nothing");
        s.env.on_battery = true;
        const auto battery = run(s, carve_text(s), false);
        check(battery.outcome == Outcome::refused && battery.reason.find("电池") != std::string::npos && s.writes.empty(), "carve: refused on battery power");
        { FakeSystem usual; usual.env.on_battery = true;
          check(run(usual, task_text(usual), false).outcome == Outcome::rehearsed, "carve: battery only matters when a partition is resized"); }
        s.env.on_battery = false;
        check(any_contains(lines, "C: 会从 200.0 GiB 缩小到 140.0 GiB，后面新建 60.0 GiB 的分区") && any_contains(lines, "未改动分区") &&
              any_contains(lines, "缩小 C: → 新建分区 → 格式化"), "carve: rehearsal says what will happen");
    }
    const auto lower_c = "shrink C:\\ to " + std::to_string(140 * GiB), create = "create " + std::to_string(141 * GiB) + " " + std::to_string(60 * GiB);
    {
        auto s = one_disk();
        const auto r = run(s, carve_text(s), true);
        check(r.outcome == Outcome::installed, "carve: installs: " + r.reason);
        check(s.writes.size() == 7 && s.writes[0] == lower_c && s.writes[1] == create && s.writes[3] == "format \\\\?\\Volume{carved}\\ ZFY OS" && s.writes[4] == "mount W:\\" &&
              s.writes[5].find("#1 -> W:\\") != std::string::npos && s.writes[6] == "bcdboot W:\\Windows /s S:\\ uefi keep-default", "carve: shrink, create, format without a drive letter, then install into the new partition only");
        check(s.parts.size() == 4 && s.parts[1].length == 140 * GiB && s.parts[2].offset == 201 * GiB, "carve: the recovery partition stays where it is");
        check(any_contains(s.log, "其他分区没有变化") && any_contains(s.log, "仍在缩小，已用 15 秒") && any_contains(s.log, "没有盘符"), "carve: logged on the shrunk partition");
    }
    for (const bool payload_disk_gone : {true, false}) {   // image on another disk
        auto s = one_disk();
        auto data = gpt(D0, "{DATA}", 1 * GiB, 100 * GiB, kGptBasicData, "NTFS", V_DATA);
        data.disk = 1;
        s.parts.push_back(data);
        s.files = {{V_DATA + L"JY\\install.wim", {5000, kSha, {true, 2}}}};
        s.log_volume = V_DATA;
        s.after_create = [&](std::vector<Partition>& p) {
            if (payload_disk_gone) p.erase(p.begin() + 3);
            auto usb = gpt("{USB}", "{U}", 1, 2, kGptBasicData, "FAT32", L"\\\\?\\Volume{usb}\\");
            usb.disk = 2;
            p.push_back(usb);
        };
        const auto r = run(s, carve_text(s, {{"image.partition", s.tok(V_DATA)}}), true);
        if (payload_disk_gone) check(r.outcome == Outcome::failed && !any_contains(s.writes, "format"), "carve: a payload partition that disappears stops it");
        else check(r.outcome == Outcome::installed, "carve: another disk appearing meanwhile does not matter: " + r.reason);
    }
    {   // space behind it
        auto s = one_disk();
        s.parts[1].length = 120 * GiB;
        s.shrinkable = 0;
        std::vector<std::string> lines;
        check(run(s, carve_text(s), true, "7F3A9C21", &lines).outcome == Outcome::installed && s.writes[0] == "create " + std::to_string(121 * GiB) + " " + std::to_string(60 * GiB),
              "carve: free space behind it is used without shrinking");
        check(any_contains(lines, "已有 80.0 GiB 未分配空间") && any_contains(lines, "C: 不用缩小"), "carve: says so");
    }
    {   // cut off between shrinking and creating
        auto s = one_disk();
        s.fail_create = true;
        const auto r = run(s, carve_text(s), true);
        check(r.outcome == Outcome::failed && r.reason.find("C: 已经缩小") != std::string::npos && r.reason.find("扩展卷") != std::string::npos && !any_contains(s.writes, "format"),
              "carve: creating fails, says how to go on: " + r.reason);
        s.fail_create = false;
        s.writes.clear();
        check(run(s, carve_text(s), true).outcome == Outcome::installed && s.writes[0] == create, "carve: the next attempt continues without shrinking again");
    }
    {
        auto s = one_disk();
        std::vector<std::string> lines;
        check(run(s, carve_text(s), false, "7F3A9C21", &lines).outcome == Outcome::rehearsed && any_contains(lines, "保存并关闭其他程序"), "carve: asks to close other programs");
    }
    {   // cut off before the new partition was formatted: it is chosen like any other partition
        FakeSystem s;
        for (auto& p : s.parts) if (p.volume == V_NEW) p.filesystem.clear();
        const auto text = task_text(s);
        const auto r = run(s, text, true);
        check(r.outcome == Outcome::installed, "leftover: an unformatted partition is a valid target: " + r.reason);
        check(s.writes.size() > 2 && s.writes[1] == "format " + narrow(V_NEW) + " ZFY OS" && s.writes[2] == "mount T:\\", "leftover: formatted before it gets a drive letter");
    }
    {
        auto s = one_disk();
        s.fail_shrink = true;
        const auto r = run(s, carve_text(s), true);
        check(r.outcome == Outcome::failed && r.reason.find("分区没有改动") != std::string::npos && s.writes.size() == 1, "carve: shrinking fails, nothing else is done");
    }
    using Change = std::function<void(std::vector<Partition>&)>;
    const std::vector<std::pair<std::string, Change>> shrink_faults{
        {"larger than planned", [](auto& p) { p[1].length += 1048576; }},
        {"much smaller than planned", [](auto& p) { p[1].length -= 2 * 1048576; }},
        {"another partition changed", [](auto& p) { p[2].length -= 512; }},
        {"another partition moved", [](auto& p) { p[2].offset += 512; }},
        {"a partition is gone", [](auto& p) { p.pop_back(); }},
        {"type changed", [](auto& p) { p[1].gpt_type = kGptEsp; }},
        {"unknown partition appeared", [](auto& p) { p.push_back(gpt("{D}", "{X}", 5, 6, kGptBasicData, "", V_NEW)); }},
        {"duplicate identity", [](auto& p) { p.push_back(p[1]); }},
    };
    for (const auto& [name, change] : shrink_faults) {
        auto s = one_disk();
        s.after_shrink = change;
        const auto r = run(s, carve_text(s), true);
        check(r.outcome == Outcome::failed && s.writes.size() == 1 && r.reason.find("核对没有通过") != std::string::npos, "carve, after shrinking, " + name + ": stops");
    }
    { auto s = one_disk(); s.after_shrink = [](auto& p) { p[1].length -= 4096; };
      check(run(s, carve_text(s), true).outcome == Outcome::installed, "carve: Windows may round the size down"); }
    const std::vector<std::pair<std::string, Change>> create_faults{
        {"wrong offset", [](auto& p) { p.back().offset += 1048576; }},
        {"wrong size", [](auto& p) { p.back().length -= 1048576; }},
        {"wrong type", [](auto& p) { p.back().gpt_type = kGptEsp; }},
        {"no volume", [](auto& p) { p.back().volume.clear(); }},
        {"two partitions", [](auto& p) { p.push_back(gpt("{D}", "{X}", 5, 6, kGptBasicData, "", V_NEW)); }},
        {"none", [](auto& p) { p.pop_back(); }},
        {"recovery changed", [](auto& p) { p[2].length += 512; }},
    };
    for (const auto& [name, change] : create_faults) {
        auto s = one_disk();
        s.after_create = change;
        const auto r = run(s, carve_text(s), true);
        check(r.outcome == Outcome::failed && s.writes.size() == 2 && !any_contains(s.writes, "format"), "carve, after creating, " + name + ": stops before formatting");
    }
    {
        auto s = one_disk();
        s.fail_apply = true;
        const auto r = run(s, carve_text(s), true);
        check(r.outcome == Outcome::failed && r.reason.find("在列表里选它作为目标") != std::string::npos, "carve: a later failure says the new partition can be chosen");
        check(run(s, task_text(s, {{"image.partition", s.tok(V_WIN)}, {"target.partition", s.tok(L"\\\\?\\Volume{carved}\\")}}), false).outcome == Outcome::rehearsed, "carve: and it can");
    }
    const auto refused = [](FakeSystem s, std::map<std::string, std::string> more, const std::string& name, const std::string& says) {
        for (const bool execute : {false, true}) {
            auto m = s;
            const auto r = run(m, carve_text(m, more), execute);
            check(r.outcome == Outcome::refused && m.writes.empty() && r.reason.find(says) != std::string::npos, "carve refused: " + name + ": " + r.reason);
        }
    };
    { auto s = one_disk(); s.no_carve = "最多 4 个主分区"; refused(s, {}, "no partition possible", "最多 4 个主分区"); }
    { auto s = one_disk(); s.shrinkable = 59ULL * GiB; refused(s, {}, "files that cannot be moved", "powercfg"); }
    { auto s = one_disk(); s.free = 69ULL * GiB; refused(s, {}, "too little left for the old system", "至少要留 10.0 GiB"); }
    refused(one_disk(), {{"target.carve_bytes", std::to_string(300 * GiB)}}, "larger than the partition", "最多 139 GiB");
    { auto s = one_disk(); s.env.windows_volume = V_DATA; refused(s, {}, "not the running Windows", "正在运行"); }
    { auto s = one_disk(); s.env.winpe = true; refused(s, {}, "WinPE", "完整的 Windows"); }
    { auto s = one_disk(); s.parts[1].filesystem = "ReFS"; refused(s, {}, "NTFS only", "NTFS"); }
    for (const auto& [state, name] : {std::pair{Encryption::active, "BitLocker on"}, {Encryption::suspended, "BitLocker suspended, or still decrypting"}, {Encryption::locked, "BitLocker locked"}}) {
        auto s = one_disk();
        s.bitlocker[V_WIN] = state;
        refused(s, {}, name, "C: 有 BitLocker 加密，必须先进行解密再分出空间安装");
        s.disk_end += 70ULL * GiB;   // room behind it already: the rule is the same
        s.parts[2].offset += 70 * GiB;
        refused(s, {}, std::string(name) + ", nothing to shrink", "必须先进行解密");
        FakeSystem other;   // installing to a partition that exists still only needs protection to be suspended
        other.bitlocker[V_WIN] = state;
        check((run(other, task_text(other), true).outcome == Outcome::installed) == (state == Encryption::suspended), std::string("carve: other targets keep their rule: ") + name);
    }
    {   // encryption that starts, or is noticed, after the rehearsal
        auto s = one_disk();
        s.mutate = [&s](int n, std::vector<Partition>&) { if (n == 2) s.bitlocker[V_WIN] = Encryption::suspended; };
        check(run(s, carve_text(s), true).outcome == Outcome::refused && s.writes.empty(), "carve: encryption is checked again right before");
        auto u = one_disk();
        u.bitlocker[V_WIN] = Encryption::unknown;
        check(run(u, carve_text(u), true).outcome == Outcome::refused && u.writes.empty(), "carve: an unknown state refuses execution");
    }
    {
        auto p = one_disk().parts[1];
        check(carve_encryption_problem(p, Encryption::none).empty() && carve_encryption_problem(p, Encryption::unknown).empty(), "carve: not encrypted gives no message");
    }
    { auto s = one_disk(); s.env.firmware = "bios"; refused(s, {{"task.firmware", "bios"}}, "GPT disk on BIOS", "要求 MBR"); }
    {
        auto s = one_disk();
        s.free = 71ULL * GiB;
        s.packages = {3, 2ULL * GiB};
        refused(s, {{"task.copy_drivers", "yes"}}, "drivers count as used space", "至少要留");
        check(run(s, carve_text(s), false).outcome == Outcome::rehearsed, "carve: fits without the drivers");
        s.free = 100ULL * GiB;
        check(run(s, carve_text(s, {{"task.copy_drivers", "yes"}}), true).outcome == Outcome::installed && s.writes[1] == "export-drivers C:\\JY\\drivers\\selftest-01\\" && s.writes[2] == lower_c,
              "carve: drivers are exported before anything changes");
    }
    {   // between the checks and the first write
        auto s = one_disk();
        s.mutate = [&s](int n, std::vector<Partition>&) { if (n == 2) s.disk_end = 201ULL * GiB, s.parts[2].offset = 200 * GiB, s.parts[2].length = 1 * GiB, s.parts[1].length = 190 * GiB; };
        const auto r = run(s, carve_text(s), true);
        check(r.outcome != Outcome::installed && !any_contains(s.writes, "format"), "carve: a layout that changes meanwhile stops it");
        auto u = one_disk();
        int calls = 0;
        u.mutate = [&](int, std::vector<Partition>&) { if (++calls == 2) u.shrinkable = 10ULL * GiB; };
        check(run(u, carve_text(u), true).outcome == Outcome::refused && u.writes.empty(), "carve: the space is checked again right before");
    }
    {   // an encrypted partition used to be at the same place
        auto s = one_disk();
        s.bitlocker[L"\\\\?\\Volume{carved}\\"] = Encryption::locked;
        check(run(s, carve_text(s), true).outcome == Outcome::installed, "carve: left-over encryption is formatted away");
        auto u = one_disk();
        u.bitlocker[L"\\\\?\\Volume{carved}\\"] = Encryption::locked;
        u.keep_encryption = true;
        check(run(u, carve_text(u), true).outcome == Outcome::failed && !any_contains(u.writes, "apply"), "carve: stops when it is still encrypted after formatting");
    }
    for (const bool own_system : {true, false}) {   // BIOS, with and without a system partition of its own
        auto s = one_disk();
        s.env.firmware = "bios";
        s.parts = {mbr(0x1234, 1048576, 500 * 1048576, 0x07, own_system, "NTFS", V_ESP), mbr(0x1234, 1 * GiB, 200 * GiB, 0x07, !own_system, "NTFS", V_WIN)};
        s.disk_end = 201ULL * GiB;
        const auto r = run(s, carve_text(s, {{"task.firmware", "bios"}, {"boot.partition", s.tok(own_system ? V_ESP : V_WIN)}}), true);
        check(r.outcome == Outcome::installed && s.writes[1] == create && s.writes.back() == std::string("bcdboot W:\\Windows /s ") + (own_system ? "S" : "C") + ":\\ bios keep-default",
              std::string("carve, BIOS, ") + (own_system ? "" : "boot files on C:, ") + "installs: " + r.reason);
    }
}

Disk usb_disk(unsigned long number, unsigned long long size, const std::string& serial = "S4EVNX0N") {
    Disk d;
    d.number = number;
    d.size = size;
    d.style = "GPT";
    d.id = "{USB-OLD}";
    d.model = "Samsung PSSD T7";
    d.serial = serial;
    d.usb = true;
    return d;
}

// The usual computer with a USB disk that already has a partition on it.
FakeSystem with_usb() {
    FakeSystem s;
    s.env.windows_volume = V_WIN;
    s.started_volume = V_ESP;
    s.usb = {usb_disk(3, 500ULL * GiB)};
    auto old = gpt("{USB-OLD}", "{U-1}", 1 << 20, 400 * GiB, kGptBasicData, "NTFS", V_UOLD);
    old.disk = 3;
    old.usb = true;
    old.letter = L"E:";
    old.label = L"照片";
    s.parts.push_back(old);
    s.letters[V_UOLD] = L"E:\\";
    return s;
}

std::string portable_task(const FakeSystem& s, std::map<std::string, std::string> more = {}) {
    std::map<std::string, std::string> all{{"task.mode", "portable"}, {"target.partition", ""}, {"boot.partition", ""}, {"keep.partition", ""},
                                           {"target.disk", s.usb.empty() ? "" : token(s.usb[0])}};
    for (const auto& [key, value] : more) all[key] = value;
    return task_text(s, all);
}

void test_portable_rules() {
    const auto disk = usb_disk(3, 500ULL * GiB);
    check(token(disk) == "JYD1/GPT/{USB-OLD}/536870912000/Samsung_PSSD_T7/S4EVNX0N", "portable: identity of a disk");
    { Disk raw; raw.style = "RAW"; raw.size = 5; check(token(raw) == "JYD1/RAW/-/5/-/-", "portable: identity of an empty disk without a name"); }
    Disk found;
    check(resolve_disk({disk}, token(disk), found) == Match::match && found.number == 3, "portable: found by its identity");
    { auto moved = disk; moved.number = 7; check(resolve_disk({usb_disk(3, 100ULL * GiB), moved}, token(disk), found) == Match::match && found.number == 7, "portable: also under another number"); }
    { auto twin = disk; twin.number = 4; check(resolve_disk({disk, twin}, token(disk), found) == Match::ambiguous, "portable: two disks with the same identity"); }
    { auto other = disk; other.id = "{X}"; check(resolve_disk({other}, token(disk), found) == Match::missing, "portable: partitioned anew meanwhile"); }

    const auto l = plan_portable(500ULL * GiB);
    check(l.boot_offset == 1 << 20 && l.boot_length == 300ULL << 20 && l.system_offset == 301ULL << 20 && l.system_offset + l.system_length == 500ULL * GiB - (1 << 20), "portable: layout");
    check(plan_portable(500ULL * GiB + 700000).system_length == l.system_length, "portable: whole MiB");
    check(plan_portable(302ULL << 20).system_length == 0 && plan_portable(0).system_length == 0, "portable: disk too small for any layout");

    auto s = with_usb();
    const auto problem = [&](const Disk& d, const std::vector<std::wstring>& in_use = {}, unsigned long long need = 38ULL * GiB) { return portable_disk_problem(d, s.parts, in_use, need); };
    check(problem(disk).empty(), "portable: a USB disk may be cleared");
    { auto d = disk; d.usb = false; check(has(problem(d), "不是 USB 硬盘"), "portable: never an internal disk"); }
    { auto d = disk; d.offline = true; check(has(problem(d), "脱机"), "portable: offline disk"); }
    { auto d = disk; d.read_only = true; check(has(problem(d), "写保护"), "portable: write-protected disk"); }
    check(has(problem(disk, {L"", L"\\\\?\\VOLUME{UOLD}\\"}), "正在使用"), "portable: something on it is needed");
    check(has(problem(usb_disk(3, 38ULL * GiB)), "空间不够") && problem(usb_disk(3, 39ULL * GiB)).empty(), "portable: size");
    for (const char* type : {"{5808C8AA-7E8F-42E0-85D2-E1E90434CFB3}", "{AF9B60A0-1431-4F62-BC68-3311714A69AD}", "{E75CAF8F-F680-4CEE-AFA3-B001E56EFC2D}"}) {
        s.parts.back().gpt_type = type;
        check(has(problem(disk), "动态磁盘或存储池"), "portable: disk that is combined with others");
    }
    s = with_usb();
    check(disk_contents(partitions_of(disk, s.parts)) == "E: 照片（400.0 GiB）", "portable: contents by letter and name");
    s.parts.back().letter.clear(); s.parts.back().label.clear();
    check(disk_contents(partitions_of(disk, s.parts)) == "1 个没有盘符的分区" && disk_contents({}) == "没有分区", "portable: contents without a letter");
    check(disk_name(disk) == "磁盘 3（Samsung PSSD T7，500.0 GiB）", "portable: name of a disk");

    const auto values = [](bool local) { std::map<std::wstring, unsigned long> m; const auto all = portable_values(local); for (const auto& v : all.at(0).second) m[v.name] = v.dword; return m; };
    auto on = values(true), off = values(false);
    check(on[L"SanPolicy"] == 1 && off[L"SanPolicy"] == 4, "portable: internal disks shown or hidden");
    check(on[L"PortableOperatingSystem"] == 1 && on.count(L"HibernateEnabled") && on[L"HibernateEnabled"] == 0 && on.count(L"HiberbootEnabled") && on[L"HiberbootEnabled"] == 0 &&
          on[L"PreventDeviceEncryption"] == 1, "portable: no hibernation, no encryption by itself");
    const auto hives = portable_values(true);
    for (const auto& v : hives.at(0).second) check(v.subkey.rfind(L"ControlSet001\\", 0) == 0, "portable: values go to the control set of the image");
}

void test_portable() {
    // Task format.
    {
        const auto s = with_usb();
        const auto t = parse_task(portable_task(s));
        check(t.mode == "portable" && t.target_disk == token(s.usb[0]) && t.local_disks && t.boot_partition.empty() && t.target_partition.empty(), "portable: parsed, local disks shown by default");
        check(!parse_task(portable_task(s, {{"target.local_disks", "no"}})).local_disks, "portable: local disks can be hidden");
        const std::vector<std::pair<const char*, std::string>> wrong{
            {"target.local_disks", "maybe"}, {"target.partition", s.tok(V_NEW)}, {"boot.partition", s.tok(V_ESP)}, {"keep.partition", s.tok(V_WIN)}, {"target.clear", "format"},
            {"target.allow_encrypted", "yes"}, {"target.carve_bytes", "1048576"}, {"target.disk", ""}, {"target.disk", "2"}, {"target.disk", s.tok(V_WIN)}, {"target.disk", "JYD1/GPT/{A}/x/M/S"},
            {"task.firmware", "bios"}, {"image.architecture", "x86"}, {"task.mode", "replace"}, {"task.mode", "dual"}};
        for (const auto& [key, value] : wrong) check(parse_rejects(portable_task(s, {{key, value}})), std::string("portable: parser rejects ") + key + " = " + value);
        check(parse_rejects(task_text(s, {{"target.disk", token(s.usb[0])}})) && parse_rejects(task_text(s, {{"target.local_disks", "yes"}})), "portable: its keys only in that mode");
    }
    // Rehearsal.
    {
        auto s = with_usb();
        std::vector<std::string> lines;
        check(run(s, portable_task(s), false, "7F3A9C21", &lines).outcome == Outcome::rehearsed && s.writes.empty(), "portable: rehearsal writes nothing");
        check(any_contains(lines, "会清空整块 磁盘 3（Samsung PSSD T7，500.0 GiB），现有内容：E: 照片（400.0 GiB）"), "portable: says what will be lost");
        check(any_contains(lines, "启动后显示电脑自己的硬盘"), "portable: says that local disks are shown");
    }
    // The whole install.
    {
        auto s = with_usb();
        const auto before = s.parts;
        std::vector<std::string> lines;
        const auto r = run(s, portable_task(s, {{"task.bypass_win11_checks", "yes"}, {"target.boot_locale", "zh-CN"}}), true, "7F3A9C21", &lines);
        check(r.outcome == Outcome::installed, "portable: installed");
        const std::vector<std::string> want{"rebuild-disk 3", "format-fat32 Y:\\", "mount Y:\\", "format \\\\?\\Volume{uwin}\\ ZFY OS", "reveal \\\\?\\Volume{uwin}\\", "mount X:\\",
            "apply \\\\?\\Volume{data}\\JY\\install.wim #1 -> X:\\ scratch \\\\?\\Volume{data}\\JY\\scratch\\", "registry X:\\Windows\\System32\\config\\SYSTEM",
            "registry X:\\Windows\\System32\\config\\SOFTWARE", "registry X:\\Windows\\System32\\config\\SYSTEM", "bcdboot X:\\Windows /s Y:\\ uefi",
            "bootname Y:\\ uefi X:\\  locale=zh-CN", "release X:\\"};
        check(s.writes == want, "portable: exactly these writes in this order");
        if (s.writes != want) for (const auto& w : s.writes) std::printf("  %s\n", w.c_str());
        bool untouched = true;
        for (const auto& p : before) if (p.disk != 3) untouched = untouched && std::any_of(s.parts.begin(), s.parts.end(), [&](const Partition& x) { return token(x) == token(p) && x.filesystem == p.filesystem; });
        check(untouched, "portable: the other disks are as they were");
        check(std::any_of(s.registry.begin(), s.registry.end(), [](const RegistryValue& v) { return v.name == L"SanPolicy" && v.dword == 1; }), "portable: local disks come online");
        check(any_contains(lines, "按住 Shift 再点「关机」") && any_contains(s.log, "安装完成"), "portable: warns about hibernated computers");
    }
    {
        auto s = with_usb();
        std::vector<std::string> lines;
        run(s, portable_task(s, {{"target.local_disks", "no"}}), true, "7F3A9C21", &lines);
        check(std::any_of(s.registry.begin(), s.registry.end(), [](const RegistryValue& v) { return v.name == L"SanPolicy" && v.dword == 4; }) && !any_contains(lines, "按住 Shift"), "portable: hidden local disks need no warning");
    }
    { auto s = with_usb(); s.usb[0].style = "RAW"; s.usb[0].id.clear(); s.parts.pop_back(); check(run(s, portable_task(s), true).outcome == Outcome::installed, "portable: empty disk"); }
    {   // bcdboot without the name that other computers look for
        auto s = with_usb();
        s.no_fallback = true;
        check(run(s, portable_task(s), true).outcome == Outcome::installed && any_contains(s.writes, "copy Y:\\EFI\\Microsoft\\Boot\\bootmgfw.efi Y:\\EFI\\Boot\\bootx64.efi"), "portable: starts on computers that do not know it");
    }
    {   // from a disc in WinPE; the boot manager of this computer's WinPE stays off the disk
        auto s = with_usb();
        s.env.winpe = true; s.env.windows_volume.clear(); s.in_use.clear();
        s.has_new_boot_manager = true;
        s.volume_by_root[L"F:\\"] = L"\\\\?\\Volume{disc}\\";
        s.log_volume = L"X:\\";
        s.files[L"F:\\sources\\install.wim"] = {5000, kSha, {true, 2}};
        Options o;
        o.execute = true; o.confirm_code = "7F3A9C21"; o.medium_root = L"F:\\"; o.medium_logs = L"X:\\JY\\logs\\";
        const auto text = portable_task(s, {{"image.partition", ""}, {"image.medium", "yes"}, {"image.path", "\\sources\\install.wim"}});
        check(run_install(parse_task(text), s, o, [](const std::string&) {}).outcome == Outcome::installed && !any_contains(s.writes, "boot-manager"), "portable: in WinPE");
        check(s.writes.back() == "release X:\\", "portable: the log is on the disk before it is released");
        auto again = with_usb();
        again.env = s.env; again.in_use.clear(); again.log_volume = L"X:\\"; again.files = s.files;
        again.volume_by_root[L"F:\\"] = V_UOLD;   // the medium itself is the disk that was chosen
        check(run_install(parse_task(text), again, o, [](const std::string&) {}).outcome == Outcome::refused && !any_contains(again.writes, "rebuild"), "portable: never the medium it installs from");
    }
    // Wrong disks.
    const auto refuse = [](const char* name, const std::function<void(FakeSystem&)>& change) {
        auto s = with_usb();
        const auto text = portable_task(s);
        change(s);
        expect_refused(s, text, true, std::string("portable: ") + name);
        check(!any_contains(s.writes, "rebuild"), std::string("portable: ") + name + ": disk not touched");
    };
    refuse("disk is gone", [](FakeSystem& s) { s.usb.clear(); });
    refuse("two disks with the same identity", [](FakeSystem& s) { s.usb.push_back(s.usb[0]); });
    refuse("not a USB disk", [](FakeSystem& s) { s.usb[0].usb = false; });
    refuse("the computer runs from it", [](FakeSystem& s) { s.env.windows_volume = V_UOLD; });
    refuse("the computer was started from it", [](FakeSystem& s) { s.started_volume = V_UOLD; });
    refuse("this program is on it", [](FakeSystem& s) { s.in_use.push_back(V_UOLD); });
    refuse("the task file is on it", [](FakeSystem& s) { s.task_volume = V_UOLD; });
    refuse("the installation files are on it", [](FakeSystem& s) { for (auto& p : s.parts) if (p.volume == V_DATA) p.disk = 3; });
    refuse("WinPE was started from it", [](FakeSystem& s) { s.started_from = L"E:\\"; s.volume_by_root[L"E:\\"] = V_UOLD; });
    refuse("a partition on it is locked", [](FakeSystem& s) { s.bitlocker[V_UOLD] = Encryption::locked; });
    refuse("encrypted and unreadable", [](FakeSystem& s) { s.bitlocker[V_UOLD] = Encryption::active; s.parts.back().filesystem.clear(); });
    refuse("too small", [](FakeSystem& s) { s.usb[0].size = 20ULL * GiB; });
    refuse("BIOS computer", [](FakeSystem& s) { s.env.firmware = "bios"; });
    refuse("32-bit Windows", [](FakeSystem& s) { s.env.arch = "x86"; });
    refuse("not an administrator", [](FakeSystem& s) { s.env.elevated = false; });
    refuse("busy disk", [](FakeSystem& s) { s.disk_busy = true; });
    refuse("changed between the checks", [](FakeSystem& s) { s.mutate = [](int n, std::vector<Partition>& p) { if (n > 1) p.back().length -= 1 << 20; }; });
    { auto s = with_usb(); expect_refused(s, portable_task(s), true, "portable: wrong code", "00000000"); }
    { auto s = with_usb(); s.bitlocker[V_UOLD] = Encryption::suspended; check(run(s, portable_task(s), true).outcome == Outcome::installed, "portable: unlocked and encrypted is cleared like the rest"); }

    // What goes wrong once the disk is being written to.
    const auto broken = [](const char* name, const std::function<void(FakeSystem&)>& change) {
        auto s = with_usb();
        const auto text = portable_task(s);
        change(s);
        const auto r = run(s, text, true);
        check(r.outcome == Outcome::failed && has(r.reason, "电脑自己的硬盘没有改动"), std::string("portable: ") + name + ": failed, and says what is still fine");
        return s;
    };
    broken("partitioning fails", [](FakeSystem& s) { s.fail_rebuild = true; });
    broken("FAT32 fails", [](FakeSystem& s) { s.fail_fat = true; });
    broken("format fails", [](FakeSystem& s) { s.fail_format = true; });
    broken("partition type fails", [](FakeSystem& s) { s.fail_reveal = true; });
    broken("partition type stays", [](FakeSystem& s) { s.keep_type = true; });
    broken("apply fails", [](FakeSystem& s) { s.fail_apply = true; });
    for (const auto& change : std::vector<std::function<void(std::vector<Partition>&)>>{
             [](std::vector<Partition>& p) { p.pop_back(); }, [](std::vector<Partition>& p) { p.back().length -= 1 << 20; }, [](std::vector<Partition>& p) { p.back().volume.clear(); },
             [](std::vector<Partition>& p) { auto x = p.back(); x.offset += 5; p.push_back(x); }}) {
        const auto s = broken("unexpected layout", [&](FakeSystem& f) { f.after_rebuild = change; });
        check(!any_contains(s.writes, "format"), "portable: unexpected layout: nothing is formatted");
    }
    {
        auto s = with_usb();
        s.usb[0].removable = true;
        std::vector<std::string> lines;
        check(run(s, portable_task(s), true, "7F3A9C21", &lines).outcome == Outcome::installed && any_contains(s.writes, "leave-firmware Y:"), "portable: removable media: does not become the computer's first choice");
        check(any_contains(lines, "可移动介质"), "portable: removable media: says what that means");
    }
    {
        auto s = with_usb();
        std::vector<std::string> lines;
        run(s, portable_task(s), true, "7F3A9C21", &lines);
        check(!any_contains(s.writes, "leave-firmware") && !any_contains(lines, "可移动介质"), "portable: fixed disk: the computer's boot entry must not be removed");
    }
    {
        auto s = with_usb();
        s.usb[0].removable = s.fail_firmware = true;
        std::vector<std::string> lines;
        check(run(s, portable_task(s), true, "7F3A9C21", &lines).outcome == Outcome::installed && any_contains(lines, "警告 · 没能让新系统不改动电脑的启动顺序"), "portable: the computer's boot order is a warning");
    }
    {
        auto s = with_usb();
        s.fail_release = true;
        std::vector<std::string> lines;
        check(run(s, portable_task(s), true, "7F3A9C21", &lines).outcome == Outcome::installed && any_contains(lines, "安全弹出"), "portable: a failed last step is a warning");
    }
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    try {
        test_parser();
        test_success_paths();
        test_refusals();
        test_win11_bypass();
        test_cross_disk_note();
        test_boot_menu();
        test_boot_name();
        test_staging();
        test_bitlocker();
        test_encrypted_target();
        test_drivers();
        test_replace_running();
        test_menu_names();
        test_single_partition();
        test_boot_on_target();
        test_split_image();
        test_iso_layout();
        test_medium();
        test_pack();
        test_wim_xml();
        test_carve_plan();
        test_carve();
        test_portable_rules();
        test_portable();
        test_failures_after_write();
    } catch (const std::exception& e) {
        std::printf("FAIL: unexpected exception: %s\n", e.what());
        return 1;
    }
    std::printf("Simulation self-test: %d passed, %d failed. No real device was accessed.\n", passed, failures);
    return failures ? 1 : 0;
}
