// jy_install_gui: one window that replaces make-task.ps1 + jy_install.exe.
//
// Flow: choose image + index -> choose mode/target (boot and kept system are derived) ->
// 演练 (read-only checks, SHA-256) -> type the confirmation code -> 开始安装.
// What gets executed is exactly the task text that passed rehearsal; any change of a key
// choice afterwards discards the rehearsal.
//
// The target can also be made: "从 C: 分出" shrinks the running Windows' partition by a size the user types
// and creates the target behind it (install/carve.h), as part of the install itself.
//
// Replacing the running Windows: the same rehearsal, then "开始安装" prepares a WinPE from the ISO
// (install/pe_prepare.h) and offers to restart; jy_install_pe.exe does the install there.
//
// On an install disc (setup.exe in its root, or this program anywhere on it) that disc's own image is loaded
// by itself. In WinPE started from such a disc the drives are searched for it, and the image is applied
// straight from there; the full Windows copies it to a disk first, as with an ISO file.
//
//   jy_install_gui.exe          real machine. Execute additionally needs JY_INSTALL_ALLOW_WRITE=1 or a file
//                               allow-write.flag next to the program (development interlock: set only inside
//                               the test VM, or in a release made for real use).
//   jy_install_gui.exe --media <folder>   the disc this program came from (setup.exe runs it from a copy).
//   jy_install_gui.exe --demo   fictional disks and image, nothing is touched (safe on any PC). With --pe it
//                               looks like it does in WinPE.
//   jy_install_gui.exe [--demo] <image.iso|install.wim|install.esd|install.swm>   opens with that image loaded.
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <imm.h>
#include <algorithm>
#include <cwctype>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "../install/carve.h"
#include "../install/engine.h"
#include "../install/iso_layout.h"
#include "../install/pe_prepare.h"
#include "../install/portable.h"
#include "../install/split_image.h"
#include "../install/staging.h"
#include "../install/task.h"
#include "../install/text.h"
#include "../install/win_system.h"
#include "demo_system.h"

using namespace jy;

namespace {

enum : int {
    ID_PATH = 100, ID_BROWSE, ID_INDEX, ID_DUAL, ID_REPLACE, ID_TARGETS, ID_KEEP, ID_BOOT, ID_BYPASS, ID_LEGACY,
    ID_CHECK, ID_CODE_LABEL, ID_CODE, ID_EXECUTE, ID_STATUS, ID_PROGRESS, ID_LOG, ID_REFRESH, ID_BOOTNAME, ID_DRIVERS, ID_CARVE,
    ID_PORTABLE, ID_LOCAL,
};
constexpr UINT WM_APP_LINE = WM_APP + 1, WM_APP_DONE = WM_APP + 2, WM_APP_DISKS = WM_APP + 3;
constexpr unsigned long long GiB = 1024ULL * 1024 * 1024;
constexpr int kCarveRow = -2;              // in App::target_rows: the partition that is still to be made
const char* const kCarveChoice = "carve";  // the same in App::chosen_target

struct Done { bool execute; Outcome outcome; std::string task_text, code, reason; PeRequest pe; };

struct App {
    bool demo = false;
    std::wstring initial_image;   // from the command line (or a file dropped on the exe)
    std::wstring media;           // --media: where to look for the disc first
    HWND wnd{}, path{}, index{}, dual{}, replace{}, targets{}, keep{}, boot{}, bypass{}, legacy{}, boot_name{}, drivers{};
    HWND portable{}, local{}, target_title{};
    HWND carve_label{}, carve_size{}, carve_info{};   // only shown while that row is selected
    HWND check{}, code_label{}, code{}, execute{}, status{}, progress{}, log{}, refresh{};
    HFONT font{};
    int dpi = 96;
    Environment env;
    std::vector<Partition> parts;
    std::vector<Encryption> encryption;   // parallel to parts, read together with them
    DriverPackages packages;              // third-party drivers of the running Windows
    std::vector<WimImage> images;
    std::wstring payload_volume, payload_relative;
    unsigned payload_parts = 1;         // files of a split image (.swm); payload_relative is the first
    unsigned long long iso_size = 0, iso_boot_size = 0;   // install.wim/esd/swm (all parts) and boot.wim inside the ISO
    // Set when the image comes from an ISO, or from a disc or USB drive (then iso_path is its root, "E:\\", see
    // OpenMedium): staged to payload_* before checking, except in WinPE.
    std::wstring iso_path, iso_inner;
    std::wstring source_volume;         // holds iso_path, empty when unknown
    std::vector<IsoPayload> payloads;   // of that ISO; media for both architectures have two
    std::vector<int> image_payload;     // parallel to images: payloads index
    int payload = -1;                   // the one iso_inner, iso_size, ... describe
    std::vector<int> target_rows;     // listview row -> parts index
    std::vector<Disk> disks;
    std::vector<int> disk_rows;       // the same for a portable system: listview row -> disks index
    std::string chosen_disk;          // token of the last selected one
    std::wstring environment;         // what the status line says when there is nothing else to say
    std::vector<int> boot_choices;    // boot combo item -> parts index
    bool carve_known = false;         // carve_* are filled in: asking Windows takes a moment
    CarveSpace carve_space;
    unsigned long long carve_free = 0;   // on the running Windows' partition
    std::string chosen_target;        // token of the last selected row, to select it again after refilling the list
    int keep_part = -1;
    bool busy = false;
    std::string rehearsed_task, rehearsed_code;
} app;

int S(int v) { return MulDiv(v, app.dpi, 96); }

std::unique_ptr<System> make_system() {
    if (app.demo) return std::make_unique<DemoSystem>();
    return make_windows_system();
}

std::wstring gib_text(unsigned long long bytes) {
    wchar_t buf[32];
    swprintf(buf, 32, L"%.1f GiB", static_cast<double>(bytes) / GiB);
    return buf;
}

std::wstring lower(std::wstring s) { for (auto& c : s) c = static_cast<wchar_t>(towlower(c)); return s; }

void append_log(const std::wstring& line) {
    const int len = GetWindowTextLengthW(app.log);
    SendMessageW(app.log, EM_SETSEL, len, len);
    SendMessageW(app.log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>((line + L"\r\n").c_str()));
}

void set_status(const std::wstring& s) { SetWindowTextW(app.status, s.c_str()); }

std::wstring program_dir();

bool write_interlock_set() {
    wchar_t flag[8]{};
    if (GetEnvironmentVariableW(L"JY_INSTALL_ALLOW_WRITE", flag, 8) == 1 && flag[0] == L'1') return true;
    return GetFileAttributesW((program_dir() + L"allow-write.flag").c_str()) != INVALID_FILE_ATTRIBUTES;
}

// WinPE reads the image straight from the ISO, disc or USB drive. Nothing is copied to a disk first.
bool from_medium() { return app.env.winpe && !app.iso_path.empty(); }

// The partition that an image comes from: a USB drive, or the disk an ISO file is on.
bool is_source(const Partition& p) { return !p.volume.empty() && !app.source_volume.empty() && p.volume.size() == app.source_volume.size() &&
                                            _wcsicmp(p.volume.c_str(), app.source_volume.c_str()) == 0; }
// ... and must stay as it is: a medium always, an ISO file as long as it is being read during the install.
bool is_protected_source(const Partition& p) { return is_source(p) && (is_medium_folder(app.iso_path) || app.env.winpe); }

bool has_windows(System& s, const Partition& p) {
    return !p.volume.empty() && s.file_exists(p.volume + L"Windows\\System32\\config\\SYSTEM");
}

bool is_data_partition(const Partition& p) {
    return (p.style == "GPT" && p.gpt_type == kGptBasicData) || (p.style == "MBR" && p.mbr_type == 0x07);
}

bool dual_mode() { return SendMessageW(app.dual, BM_GETCHECK, 0, 0) == BST_CHECKED; }

// A USB hard disk that is cleared completely and starts on other computers as well.
bool portable_mode() { return SendMessageW(app.portable, BM_GETCHECK, 0, 0) == BST_CHECKED; }

// Replacing the Windows this program runs on: prepared here, installed by WinPE after a restart.
bool via_pe() { return !dual_mode() && !portable_mode() && !app.env.winpe; }

bool is_running(const Partition& p) { return !app.env.windows_volume.empty() && lower(p.volume) == lower(app.env.windows_volume); }

int selected_target() {
    if (via_pe()) {   // fixed, nothing to choose
        for (size_t i = 0; i < app.parts.size(); ++i) if (is_running(app.parts[i])) return static_cast<int>(i);
        return -1;
    }
    const int row = ListView_GetNextItem(app.targets, -1, LVNI_SELECTED);
    return !portable_mode() && row >= 0 && row < static_cast<int>(app.target_rows.size()) ? app.target_rows[row] : -1;
}

const Disk* selected_disk() {
    const int row = ListView_GetNextItem(app.targets, -1, LVNI_SELECTED);
    return portable_mode() && row >= 0 && row < static_cast<int>(app.disk_rows.size()) ? &app.disks[app.disk_rows[row]] : nullptr;
}

bool carving() { return dual_mode() && selected_target() == kCarveRow; }

// The partition a new one can be taken from: the running Windows'. -1 when that is not possible at all.
int carve_source() {
    for (size_t i = 0; dual_mode() && !app.env.winpe && i < app.parts.size(); ++i)
        if (is_running(app.parts[i]) && is_data_partition(app.parts[i]) && app.parts[i].filesystem == "NTFS") return static_cast<int>(i);
    return -1;
}

const WimImage* selected_image() {
    const auto i = static_cast<int>(SendMessageW(app.index, CB_GETCURSEL, 0, 0));
    return i >= 0 && i < static_cast<int>(app.images.size()) ? &app.images[i] : nullptr;
}

// Bytes of drivers to bring along, 0 when the option is off or not available.
unsigned long long driver_bytes() {
    return IsWindowEnabled(app.drivers) && SendMessageW(app.drivers, BM_GETCHECK, 0, 0) == BST_CHECKED ? app.packages.bytes : 0;
}

// The option says itself why it cannot be used. Drivers only fit a system of the same architecture.
void refresh_driver_option() {
    const auto* img = selected_image();
    std::wstring text = L"带上当前系统的驱动", why;
    if (app.env.winpe) why = L"在 WinPE 里不可用";
    else if (app.packages.count == 0) why = L"当前系统没有第三方驱动";
    else if (img && img->architecture != app.env.arch) why = L"当前系统是 " + widen(app.env.arch) + L"，镜像是 " + widen(img->architecture) + L"，不能通用";
    if (!why.empty()) SendMessageW(app.drivers, BM_SETCHECK, BST_UNCHECKED, 0);
    else why = std::to_wstring(app.packages.count) + L" 个，" + std::to_wstring((app.packages.bytes + (1 << 20) - 1) >> 20) + L" MB。新系统可以少找网卡、显卡等驱动";
    const bool usable = app.packages.count && !app.env.winpe && (!img || img->architecture == app.env.arch);
    EnableWindow(app.drivers, usable);
    SetWindowTextW(app.drivers, (text + L"（" + why + L"）").c_str());
}

// Same policy as the Python prototype: expanded + max(10 GiB, 25 %), rounded up to whole GiB.
unsigned long long required_bytes(unsigned long long expanded) {
    const auto reserve = std::max(10 * GiB, (expanded + 3) / 4);
    return (expanded + reserve + GiB - 1) / GiB * GiB;
}

// The running Windows has the only usable partition: its files are deleted around the payload.
bool single_partition() {
    if (!via_pe() || app.payload_volume.empty()) return false;
    return lower(app.payload_volume) == lower(app.env.windows_volume);
}

// What the target must hold: the new system, plus the payload when that stays on it meanwhile.
unsigned long long needed_bytes(const WimImage& img) {
    const auto extra = single_partition() ? app.iso_size + app.iso_boot_size + driver_bytes() : 0;
    return (required_bytes(img.total_bytes) + driver_bytes() + extra + GiB - 1) / GiB * GiB;
}

// Sizes the user can choose for a new partition, in GiB. max < min: not enough room.
struct CarveRange { unsigned long long min = 0, max = 0; };
unsigned long long earlier_copy(System& sys, const std::wstring& volume);
CarveRange carve_range() {
    CarveRange r;
    const auto* img = selected_image();
    if (img && img->total_bytes) r.min = needed_bytes(*img) / GiB;
    const int source = carve_source();
    if (source < 0 || !app.carve_known) return r;
    auto free = app.carve_free;
    // Files that will be put there before it is shrunk.
    if (lower(app.payload_volume) == lower(app.parts[source].volume)) {
        unsigned long long coming = driver_bytes();
        if (!app.iso_path.empty()) {
            auto sys = make_system();
            coming += app.iso_size;
            free += earlier_copy(*sys, app.payload_volume);
        }
        free = free > coming ? free - coming : 0;
    }
    r.max = carve_limit_gib(app.carve_space, free);
    return r;
}

unsigned long long typed_carve_gib() {
    wchar_t typed[16]{};
    GetWindowTextW(app.carve_size, typed, 16);
    return wcstoull(typed, nullptr, 10);
}

// The running Windows is encrypted: no space can be taken from it, whatever the size.
std::wstring carve_encrypted() {
    const auto at = static_cast<size_t>(carve_source());
    return at < app.encryption.size() ? widen(carve_encryption_problem(app.parts[at], app.encryption[at])) : L"";
}

// Why no partition of the typed size can be made, empty when it can.
std::wstring carve_problem() {
    if (auto why = carve_encrypted(); !why.empty()) return why;
    if (!app.carve_known) return L"还不知道能分出多少空间，请重新选择这一行";
    if (!app.carve_space.problem.empty()) return widen(app.carve_space.problem);
    const auto r = carve_range();
    const auto name = app.parts[carve_source()].letter;
    if (r.max == 0 || r.max < r.min)
        return name + L" 最多能分出 " + std::to_wstring(r.max) + L" GiB，新系统需要 " + std::to_wstring(r.min) + L" GiB。" + name + L" 自己还要留 " +
               gib_text(kCarveReserve) + L" 可用空间。可以先清理文件；空闲很多却分不出来时，先关闭休眠（管理员运行 powercfg /h off）、删除系统还原点，再重启";
    const auto size = typed_carve_gib();
    if (size < r.min || size > r.max) return L"新分区大小请填 " + std::to_wstring(r.min) + L" 到 " + std::to_wstring(r.max) + L" 之间的整数";
    return {};
}

void show_carve_info() {
    if (!carving()) return;
    std::wstring text;
    const auto r = carve_range();
    const bool enough = app.carve_known && app.carve_space.problem.empty() && r.max >= r.min && r.max;
    EnableWindow(app.carve_size, enough);
    if (!carve_encrypted().empty()) text = L"GiB。" + app.parts[carve_source()].letter + L" 有 BitLocker 加密，要先解密";
    else if (enough) {
        const auto& c = app.parts[carve_source()];
        text = L"GiB，可填 " + std::to_wstring(r.min) + L" 到 " + std::to_wstring(r.max);
        if (carve_problem().empty()) {
            const auto plan = plan_carve(c, app.carve_space.gap, typed_carve_gib() * GiB);
            text += plan.shrink ? L"。" + c.letter + L" 从 " + gib_text(static_cast<unsigned long long>(c.length)) + L" 变成 " + gib_text(plan.source_length) : L"。" + c.letter + L" 不用缩小";
        }
    } else text = L"GiB，空间不够";
    SetWindowTextW(app.carve_info, text.c_str());
}

// Decrypting takes long, so the user may come back to a list that was read before it was finished.
void reread_carve_encryption() {
    const auto at = static_cast<size_t>(carve_source());
    if (at < app.encryption.size()) app.encryption[at] = make_system()->encryption(app.parts[at]);
}

// Shows the size box while the new partition is the chosen target, and asks Windows once how much can be had.
void refresh_carve() {
    const bool on = carving();
    for (HWND h : {app.carve_label, app.carve_size, app.carve_info}) ShowWindow(h, on ? SW_SHOW : SW_HIDE);
    if (!on) return;
    reread_carve_encryption();
    if (!app.carve_known) {
        const auto& c = app.parts[carve_source()];
        const auto cursor = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        SetWindowTextW(app.status, (L"正在查询 " + c.letter + L" 能分出多少空间……").c_str());
        UpdateWindow(app.status);
        try {
            auto sys = make_system();
            app.carve_space = sys->carve_space(c);
            app.carve_free = sys->free_bytes(c.volume);
        } catch (const std::exception& e) { app.carve_space = {e.what(), 0, 0}; }
        app.carve_known = true;
        SetCursor(cursor);
    }
    const auto r = carve_range();
    const auto size = typed_carve_gib();
    if (r.max >= r.min && r.max && (size < r.min || size > r.max))   // half of what is there, but no more than most people need
        SetWindowTextW(app.carve_size, std::to_wstring(std::min(r.max, std::max(r.min, std::min<unsigned long long>(200, r.max / 2)))).c_str());
    show_carve_info();
    const auto why = carve_problem();
    SetWindowTextW(app.status, why.empty() ? L"会从当前系统的分区末尾让出空间，里面的文件都保留" : why.c_str());
}

// Text for target.boot_name: drop what the task format refuses (quotes, ';', control characters)
// and cut at 64 UTF-8 bytes on a character boundary. Empty means "keep the image's own name".
std::string menu_name(const std::wstring& typed) {
    std::wstring w;
    for (wchar_t c : typed) if (c >= 0x20 && c != 0x7F && c != L'"' && c != L';') w.push_back(c);
    while (!w.empty() && w.front() == L' ') w.erase(0, 1);
    while (!w.empty() && w.back() == L' ') w.pop_back();
    std::string out = narrow(w);
    if (out.size() > 64) {
        size_t cut = 64;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.resize(cut);
        while (!out.empty() && out.back() == ' ') out.pop_back();
    }
    return out;
}

// The image's default language as a task value, or empty if it does not look like "zh-CN".
std::string locale_tag(const std::wstring& lang) {
    if (lang.size() < 2 || lang.size() > 20) return {};
    for (wchar_t c : lang) if (!iswalnum(c) && c != L'-') return {};
    return narrow(lang);
}

void set_default_boot_name() {
    const auto* img = selected_image();
    SetWindowTextW(app.boot_name, img ? default_menu_name(*img).c_str() : L"");
}

void refresh_buttons() {
    const bool rehearsed = !app.rehearsed_task.empty();
    EnableWindow(app.check, !app.busy);
    EnableWindow(app.refresh, !app.busy);
    ShowWindow(app.code_label, rehearsed ? SW_SHOW : SW_HIDE);
    ShowWindow(app.code, rehearsed ? SW_SHOW : SW_HIDE);
    wchar_t typed[40]{};
    GetWindowTextW(app.code, typed, 40);
    const bool code_ok = rehearsed && lower(typed) == lower(widen(app.rehearsed_code));
    const bool interlock = app.demo || write_interlock_set();
    EnableWindow(app.execute, !app.busy && code_ok && interlock);
}

// Any change of a key choice discards a passed rehearsal.
void invalidate(const wchar_t* why = nullptr) {
    if (!app.rehearsed_task.empty() && why) append_log(std::wstring(L"—— ") + why + L"，之前的演练结果已作废，请重新演练。");
    app.rehearsed_task.clear();
    app.rehearsed_code.clear();
    SetWindowTextW(app.code, L"");
    refresh_buttons();
}

// Why this disk cannot take a portable system, empty when it can.
std::wstring disk_problem(System& sys, const Disk& disk, const std::vector<Partition>& parts) {
    auto in_use = sys.volumes_in_use();
    for (const auto& v : {app.env.windows_volume, sys.boot_volume(), app.source_volume, app.payload_volume}) in_use.push_back(v);
    if (const auto medium = sys.boot_medium(); !medium.empty()) in_use.push_back(sys.volume_of_path(medium));
    const auto* img = selected_image();
    if (const auto why = portable_disk_problem(disk, parts, in_use, img && img->total_bytes ? needed_bytes(*img) : 1); !why.empty()) return widen(why);
    for (const auto& p : partitions_of(disk, parts))
        if (!p.volume.empty() && sys.encryption(p) == Encryption::locked) return (p.letter.empty() ? std::wstring(L"有分区") : p.letter) + L" 已加密并锁定，请先在「此电脑」中解锁";
    return {};
}

void fill_disks() {
    auto sys = make_system();
    for (size_t i = 0; i < app.disks.size(); ++i) {
        const auto& d = app.disks[i];
        if (!d.usb) continue;
        const auto on_disk = partitions_of(d, app.parts);
        std::wstring letters;
        for (const auto& p : on_disk) if (!p.letter.empty()) letters += (letters.empty() ? L"" : L" ") + p.letter;
        const auto why = disk_problem(*sys, d, app.parts);
        const std::wstring cols[] = {letters.empty() ? L"—" : letters, d.model.empty() ? L"USB 硬盘" : widen(d.model), L"整块硬盘", gib_text(d.size), std::to_wstring(d.number),
                                     std::to_wstring(on_disk.size()), !why.empty() ? L"不能选：" + why : d.removable ? L"U 盘，装好后可能很慢。会清空整块" : L"会清空整块硬盘，包括上面的所有分区"};
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(app.disk_rows.size());
        item.pszText = const_cast<wchar_t*>(cols[0].c_str());
        const int row = ListView_InsertItem(app.targets, &item);
        for (int c = 1; c < 7; ++c) ListView_SetItemText(app.targets, row, c, const_cast<wchar_t*>(cols[c].c_str()));
        app.disk_rows.push_back(static_cast<int>(i));
        if (token(d) == app.chosen_disk) ListView_SetItemState(app.targets, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
}

void fill_roles() {
    if (portable_mode()) {
        app.keep_part = -1;
        app.boot_choices.clear();
        SetWindowTextW(app.keep, L"电脑上的系统：不改动，启动菜单也不变");
        SendMessageW(app.boot, CB_RESETCONTENT, 0, 0);
        SendMessageW(app.boot, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"新建在移动硬盘上"));
        SendMessageW(app.boot, CB_SETCURSEL, 0, 0);
        EnableWindow(app.boot, FALSE);
        return;
    }
    // Kept system (dual): the running Windows; in WinPE the first other partition that holds Windows.
    auto sys = make_system();
    const int target = selected_target();
    app.keep_part = -1;
    for (size_t i = 0; i < app.parts.size(); ++i)
        if (!app.env.windows_volume.empty() && lower(app.parts[i].volume) == lower(app.env.windows_volume)) app.keep_part = static_cast<int>(i);
    if (app.keep_part < 0)
        for (size_t i = 0; i < app.parts.size(); ++i)
            if (static_cast<int>(i) != target && is_data_partition(app.parts[i]) && has_windows(*sys, app.parts[i])) { app.keep_part = static_cast<int>(i); break; }
    std::wstring keep_text = L"保留的系统：";
    if (!dual_mode()) keep_text += via_pe() ? L"无。当前的 Windows 和 C 盘上的全部文件都会被删除" : L"（覆盖模式不保留系统）";
    else if (app.keep_part < 0) keep_text += L"未找到现有 Windows";
    else {
        const auto& k = app.parts[app.keep_part];
        keep_text += (k.letter.empty() ? L"(无盘符)" : k.letter) + L"  " + k.label + L"  磁盘 " + std::to_wstring(k.disk) +
                     L"  ·  保留现有 Windows，向其启动菜单添加新系统";
    }
    SetWindowTextW(app.keep, keep_text.c_str());

    // Boot partition candidates; prefer the one on the target's disk, then the kept system's disk.
    SendMessageW(app.boot, CB_RESETCONTENT, 0, 0);
    app.boot_choices.clear();
    for (size_t i = 0; i < app.parts.size(); ++i) {
        const auto& p = app.parts[i];
        const bool ok = app.env.firmware == "uefi" ? (p.style == "GPT" && p.gpt_type == kGptEsp) : (p.style == "MBR" && p.mbr_active);
        // A second system never goes onto the partition the computer starts from.
        if (!ok || (dual_mode() && static_cast<int>(i) == target)) continue;
        app.boot_choices.push_back(static_cast<int>(i));
        const auto text = (app.env.firmware == "uefi" ? L"EFI 系统分区" : L"活动系统分区") + std::wstring(L"  磁盘 ") +
                          std::to_wstring(p.disk) + L" 分区 " + std::to_wstring(p.number) + L"  " + widen(p.filesystem) +
                          L"  " + gib_text(static_cast<unsigned long long>(p.length));
        SendMessageW(app.boot, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
    }
    int pick = app.boot_choices.empty() ? -1 : 0;
    const unsigned long want[] = {target >= 0 ? app.parts[target].disk : ~0UL, app.keep_part >= 0 ? app.parts[app.keep_part].disk : ~0UL};
    for (const auto disk : want) {
        bool found = false;
        for (size_t c = 0; c < app.boot_choices.size() && !found; ++c)
            if (app.parts[app.boot_choices[c]].disk == disk) { pick = static_cast<int>(c); found = true; }
        if (found) break;
    }
    SendMessageW(app.boot, CB_SETCURSEL, pick, 0);
    // Only ask when there is a real choice.
    EnableWindow(app.boot, app.boot_choices.size() > 1);
}

// The row for a partition that is still to be made, right below the one it is taken from.
void add_carve_row(const Partition& c) {
    LVITEMW item{};
    item.mask = LVIF_TEXT;
    item.iItem = static_cast<int>(app.target_rows.size());
    item.pszText = const_cast<wchar_t*>(L"新建");
    const int row = ListView_InsertItem(app.targets, &item);
    const std::wstring cols[] = {L"从 " + c.letter + L" 分出", L"NTFS", L"自己填", std::to_wstring(c.disk), L"—",
                                 carve_encrypted().empty() ? L"让出 " + c.letter + L" 末尾的空闲空间，新建一个分区。" + c.letter + L" 里的文件都保留"
                                                           : c.letter + L" 有 BitLocker 加密，需先解密才能分出空间"};
    for (int i = 0; i < 6; ++i) ListView_SetItemText(app.targets, row, i + 1, const_cast<wchar_t*>(cols[i].c_str()));
    app.target_rows.push_back(kCarveRow);
}

void fill_targets() {
    auto sys = make_system();
    refresh_driver_option();
    ListView_DeleteAllItems(app.targets);
    app.target_rows.clear();
    app.disk_rows.clear();
    const bool portable = portable_mode();
    SetWindowTextW(app.target_title, portable ? L"移动硬盘" : L"Windows 安装分区");
    ShowWindow(app.legacy, portable ? SW_HIDE : SW_SHOW);   // only one system on it, so no menu
    ShowWindow(app.local, portable ? SW_SHOW : SW_HIDE);
    EnableWindow(app.boot_name, !portable);
    if (portable) {
        fill_disks();
        EnableWindow(app.targets, TRUE);
        fill_roles();
        refresh_carve();
        return;
    }
    const auto* img = selected_image();
    for (size_t i = 0; i < app.parts.size(); ++i) {
        const auto& p = app.parts[i];
        if (!is_data_partition(p) || p.volume.empty()) continue;
        std::wstring note;
        const bool running = is_running(p);
        const bool payload = !app.payload_volume.empty() && lower(p.volume) == lower(app.payload_volume);
        const auto enc = app.encryption[i];
        const bool encrypted = is_encrypted(enc);
        const bool small = img && img->total_bytes && static_cast<unsigned long long>(p.length) < needed_bytes(*img);
        if (via_pe())
            note = !running ? payload ? L"安装文件暂存分区（保留）" : L"不改动"
                 : encrypted ? L"当前的 Windows · 已用 BitLocker 加密，需先解密"
                 : small ? L"当前的 Windows · 容量不足，需要 " + gib_text(needed_bytes(*img))
                         : single_partition() ? L"当前的 Windows，将被清空并重装（安装文件也暂存在这里）" : L"当前的 Windows，将被清空并重装";
        else if (is_protected_source(p)) note = is_medium_folder(app.iso_path) ? L"安装介质（不可作为目标）" : L"镜像文件所在分区（不可作为目标）";
        else if (running) note = enc == Encryption::active ? L"当前运行的 Windows · BitLocker 已开启，安装前需暂停保护" : L"当前运行的 Windows（不可作为目标）";
        else if (payload) note = app.iso_path.empty() ? L"安装镜像所在分区（不可作为目标）" : L"安装文件暂存分区（不可作为目标）";
        else if (!target_encryption_problem(p, enc, true).empty()) note = L"已用 BitLocker 加密并锁定，需先解锁才能作为目标";
        else if (small)
            note = L"容量不足，需要 " + gib_text(needed_bytes(*img));
        else if (encrypted) note = has_windows(*sys, p) ? L"已有 Windows，已加密（已解锁），将被清空" : L"已加密（已解锁），将被清空";
        else if (has_windows(*sys, p)) note = L"已有 Windows，将被清空";
        else note = L"可用，将被清空";
        if (p.usb && !is_protected_source(p)) note = L"USB 磁盘 · " + note;
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(app.target_rows.size());
        std::wstring letter = p.letter.empty() ? L"—" : p.letter;
        item.pszText = letter.data();
        const int row = ListView_InsertItem(app.targets, &item);
        const std::wstring cols[] = {p.label, widen(p.filesystem), gib_text(static_cast<unsigned long long>(p.length)),
                                     std::to_wstring(p.disk), std::to_wstring(p.number), note};
        for (int c = 0; c < 6; ++c) ListView_SetItemText(app.targets, row, c + 1, const_cast<wchar_t*>(cols[c].c_str()));
        app.target_rows.push_back(static_cast<int>(i));
        if (static_cast<int>(i) == carve_source()) add_carve_row(p);
    }
    if (via_pe())
        for (size_t r = 0; r < app.target_rows.size(); ++r)
            if (app.target_rows[r] == selected_target()) ListView_SetItemState(app.targets, static_cast<int>(r), LVIS_SELECTED, LVIS_SELECTED);
    // Refilling the list must not undo the choice, unless that partition has another role by now.
    for (size_t r = 0; !via_pe() && r < app.target_rows.size(); ++r) {
        if (app.target_rows[r] == kCarveRow) {
            if (app.chosen_target == kCarveChoice) ListView_SetItemState(app.targets, static_cast<int>(r), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            continue;
        }
        const auto& p = app.parts[app.target_rows[r]];
        if (token(p) == app.chosen_target && !is_running(p) && lower(p.volume) != lower(app.payload_volume) && !is_protected_source(p))
            ListView_SetItemState(app.targets, static_cast<int>(r), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    EnableWindow(app.targets, !via_pe());
    fill_roles();
    refresh_carve();
}

void show_environment() {
    set_status(portable_mode() && app.disk_rows.empty() ? L"没有找到 USB 移动硬盘。插好以后，点「刷新磁盘」" : app.environment);
}

void load_machine() {
    app.carve_known = false;
    try {
        auto sys = make_system();
        app.env = sys->environment();
        app.parts = sys->inventory();
        app.disks = sys->disks();
        app.encryption.clear();
        for (const auto& p : app.parts) app.encryption.push_back(p.volume.empty() ? Encryption::none : sys->encryption(p));
        app.packages = app.env.winpe ? DriverPackages{} : sys->driver_packages();
        // Without any Windows on this computer there is nothing to keep.
        if (app.env.winpe && std::none_of(app.parts.begin(), app.parts.end(), [&](const Partition& p) { return is_data_partition(p) && has_windows(*sys, p); })) {
            SendMessageW(app.dual, BM_SETCHECK, BST_UNCHECKED, 0);
            SendMessageW(app.replace, BM_SETCHECK, BST_CHECKED, 0);
        }
        // JYPE has just partitioned an empty disk: that is where the user wants Windows.
        wchar_t fresh[8]{};
        DWORD size = sizeof fresh;
        if (app.env.winpe && app.chosen_target.empty() &&
            RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\JYPE", L"WinPart", RRF_RT_REG_SZ, nullptr, fresh, &size) == ERROR_SUCCESS)
            for (const auto& p : app.parts) if (!p.letter.empty() && p.letter[0] == fresh[0] && is_data_partition(p)) app.chosen_target = token(p);
    } catch (const std::exception& e) {
        append_log(L"读取磁盘信息失败：" + widen(e.what()));
        app.parts.clear();
        app.disks.clear();
        app.encryption.clear();
    }
    fill_targets();
    std::wstring env = L"运行环境：" + std::wstring(app.env.winpe ? L"WinPE" : L"完整 Windows") + L" · " + widen(app.env.arch) +
                       L" · " + (app.env.firmware == "uefi" ? L"UEFI" : app.env.firmware == "bios" ? L"Legacy BIOS" : L"未知固件") +
                       (app.env.elevated ? L" · 管理员" : L" · 未以管理员身份运行（执行需要管理员）");
    SetWindowTextW(app.replace, app.env.winpe ? L"清空选中的分区并安装" : L"覆盖当前系统");
    if (app.demo) env += L" · 演示模式：磁盘和镜像均为虚构，不会写入任何东西";
    else if (!write_interlock_set()) env += L" · 未设置 JY_INSTALL_ALLOW_WRITE=1，只能演练";
    app.environment = env;
    show_environment();
    invalidate(L"重新读取了磁盘信息");
}

std::wstring parts_text() { return app.payload_parts > 1 ? L" 等 " + std::to_wstring(app.payload_parts) + L" 个分卷" : L""; }

// Size of the copy an earlier rehearsal left on that volume; it is reused or replaced.
unsigned long long earlier_copy(System& sys, const std::wstring& volume) {
    unsigned long long bytes = 0;
    for (const auto& f : part_paths(volume + app.payload_relative.substr(1), app.payload_parts))
        if (sys.file_exists(f)) bytes += sys.file_size(f);
    return bytes;
}

// Chooses the partition that receives the files copied out of the ISO. When the running Windows is
// replaced it cannot be that one, and an encrypted partition could not be read after the restart.
void pick_staging(System& sys) {
    if (app.iso_path.empty()) return;   // an image file is used where it is, whatever the kind of installation
    app.payload_volume.clear();
    if (from_medium()) return;
    const bool pe = via_pe();
    // WinPE needs room for its image and for mounting it once.
    const auto bytes = app.iso_size + (pe ? 2 * app.iso_boot_size : 0) + driver_bytes();
    auto free = [&](const Partition& p) -> unsigned long long {
        if (pe && (is_running(p) || sys.encryption(p) != Encryption::none)) return 0;
        if (portable_mode() && p.usb) return 0;   // may be the disk that is going to be cleared
        return sys.free_bytes(p.volume) + earlier_copy(sys, p.volume);
    };
    auto pick = choose_staging(app.parts, app.env.windows_volume, bytes, free, [&](const Partition& p) { return has_windows(sys, p); });
    if (pick.index < 0 && pe) {
        // No other partition can take the files: use the running Windows' own. WinPE then deletes
        // everything around them instead of formatting. Leave the old system some room until then.
        constexpr unsigned long long kBreathing = 2 * GiB;
        const auto running = selected_target();
        if (running >= 0 && sys.encryption(app.parts[running]) == Encryption::none) {
            const auto& c = app.parts[running];
            const auto available = sys.free_bytes(c.volume) + earlier_copy(sys, c.volume);
            if (available >= bytes + kBreathing) {
                pick.index = running;
                append_log(L"没有其他分区能放安装文件，改为暂存在当前系统的分区。重启后会清空这个分区的其他内容，装完再删除安装文件。");
            } else {
                pick.reason = "没有其他分区能放安装文件，当前系统的分区可用空间也不够：需要 " + narrow(gib_text(bytes + kBreathing)) + "，现有 " + narrow(gib_text(available));
            }
        }
    }
    if (pick.index < 0) {
        append_log(widen(pick.reason) + (pe ? L"。加密的分区不能用来放安装文件" : L""));
        return;
    }
    const auto& p = app.parts[pick.index];
    app.payload_volume = p.volume;
    append_log(L"安装文件 " + app.iso_inner + parts_text() + L"（" + gib_text(app.iso_size) + L"）将在演练时复制到 " +
               (p.letter.empty() ? L"(无盘符分区)" : p.letter) + app.payload_relative +
               L"。这是演练时唯一的写入；之后从这份副本校验和安装。");
}

// Makes one of the ISO's payloads the one to install from and picks where it will be staged.
void use_payload(System& sys, int which) {
    if (which == app.payload) return;
    const auto& p = app.payloads[which];
    app.payload = which;
    app.iso_inner = p.image;
    app.iso_size = p.image_size;
    app.iso_boot_size = p.boot_size;
    app.payload_parts = p.parts;
    app.payload_relative = staged_relative_path(app.iso_path, p.image);
    pick_staging(sys);
}

// ISO: attach read-only, read the editions, pick where the payload will be staged, detach.
// Nothing is copied here; the copy happens when the user starts a rehearsal.
void load_iso(System& sys, const std::wstring& path) {
    const OpenMedium medium(sys, path);
    app.payloads = find_iso_payloads(sys, medium.root());
    app.source_volume = sys.volume_of_path(path);
    // The running architecture first; versions this machine cannot start are left out if others remain.
    auto fits = [](const IsoPayload& p) { return architecture_problem(app.env, p.images[0].architecture).empty(); };
    std::stable_sort(app.payloads.begin(), app.payloads.end(), [](const IsoPayload& a, const IsoPayload& b) {
        return (a.images[0].architecture == app.env.arch) > (b.images[0].architecture == app.env.arch);
    });
    if (std::any_of(app.payloads.begin(), app.payloads.end(), fits))
        for (auto it = app.payloads.begin(); it != app.payloads.end();) {
            if (fits(*it)) { ++it; continue; }
            const auto arch = it->images[0].architecture;
            append_log(L"镜像里还有 " + widen(arch) + L" 版本，没有列出：" + widen(architecture_problem(app.env, arch)));
            it = app.payloads.erase(it);
        }
    for (size_t i = 0; i < app.payloads.size(); ++i)
        for (const auto& img : app.payloads[i].images) { app.images.push_back(img); app.image_payload.push_back(static_cast<int>(i)); }
    app.iso_path = path;
    use_payload(sys, 0);
    if (from_medium()) append_log(L"安装文件 " + app.iso_inner + parts_text() + L"（" + gib_text(app.iso_size) + L"）会直接从这里读取，不用先复制到硬盘。安装完成前请不要拔掉或弹出。");
}

// "E:\\sources\\install.wim" on a disc or USB drive -> "E:\\"; empty for any other place. Such drives have no
// partition identity to install from, but as a medium they do not need one.
std::wstring medium_of_file(System& sys, const std::wstring& path) {
    std::wstring volume, relative;
    if (sys.locate(path, volume, relative) && !app.env.winpe)
        for (const auto& p : app.parts) if (lower(p.volume) == lower(volume) && !p.usb) return {};
    const auto name = lower(path);
    for (const wchar_t* file : {L"\\sources\\install.wim", L"\\sources\\install.esd", L"\\sources\\install.swm"}) {
        const auto n = wcslen(file);
        if (name.size() > n && name.compare(name.size() - n, n, file) == 0) return path.substr(0, path.size() - n + 1);
    }
    return {};
}

void load_image(const std::wstring& path) {
    SendMessageW(app.index, CB_RESETCONTENT, 0, 0);
    app.images.clear();
    app.payload_volume.clear();
    app.payload_relative.clear();
    app.payload_parts = 1;
    app.iso_path.clear();
    app.iso_inner.clear();
    app.source_volume.clear();
    app.payloads.clear();
    app.image_payload.clear();
    app.payload = -1;
    if (path.empty()) { fill_targets(); return; }
    std::wstring source = path;
    if (!is_medium_folder(path) && !(path.size() > 4 && lower(path.substr(path.size() - 4)) == L".iso")) {
        source = medium_of_file(*make_system(), path);
        if (!source.empty()) { append_log(L"这个文件在安装介质里，改为使用整个介质：" + source); SetWindowTextW(app.path, source.c_str()); }
    }
    const bool iso = !source.empty();
    try {
        if (iso) {
            auto sys = make_system();
            load_iso(*sys, source);
        } else {
        auto sys = make_system();
        std::wstring volume, relative;
        if (!sys->locate(path, volume, relative)) throw std::runtime_error("无法确定镜像所在分区");
        const auto files = image_files(*sys, path);
        app.images = sys->wim_images(path);
        if (app.images.empty()) throw std::runtime_error("镜像中没有可识别的系统版本");
        app.payload_volume = volume;
        app.payload_relative = relative;
        app.payload_parts = static_cast<unsigned>(files.size());
        }
        for (const auto& img : app.images) {
            const auto text = L"索引 " + std::to_wstring(img.index) + L" · " + img.name + L" · " + widen(img.architecture) +
                              (img.total_bytes ? L" · 展开 " + gib_text(img.total_bytes) : L"");
            SendMessageW(app.index, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
        }
        SendMessageW(app.index, CB_SETCURSEL, 0, 0);   // single index is selected automatically
        set_default_boot_name();
        append_log(L"已读取镜像：" + (iso ? source : path) + (iso ? L"" : parts_text()) + L"（" + std::to_wstring(app.images.size()) + L" 个版本）");
    } catch (const std::exception& e) {
        append_log(L"无法读取镜像：" + widen(e.what()));
    }
    fill_targets();
    invalidate(L"更换了镜像");
}

// Started from an install disc, or in the WinPE of one: use its image without asking.
void load_own_medium() {
    auto sys = make_system();
    const auto found = find_medium(*sys, app.media.empty() ? program_dir() : app.media, app.env.winpe);
    if (!found.root.empty()) {
        append_log(L"找到安装介质 " + found.root + L"，直接使用里面的镜像。要装别的镜像，请点「浏览…」。");
        SetWindowTextW(app.path, found.root.c_str());
        load_image(found.root);
        return;
    }
    if (found.candidates.empty()) {
        if (app.env.winpe) append_log(L"没有找到安装介质。U 盘或光盘刚插好的话，请重新打开本程序，或点「浏览…」选择镜像。");
        return;
    }
    std::wstring list;
    for (const auto& root : found.candidates) list += (list.empty() ? L"" : L"、") + root;
    append_log(L"有多个盘里都有安装镜像：" + list + L"。请点「浏览…」，选择要用的那个盘里的 sources\\install 文件。");
}

std::string make_code() {
    std::random_device rd;
    char buf[16];
    snprintf(buf, sizeof buf, "%08X", static_cast<unsigned>(rd()) | 0x10000000u);
    return buf;
}

std::string ascii_label(const std::wstring& name) {
    std::string out;
    for (wchar_t c : name) {
        if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L' ' || c == L'-' || c == L'_' || c == L'.')
            out.push_back(static_cast<char>(c));
        if (out.size() >= 32) break;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out.empty() ? "Windows" : out;
}

bool restart_computer() {
    HANDLE token{};
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        if (LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid)) AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr);
        CloseHandle(token);
    }
    // A real restart: fast startup only applies to shutting down. Unsaved work may still stop it.
    return ExitWindowsEx(EWX_REBOOT, SHTDN_REASON_MAJOR_OPERATINGSYSTEM | SHTDN_REASON_MINOR_INSTALLATION | SHTDN_REASON_FLAG_PLANNED) != 0;
}

std::string new_guid() {
    GUID g{};
    wchar_t text[40]{};
    if (FAILED(CoCreateGuid(&g)) || !StringFromGUID2(g, text, 40)) throw std::runtime_error("无法生成启动项标识");
    return narrow(text);
}

std::wstring with_backslash(std::wstring folder) {
    if (!folder.empty() && folder.back() != L'\\') folder += L'\\';
    return folder;
}

std::wstring program_dir() {
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::wstring s = self;
    return s.substr(0, s.find_last_of(L'\\') + 1);
}

// The tool bundle keeps the 64-bit programs at its root and the 32-bit ones in its x86 folder.
std::wstring tool_dir(bool x64) {
    const auto own = program_dir();
    if (x64 == (sizeof(void*) == 8)) return own;
    if (!x64) return own + L"x86\\";
    return own.substr(0, own.find_last_of(L'\\', own.size() - 2) + 1);
}

#ifndef _WIN64
// 32-bit program started on 64-bit Windows: hand over to the 64-bit one. True when this process should end.
bool hand_over_to_x64() {
    BOOL emulated = FALSE;
    if (!IsWow64Process(GetCurrentProcess(), &emulated) || !emulated) return false;
    const auto exe = tool_dir(true) + L"jy_install_gui.exe";
    std::wstring args = L"\"" + exe + L"\"";
    // Without the last backslash: \" would be read as a quotation mark.
    if (!app.media.empty()) args += L" --media \"" + app.media.substr(0, app.media.size() - 1) + L"\"";
    if (!app.initial_image.empty()) args += L" \"" + app.initial_image + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    DWORD type{};
    if (GetBinaryTypeW(exe.c_str(), &type) && type == SCS_64BIT_BINARY &&
        CreateProcessW(exe.c_str(), args.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        MessageBoxW(nullptr, L"这是 64 位 Windows，请运行工具包根目录里的 jy_install_gui.exe。", L"JY System Installer", MB_ICONINFORMATION);
    }
    return true;
}
#endif

void on_done(Done* d) {
    app.busy = false;
    if (!d->execute && d->outcome == Outcome::rehearsed) {
        app.rehearsed_task = d->task_text;
        app.rehearsed_code = d->code;
        SetWindowTextW(app.code_label, (L"演练通过。输入确认码 " + widen(d->code) + L" 后可开始安装：").c_str());
        append_log(L"确认码：" + widen(d->code) + L"（填入「开始安装」左侧的输入框）");
        set_status(app.iso_path.empty() || from_medium() ? L"演练通过，未写入任何磁盘" : L"演练通过：安装文件已暂存，原有的文件没有改动");
    } else if (d->execute && d->outcome == Outcome::prepared) {
        set_status(L"安装环境已准备好");
        const auto text = d->task_text;
        const auto pe = d->pe;
        invalidate();
        if (MessageBoxW(app.wnd, (L"准备完成，原来的系统和文件还没有改动。\n\n现在重启并开始安装吗？请先保存其他程序里的工作。\n重启后还有 10 秒可以取消。\n\n" +
                                 std::wstring(is_medium_folder(app.iso_path) ? L"安装文件已经复制到硬盘。如果用的是 U 盘或光盘，请先拔掉或取出，免得电脑从它启动。\n\n" : L"") + L"选「否」会撤销这次准备。").c_str(),
                        L"重启并安装", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) == IDYES) {
            set_status(app.demo ? L"演示模式：到这里会重启电脑" : L"正在重启……");
            if (!app.demo && !restart_computer()) {
                set_status(L"没能自动重启，请手动重启电脑。下次启动会开始安装");
            }
        } else {
            try {
                auto sys = make_system();
                cancel_pe(text, *sys, pe);
                set_status(L"已撤销。暂存的安装文件还在 \\JY\\staging，不需要时可以删除");
            } catch (const std::exception& e) {
                set_status(L"没有撤销干净：" + widen(e.what()));
                MessageBoxW(app.wnd, L"临时启动项没有撤销，下次启动仍会进入安装环境。\n到时请在 10 秒内点「取消，返回原系统」。", L"JY System Installer", MB_ICONERROR);
            }
        }
    } else if (d->execute) {
        app.rehearsed_task.clear();
        app.rehearsed_code.clear();
        SetWindowTextW(app.code, L"");
        const auto ran = parse_task(d->task_text);
        const bool carved = !ran.carve_from.empty() && d->outcome != Outcome::refused, portable = ran.mode == "portable";
        if (carved || (portable && d->outcome != Outcome::refused)) {   // the partitions are not what they were
            app.chosen_target.clear();
            app.chosen_disk.clear();
            load_machine();
        }
        set_status(d->outcome == Outcome::installed ? L"安装完成" :
                   d->outcome == Outcome::refused ? L"已停止：写入前检查未通过，磁盘未被修改" :
                   carved ? L"安装没有完成，原来的系统和文件都在，详见日志" : portable ? L"安装没有完成，电脑自己的硬盘没有改动，详见日志" : L"安装失败：目标分区可能已部分写入，详见日志");
        if (portable && d->outcome == Outcome::installed) {
            MessageBoxW(app.wnd, (L"安装完成。\n\n要用它时，把移动硬盘插到电脑上，开机时按启动菜单键（常见的是 F12、F11、F8 或 Esc），选这块硬盘启动。\n\n" +
                                  (ran.local_disks ? widen(kPortableNote) + L"。\n\n" : L"") + L"拔下之前，请先安全弹出。").c_str(), L"JY System Installer", MB_ICONINFORMATION);
        } else if (app.env.winpe && d->outcome == Outcome::installed) {
            if (MessageBoxW(app.wnd, L"安装完成。\n\n现在重启吗？重启时请拔掉 U 盘或取出光盘。", L"JY System Installer", MB_ICONINFORMATION | MB_YESNO) == IDYES &&
                !app.demo && reinterpret_cast<INT_PTR>(ShellExecuteW(app.wnd, nullptr, L"wpeutil.exe", L"reboot", nullptr, SW_HIDE)) <= 32)
                set_status(L"安装完成。没能自动重启，请手动重启电脑");
        } else MessageBoxW(app.wnd, d->outcome == Outcome::installed ? L"安装完成。重启后从启动菜单选择新系统。" : widen(d->reason).c_str(),
                           L"JY System Installer", d->outcome == Outcome::installed ? MB_ICONINFORMATION : MB_ICONERROR);
    } else {
        set_status(L"演练未通过：" + widen(d->reason));
    }
    SendMessageW(app.progress, PBM_SETPOS, 0, 0);
    refresh_buttons();
    // The button that had the keyboard was disabled meanwhile, and in WinPE there may be no working mouse.
    if (GetForegroundWindow() == app.wnd) SetFocus(!d->execute && d->outcome == Outcome::rehearsed ? app.code : app.check);
    delete d;
}

void post_line(HWND wnd, const std::string& line) {
    PostMessageW(wnd, WM_APP_LINE, 0, reinterpret_cast<LPARAM>(new std::wstring(widen(line))));
}

// Where a task that reads straight from a medium finds it, and where it logs meanwhile.
void set_medium(Options& o, const std::wstring& path, const OpenMedium& medium) {
    o.medium_root = medium.root();
    if (!is_medium_folder(path)) o.medium_file = path;
    wchar_t windows[MAX_PATH]{};
    GetWindowsDirectoryW(windows, MAX_PATH);
    o.medium_logs = std::wstring(windows, 3) + L"JY\\logs\\";   // the RAM disk
}

void start_rehearsal() {
    const auto* img = selected_image();
    const int target = selected_target();
    const int boot_item = static_cast<int>(SendMessageW(app.boot, CB_GETCURSEL, 0, 0));
    const bool carve = carving(), portable = portable_mode();
    const Disk* disk = selected_disk();
    if (carve) { reread_carve_encryption(); show_carve_info(); }
    bool wipe_encrypted = false;
    std::wstring problem;
    if (!img) problem = L"请先选择镜像和版本";
    else if (img->total_bytes == 0) problem = L"镜像没有记录展开大小，无法估算所需容量";
    else if (const auto why = architecture_problem(app.env, img->architecture); !why.empty()) problem = widen(why);
    else if (via_pe() && app.iso_path.empty()) problem = L"覆盖当前系统需要选完整的 ISO：安装环境要用里面的 boot.wim";
    else if (via_pe() && app.iso_boot_size == 0) problem = L"镜像里没有 sources\\boot.wim，不能用来覆盖当前系统";
    else if (!app.iso_path.empty() && !from_medium() && app.payload_volume.empty()) problem = L"没有分区能暂存安装文件，原因见日志";
    else if (portable) {
        if (app.env.firmware != "uefi") problem = L"这台电脑用传统 BIOS 启动，不能制作移动系统，请换一台 UEFI 电脑";
        else if (img->architecture != "x64") problem = L"移动硬盘只支持 64 位系统";
        else if (app.disk_rows.empty()) problem = L"没有找到 USB 移动硬盘。插好以后，点「刷新磁盘」";
        else if (!disk) problem = L"请在列表中选择移动硬盘";
        else {
            auto sys = make_system();   // a fresh reading: something on it may have been unlocked meanwhile
            problem = disk_problem(*sys, *disk, sys->inventory());
            if (!problem.empty()) problem = widen(disk_name(*disk)) + L"：" + problem;
        }
    }
    else if (target < 0 && !carve) problem = L"请在列表中选择目标分区";
    else if (target >= 0 && is_protected_source(app.parts[target])) problem = L"这个分区是安装镜像的来源，不能作为目标，请选别的分区";
    else if (carve && !carve_problem().empty()) problem = carve_problem();
    else if (boot_item < 0 || boot_item >= static_cast<int>(app.boot_choices.size())) problem = app.env.winpe ? L"没有找到可用的引导分区。空硬盘请先用分区工具分好区，再点「刷新磁盘」" : L"没有找到可用的引导分区";
    else if (dual_mode() && app.keep_part < 0) problem = L"保留原系统模式需要一个现有 Windows 分区。电脑上没有别的 Windows 时，请选另一种安装方式";
    else {
        // Ask now, with a fresh reading, instead of after copying several GiB out of an ISO.
        auto sys = make_system();
        std::string why;
        if (!carve) {
            auto now = app.parts[target];   // may have been unlocked since the list was filled
            for (const auto& p : sys->inventory()) if (token(p) == token(now)) now = p;
            const auto state = sys->encryption(now);
            wipe_encrypted = dual_mode() && is_encrypted(state);
            why = target_encryption_problem(now, state, wipe_encrypted);
        }
        if (why.empty() && dual_mode()) why = keep_encryption_problem(app.parts[app.keep_part], sys->encryption(app.parts[app.keep_part]));
        problem = widen(why);
    }
    if (!problem.empty()) { set_status(problem); MessageBoxW(app.wnd, problem.c_str(), L"无法演练", MB_ICONWARNING); return; }

    const Partition* payload = nullptr;
    for (const auto& p : app.parts) if (lower(p.volume) == lower(app.payload_volume)) payload = &p;
    const bool direct = from_medium();
    if (!payload && !direct) { MessageBoxW(app.wnd, (L"镜像所在分区无法用分区身份识别，请把镜像复制到本机硬盘分区。" +
                                               std::wstring(app.payload_parts > 1 ? L"这是分卷镜像，" + std::to_wstring(app.payload_parts) + L" 个文件都要复制到同一个文件夹。" : L"")).c_str(), L"无法演练", MB_ICONWARNING); return; }

    // Everything the worker needs, captured by value.
    SYSTEMTIME t{};
    GetLocalTime(&t);
    char id[64];
    snprintf(id, sizeof id, "gui-%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    const auto code = make_code();
    std::string head = "JY-PE-TASK 1\n; generated by jy_install_gui\n[task]\nid = " + std::string(id) +
                       "\nmode = " + (dual_mode() ? "dual" : portable ? "portable" : "replace") + "\nfirmware = " + app.env.firmware +
                       "\nconfirm_code = " + code +
                       "\nbypass_win11_checks = " + (SendMessageW(app.bypass, BM_GETCHECK, 0, 0) == BST_CHECKED ? "yes" : "no") +
                       "\nboot_menu = " + (!portable && SendMessageW(app.legacy, BM_GETCHECK, 0, 0) == BST_CHECKED ? "legacy" : "standard") +
                       (driver_bytes() ? "\ncopy_drivers = yes" : "") + "\n";
    std::string tail = "index = " + std::to_string(img->index) + "\narchitecture = " + img->architecture + "\n";
    wchar_t typed_name[256]{};
    GetWindowTextW(app.boot_name, typed_name, 256);
    const auto name = menu_name(typed_name);
    // bcdboot writes en-us; the legacy menu takes language and font from the default entry.
    const auto locale = locale_tag(img->language).empty() ? std::string() : "\nboot_locale = " + locale_tag(img->language);
    std::string rest;
    if (portable) rest = "[target]\ndisk = " + token(*disk) + "\nlocal_disks = " + (SendMessageW(app.local, BM_GETCHECK, 0, 0) == BST_CHECKED ? "yes" : "no") +
                         "\nlabel = " + ascii_label(img->name) + "\nrequired_bytes = " + std::to_string(needed_bytes(*img)) + locale + "\n";
    else rest = "[target]\n" + (carve ? "carve_from = " + token(app.parts[carve_source()]) + "\ncarve_bytes = " + std::to_string(typed_carve_gib() * GiB)
                                             : "partition = " + token(app.parts[target])) + "\nlabel = " + ascii_label(img->name) +
                       "\nrequired_bytes = " + std::to_string(needed_bytes(*img)) + (single_partition() || (target == app.boot_choices[boot_item] && !(app.env.winpe && without_boot_files(*make_system(), app.parts[target].volume))) ? "\nclear = files" : "") +
                       (wipe_encrypted ? "\nallow_encrypted = yes" : "") +
                       (name.empty() ? std::string() : "\nboot_name = " + name) + locale +
                       "\n[boot]\npartition = " + token(app.parts[app.boot_choices[boot_item]]) + "\n";
    if (dual_mode()) rest += "[keep]\npartition = " + token(app.parts[app.keep_part]) + "\n";
    const auto image_source = direct ? std::string("medium = yes") : "partition = " + token(*payload);
    const auto relative = direct ? L"\\" + app.iso_inner : app.payload_relative;
    const auto staged = part_paths(app.payload_volume + relative.substr(1), app.payload_parts);   // not used with a medium
    const auto parts = app.payload_parts;
    const auto iso = app.iso_path, iso_inner = app.iso_inner;
    const auto staged_at = direct ? std::wstring() : (payload->letter.empty() ? std::wstring(L"(无盘符分区)") : payload->letter) + relative + parts_text();

    app.busy = true;
    invalidate();
    app.busy = true;
    refresh_buttons();
    SendMessageW(app.log, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L""));
    set_status(iso.empty() || direct ? L"正在演练……" : L"正在暂存安装文件并演练……");
    const HWND wnd = app.wnd;
    const bool pe = via_pe();
    std::thread([=] {
        auto* done = new Done{false, Outcome::refused, {}, code, {}, {}};
        try {
            auto sys = make_system();
            Options o;
            o.prepare_pe = pe;
            auto files = staged;
            std::unique_ptr<OpenMedium> medium;   // stays open for all checks
            if (direct) {
                medium = std::make_unique<OpenMedium>(*sys, iso);
                files = part_paths(medium->root() + iso_inner, parts);
                set_medium(o, iso, *medium);
            } else if (!iso.empty()) {
                // Only write outside the target: copy the payload out of the read-only ISO into \JY\staging.
                const OpenMedium source(*sys, iso);
                const auto sources = part_paths(source.root() + iso_inner, parts);
                std::vector<unsigned long long> sizes;
                std::vector<size_t> missing;   // only these are copied
                for (size_t i = 0; i < files.size(); ++i) {
                    if (sys->same_copy(sources[i], files[i])) continue;
                    missing.push_back(i);
                    sizes.push_back(sys->file_size(sources[i]));
                }
                if (missing.empty()) {
                    post_line(wnd, "暂存 · 已有相同的副本 " + narrow(staged_at) + "，跳过复制");
                } else {
                    post_line(wnd, "暂存 · 复制 " + narrow(iso_inner) + " 到 " + narrow(staged_at) + "（不改动其他文件）");
                    int copied = -1;
                    const Progress progress = [&](int p) {
                        if (p / 10 != copied) { copied = p / 10; post_line(wnd, "  复制进度 " + std::to_string(p) + "%"); }
                    };
                    for (size_t k = 0; k < missing.size(); ++k)
                        sys->copy_file(sources[missing[k]], files[missing[k]], part_progress(sizes, k, progress));
                    post_line(wnd, "暂存 · 完成");
                }
            }
            post_line(wnd, "读取载荷大小并计算 SHA-256……");
            std::vector<unsigned long long> sizes;
            for (const auto& f : files) sizes.push_back(sys->file_size(f));
            int shown = -1;
            const Progress progress = [&](int p) {
                if (p / 10 != shown) { shown = p / 10; post_line(wnd, "  校验进度 " + std::to_string(p) + "%"); }
            };
            std::string recorded;   // size and SHA-256 of every file, as the task format wants them
            for (size_t i = 0; i < files.size(); ++i) {
                const auto digest = sys->sha256(files[i], part_progress(sizes, i, progress));
                recorded += i ? "part" + std::to_string(i + 1) + " = " + std::to_string(sizes[i]) + " " + digest + "\n"
                              : "size = " + std::to_string(sizes[i]) + "\nsha256 = " + digest + "\n";
            }
            const auto text = head + "[image]\n" + image_source + "\npath = " + narrow(relative) + "\n" + tail +
                              recorded + rest;
            const auto task = parse_task(text);
            const auto r = run_install(task, *sys, o, [&](const std::string& l) { post_line(wnd, l); });
            done->outcome = r.outcome;
            done->reason = r.reason;
            done->task_text = text;
        } catch (const std::exception& e) {
            done->reason = e.what();
            post_line(wnd, std::string("停止 · ") + e.what());
        }
        PostMessageW(wnd, WM_APP_DONE, 0, reinterpret_cast<LPARAM>(done));
    }).detach();
}

// For the last question: what else is lost when the ISO (or the folder it was unpacked to) is on the target.
std::wstring source_warning(int target) {
    if (app.iso_path.empty()) return {};
    if (target >= 0 && is_source(app.parts[target])) return L"你选的镜像也在这个分区，会一起删除。需要保留的话，请先移到别处。\n\n";
    // Windows does not tell which file is behind a drive that was opened with a double click.
    if (via_pe() && is_medium_folder(app.iso_path) && GetDriveTypeW(app.iso_path.c_str()) == DRIVE_CDROM)
        return L"如果 " + app.iso_path.substr(0, 2) + L" 是双击 ISO 文件打开的，而那个文件也在这个分区，它会一起删除。需要保留的话，请先移到别处。\n\n";
    return {};
}

void start_execute() {
    if (app.rehearsed_task.empty()) return;
    const int target = selected_target();
    std::wstring what = L"将清空以下分区并安装新系统：\n\n", ask = L"该分区上的全部数据会被删除，且无法恢复。确定继续吗？";
    if (target >= 0) {
        const auto& p = app.parts[target];
        if (parse_task(app.rehearsed_task).allow_encrypted) {   // two separate questions, both answered "No" by default
            const auto name = p.letter.empty() ? L"磁盘 " + std::to_wstring(p.disk) + L" 分区 " + std::to_wstring(p.number) : p.letter;
            if (MessageBoxW(app.wnd, (name + L" 已加密，里面的内容会全部清空，要继续吗？\n\n加密可能是上面的 Windows 自动开启的。如果不确定里面有什么，请先打开看一下。").c_str(),
                            L"目标分区已加密", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) return;
            what = name + L" 的内容将被清空，无法恢复！\n\n";
            ask = L"确定清空它并安装新系统吗？";
        }
        what += (p.letter.empty() ? L"(无盘符)" : p.letter) + L"  " + p.label + L"  " + gib_text(static_cast<unsigned long long>(p.length)) +
                L"  磁盘 " + std::to_wstring(p.disk) + L" 分区 " + std::to_wstring(p.number);
    }
    const auto task_now = parse_task(app.rehearsed_task);
    if (!task_now.target_disk.empty()) {   // two separate questions, both answered "No" by default
        const Disk* d = selected_disk();
        if (!d) return;
        const auto disk_text = widen(disk_name(*d));
        const auto lost = L"上面现有：" + widen(disk_contents(partitions_of(*d, app.parts)));
        if (MessageBoxW(app.wnd, (disk_text + L"会整块清空，包括上面的所有分区，要继续吗？\n\n" + lost).c_str(), L"清空移动硬盘", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) return;
        what = L"这块移动硬盘的全部内容将被清空，无法恢复！\n\n" + disk_text + L"\n" + lost;
        ask = L"电脑自己的硬盘和启动菜单不会改动。\n\n确定清空它并安装新系统吗？";
    }
    if (!task_now.carve_from.empty()) {
        const auto& c = app.parts[carve_source()];
        const auto plan = plan_carve(c, app.carve_space.gap, task_now.carve_bytes);
        what = L"将在 " + c.letter + L" 后面新建分区，安装第二个系统：\n\n" +
               (plan.shrink ? c.letter + L"  " + gib_text(static_cast<unsigned long long>(c.length)) + L" → " + gib_text(plan.source_length) + L"，里面的系统和文件都保留"
                            : c.letter + L"  大小不变，里面的系统和文件都保留") +
               L"\n新分区  " + gib_text(plan.length);
        ask = L"这会改动硬盘的分区。请先备份重要文件，笔记本请接上电源，过程中不要关机。\n\n";
        if (plan.shrink) ask += L"请先保存并关闭其他程序。\n\n";
        ask += L"确定继续吗？";
    }
    const bool pe = via_pe();
    what += pe ? std::wstring(L"\n\n这是当前正在使用的系统。Windows、已安装的程序，以及桌面、文档、下载等文件夹里的全部文件都会被删除，且无法恢复。\n\n")
                 + source_warning(target) +
                 L"接下来只做准备，重启后才会清空。确定继续吗？"
               : L"\n\n" + source_warning(target) + ask;
    if (MessageBoxW(app.wnd, what.c_str(), L"确认安装", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) return;

    const auto text = app.rehearsed_task, code = app.rehearsed_code;
    const bool direct = from_medium();                // copied: the worker must not read UI state
    const auto payload_volume = app.payload_volume, iso = app.iso_path;
    const auto task_file = payload_volume + L"JY\\tasks\\" + widen(parse_task(text).id) + L".jytask";
    app.busy = true;
    refresh_buttons();
    append_log(L"");
    append_log(L"======== 开始安装 ========");
    set_status(pe ? L"正在准备安装环境，原来的系统还不会改动……" : L"正在安装，请勿关闭窗口或关机……");
    PeRequest request;
    if (pe) {
        request.iso = app.iso_path;
        request.iso_prefix = app.payloads[app.payload].prefix;
        request.tool_dir_x64 = tool_dir(true);
        request.tool_dir_x86 = tool_dir(false);
        request.confirm_code = code;
        request.loader_id = new_guid();
        request.device_id = new_guid();
    }
    const HWND wnd = app.wnd;
    const bool demo = app.demo;
    std::thread([=] {
        auto* done = new Done{true, Outcome::refused, text, code, {}, request};
        try {
            const auto task = parse_task(text);
            Options o;
            o.execute = true;
            o.confirm_code = code;
            if (!demo && !direct) {
                // Keep the exact executed task next to the log, on the payload partition (never the target).
                CreateDirectoryW((payload_volume + L"JY").c_str(), nullptr);
                CreateDirectoryW((payload_volume + L"JY\\tasks").c_str(), nullptr);
                std::ofstream(task_file.c_str(), std::ios::binary) << text;
                o.task_path = task_file;
            }
            auto sys = make_system();
            std::unique_ptr<OpenMedium> medium;
            if (direct) { medium = std::make_unique<OpenMedium>(*sys, iso); set_medium(o, iso, *medium); }
            const auto say = [&](const std::string& l) { post_line(wnd, l); };
            const auto r = pe ? prepare_pe(text, *sys, request, say) : run_install(task, *sys, o, say);
            done->outcome = r.outcome;
            done->reason = r.reason;
        } catch (const std::exception& e) {
            done->reason = e.what();
            post_line(wnd, std::string("停止 · ") + e.what());
        }
        PostMessageW(wnd, WM_APP_DONE, 0, reinterpret_cast<LPARAM>(done));
    }).detach();
}

void on_line(std::wstring* line) {
    append_log(*line);
    const auto pct = line->find(L'%');
    if (pct != std::wstring::npos && line->find(L"进度") != std::wstring::npos) {
        size_t b = pct;
        while (b > 0 && iswdigit((*line)[b - 1])) --b;
        if (b < pct) SendMessageW(app.progress, PBM_SETPOS, std::stoi(line->substr(b, pct - b)), 0);
    }
    delete line;
}

HWND make(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, DWORD ex = 0) {
    HWND h_ = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), app.wnd,
                              reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(h_, WM_SETFONT, reinterpret_cast<WPARAM>(app.font), TRUE);
    return h_;
}

void create_controls() {
    make(L"STATIC", L"安装镜像", 0, 12, 10, 860, 20, 0);
    app.path = make(L"EDIT", L"", ES_AUTOHSCROLL | ES_READONLY | WS_TABSTOP, 12, 32, 700, 26, ID_PATH, WS_EX_CLIENTEDGE);
    make(L"BUTTON", L"浏览…", BS_PUSHBUTTON | WS_TABSTOP, 720, 31, 70, 28, ID_BROWSE);
    app.refresh = make(L"BUTTON", L"刷新磁盘", BS_PUSHBUTTON | WS_TABSTOP, 796, 31, 76, 28, ID_REFRESH);
    make(L"STATIC", L"系统版本", 0, 12, 70, 80, 20, 0);
    app.index = make(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 92, 66, 780, 300, ID_INDEX);
    app.dual = make(L"BUTTON", L"保留原系统，安装第二个系统", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, 12, 102, 240, 22, ID_DUAL);
    app.replace = make(L"BUTTON", L"覆盖当前系统", BS_AUTORADIOBUTTON, 262, 102, 210, 22, ID_REPLACE);
    app.portable = make(L"BUTTON", L"安装到移动硬盘", BS_AUTORADIOBUTTON, 482, 102, 390, 22, ID_PORTABLE);
    SendMessageW(app.dual, BM_SETCHECK, BST_CHECKED, 0);
    app.target_title = make(L"STATIC", L"Windows 安装分区", 0, 12, 132, 310, 20, 0);
    app.carve_label = make(L"STATIC", L"新分区大小", 0, 330, 132, 80, 20, 0);
    app.carve_size = make(L"EDIT", L"", ES_NUMBER | ES_RIGHT | WS_TABSTOP, 412, 128, 56, 24, ID_CARVE, WS_EX_CLIENTEDGE);
    SendMessageW(app.carve_size, EM_SETLIMITTEXT, 5, 0);
    app.carve_info = make(L"STATIC", L"", SS_ENDELLIPSIS, 474, 132, 398, 20, 0);
    app.targets = make(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP, 12, 154, 860, 150, ID_TARGETS, WS_EX_CLIENTEDGE);
    ListView_SetExtendedListViewStyle(app.targets, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    const std::pair<const wchar_t*, int> cols[] = {{L"盘符", 50}, {L"卷标", 140}, {L"文件系统", 70}, {L"大小", 90}, {L"磁盘", 45}, {L"分区", 45}, {L"说明", 400}};
    for (int i = 0; i < 7; ++i) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_WIDTH;
        c.pszText = const_cast<wchar_t*>(cols[i].first);
        c.cx = S(cols[i].second);
        ListView_InsertColumn(app.targets, i, &c);
    }
    app.keep = make(L"STATIC", L"保留的系统：", SS_ENDELLIPSIS, 12, 312, 860, 20, ID_KEEP);
    make(L"STATIC", L"引导分区", 0, 12, 342, 80, 20, 0);
    app.boot = make(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 92, 338, 780, 200, ID_BOOT);
    app.bypass = make(L"BUTTON", L"跳过 Windows 11 硬件限制", BS_AUTOCHECKBOX | WS_TABSTOP, 12, 372, 400, 22, ID_BYPASS);
    app.legacy = make(L"BUTTON", L"使用传统启动菜单", BS_AUTOCHECKBOX | WS_TABSTOP, 420, 372, 452, 22, ID_LEGACY);
    SendMessageW(app.legacy, BM_SETCHECK, BST_CHECKED, 0);
    app.local = make(L"BUTTON", L"启动后显示电脑自己的硬盘", BS_AUTOCHECKBOX | WS_TABSTOP, 420, 372, 452, 22, ID_LOCAL);   // instead of the one above
    SendMessageW(app.local, BM_SETCHECK, BST_CHECKED, 0);
    app.drivers = make(L"BUTTON", L"带上当前系统的驱动", BS_AUTOCHECKBOX | WS_TABSTOP, 12, 400, 860, 22, ID_DRIVERS);
    make(L"STATIC", L"启动菜单名称", 0, 12, 434, 100, 20, 0);
    app.boot_name = make(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, 112, 430, 400, 26, ID_BOOTNAME, WS_EX_CLIENTEDGE);
    SendMessageW(app.boot_name, EM_SETLIMITTEXT, 64, 0);
    make(L"STATIC", L"开机菜单里显示的名字，可以修改", 0, 520, 434, 352, 20, 0);
    app.check = make(L"BUTTON", L"演练检查", BS_PUSHBUTTON | WS_TABSTOP, 12, 464, 110, 32, ID_CHECK);
    app.code_label = make(L"STATIC", L"", SS_CENTERIMAGE, 132, 464, 380, 32, ID_CODE_LABEL);
    app.code = make(L"EDIT", L"", ES_UPPERCASE | WS_TABSTOP, 516, 467, 110, 26, ID_CODE, WS_EX_CLIENTEDGE);
    ImmAssociateContext(app.code, nullptr);   // no Chinese input method: it would swallow the letters
    app.execute = make(L"BUTTON", L"开始安装", BS_PUSHBUTTON | WS_TABSTOP, 636, 464, 110, 32, ID_EXECUTE);
    app.status = make(L"STATIC", L"", SS_ENDELLIPSIS, 12, 504, 860, 20, ID_STATUS);
    app.progress = make(PROGRESS_CLASSW, L"", PBS_SMOOTH, 12, 528, 860, 16, ID_PROGRESS);
    app.log = make(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, 12, 552, 860, 220, ID_LOG, WS_EX_CLIENTEDGE);
    SendMessageW(app.log, EM_SETLIMITTEXT, 4 * 1024 * 1024, 0);
}

LRESULT CALLBACK wnd_proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        app.wnd = wnd;
        create_controls();
        load_machine();
        if (app.initial_image.empty() && (!app.demo || app.env.winpe || !app.media.empty())) load_own_medium();
        else {
            const auto image = app.initial_image.empty() ? std::wstring(L"D:\\JY\\install.wim") : app.initial_image;
            SetWindowTextW(app.path, image.c_str());
            load_image(image);
            for (size_t r = 0; app.demo && r < app.target_rows.size(); ++r)   // real disks: the user picks the target
                if (app.parts[app.target_rows[r]].letter == L"T:")
                    ListView_SetItemState(app.targets, static_cast<int>(r), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }
        return 0;
    case WM_SIZE: {
        const int w = LOWORD(lp), h = HIWORD(lp);
        if (app.log) MoveWindow(app.log, S(12), S(552), std::max(S(200), w - S(24)), std::max(S(80), h - S(564)), TRUE);
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto* m = reinterpret_cast<MINMAXINFO*>(lp);
        m->ptMinTrackSize = {S(900), S(700)};
        return 0;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wp), code = HIWORD(wp);
        if (app.busy && id != ID_CODE) return 0;
        if (id == ID_BROWSE) {
            wchar_t file[MAX_PATH]{};
            OPENFILENAMEW ofn{};
            ofn.lStructSize = sizeof ofn;
            ofn.hwndOwner = wnd;
            ofn.lpstrFilter = L"Windows 安装镜像\0*.iso;*.wim;*.esd;*.swm\0";
            ofn.lpstrFile = file;
            ofn.nMaxFile = MAX_PATH;
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
            if (GetOpenFileNameW(&ofn)) { SetWindowTextW(app.path, file); load_image(file); }
        } else if (id == ID_REFRESH) {
            load_machine();
        } else if (id == ID_INDEX && code == CBN_SELCHANGE) {
            const auto item = static_cast<size_t>(SendMessageW(app.index, CB_GETCURSEL, 0, 0));
            if (item < app.image_payload.size()) { auto sys = make_system(); use_payload(*sys, app.image_payload[item]); }
            fill_targets();
            set_default_boot_name();
            invalidate(L"更换了系统版本");
        } else if (id == ID_CARVE && code == EN_CHANGE) {
            show_carve_info();
            invalidate(L"更改了新分区大小");
        } else if (id == ID_BOOTNAME && code == EN_CHANGE) {
            invalidate(L"更改了启动菜单名称");
        } else if ((id == ID_DUAL || id == ID_REPLACE || id == ID_PORTABLE) && code == BN_CLICKED) {
            auto sys = make_system();
            pick_staging(*sys);
            fill_targets();
            show_environment();
            invalidate(L"更换了安装方式");
        } else if (id == ID_BOOT && code == CBN_SELCHANGE) {
            invalidate(L"更换了引导分区");
        } else if (id == ID_DRIVERS && code == BN_CLICKED) {
            if (!app.iso_path.empty()) { auto sys = make_system(); pick_staging(*sys); }   // they need room as well
            fill_targets();
            invalidate(L"更改了安装选项");
        } else if ((id == ID_BYPASS || id == ID_LEGACY || id == ID_LOCAL) && code == BN_CLICKED) {
            invalidate(L"更改了安装选项");
        } else if (id == ID_CHECK) {
            start_rehearsal();
        } else if (id == ID_CODE && code == EN_CHANGE) {
            refresh_buttons();
        } else if (id == ID_EXECUTE) {
            start_execute();
        }
        return 0;
    }
    case WM_NOTIFY: {
        const auto* n = reinterpret_cast<NMHDR*>(lp);
        if (n->idFrom == ID_TARGETS && n->code == LVN_ITEMCHANGED) {
            const auto* lv = reinterpret_cast<NMLISTVIEW*>(lp);
            if ((lv->uChanged & LVIF_STATE) && ((lv->uNewState ^ lv->uOldState) & LVIS_SELECTED) && !app.busy) {
                if (portable_mode()) {
                    if (lv->uNewState & LVIS_SELECTED && lv->iItem >= 0 && lv->iItem < static_cast<int>(app.disk_rows.size())) {
                        app.chosen_disk = token(app.disks[app.disk_rows[lv->iItem]]);
                        invalidate(L"更换了移动硬盘");
                    }
                    return 0;
                }
                if (lv->uNewState & LVIS_SELECTED && lv->iItem >= 0 && lv->iItem < static_cast<int>(app.target_rows.size()))
                    app.chosen_target = app.target_rows[lv->iItem] == kCarveRow ? kCarveChoice : token(app.parts[app.target_rows[lv->iItem]]);
                if (lv->uNewState & LVIS_SELECTED) { fill_roles(); refresh_carve(); invalidate(L"更换了目标分区"); }
            }
        }
        return 0;
    }
    case WM_APP_DISKS:            // JYPE's tool is finished, there may be a new partition
        if (!app.busy) load_machine();
        SetForegroundWindow(wnd);
        return 0;
    case WM_APP_LINE: on_line(reinterpret_cast<std::wstring*>(lp)); return 0;
    case WM_APP_DONE: on_done(reinterpret_cast<Done*>(lp)); return 0;
    case WM_CLOSE:
        if (app.busy && MessageBoxW(wnd, L"安装正在进行，强行关闭可能导致目标分区处于部分写入状态。确定关闭吗？", L"正在安装",
                                    MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES)
            return 0;
        DestroyWindow(wnd);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

// Started by JYPE instead of its own WinNTSetup (see setup/make-iso.ps1), which would first have offered to
// partition an empty disk. The tool asks and does it; without empty disks it ends at once.
void offer_new_disks() {
    wchar_t tool[MAX_PATH]{};
    ExpandEnvironmentStringsW(L"%SystemDrive%\\Tools\\JYDisk\\jydisk.exe", tool, MAX_PATH);
    std::wstring line = L"\"" + std::wstring(tool) + L"\" /check";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(tool, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return;
    CloseHandle(pi.hThread);
    // Not before our window is there: when the tool's window closes, the one behind it gets the keyboard.
    std::thread([process = pi.hProcess, wnd = app.wnd] {
        WaitForSingleObject(process, INFINITE);
        CloseHandle(process);
        PostMessageW(wnd, WM_APP_DISKS, 0, 0);
    }).detach();
}

}  // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int show) {
    SetProcessDPIAware();
    // Without an ID of its own the taskbar shows the program file's icon (the large picture from 40 pixels up),
    // not the window's.
    SetCurrentProcessExplicitAppUserModelID(L"JY.SystemInstaller");
    SetErrorMode(SEM_FAILCRITICALERRORS);   // no "insert a disk" boxes while looking for the medium
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool check_disks = false;
    for (int i = 1; argv && i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--demo") app.demo = true;
        else if (arg == L"--pe") DemoSystem::winpe = true;
        else if (arg == L"--check-disks") check_disks = true;
        else if (arg == L"--media" && i + 1 < argc) app.media = with_backslash(argv[++i]);
        else app.initial_image = argv[i];
    }
    if (argv) LocalFree(argv);
#ifndef _WIN64
    if (!app.demo && hand_over_to_x64()) return 0;
#endif

    // Common Controls v6 (modern list view / buttons) without an embedded manifest: borrow the
    // v6 manifest resource that shell32.dll ships (ID 124) and keep it active on the UI thread.
    ACTCTXW actctx{};
    actctx.cbSize = sizeof actctx;
    actctx.dwFlags = ACTCTX_FLAG_RESOURCE_NAME_VALID | ACTCTX_FLAG_ASSEMBLY_DIRECTORY_VALID;
    wchar_t sysdir[MAX_PATH]{};
    GetSystemDirectoryW(sysdir, MAX_PATH);
    const std::wstring shell32 = std::wstring(sysdir) + L"\\shell32.dll";
    actctx.lpSource = shell32.c_str();
    actctx.lpAssemblyDirectory = sysdir;
    actctx.lpResourceName = MAKEINTRESOURCEW(124);
    HANDLE ctx = CreateActCtxW(&actctx);
    ULONG_PTR cookie = 0;
    if (ctx != INVALID_HANDLE_VALUE) ActivateActCtx(ctx, &cookie);

    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    HDC dc = GetDC(nullptr);
    app.dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(nullptr, dc);
    app.font = CreateFontW(-MulDiv(9, app.dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"JYInstallGui";
    // setup/jy-window.ico, may be missing. Two sizes: the taskbar takes the big one, the title bar the small one.
    const auto window_icon = [&](int width, int height) {
        return static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(2), IMAGE_ICON, GetSystemMetrics(width), GetSystemMetrics(height), LR_DEFAULTCOLOR));
    };
    wc.hIcon = window_icon(SM_CXICON, SM_CYICON);
    wc.hIconSm = window_icon(SM_CXSMICON, SM_CYSMICON);
    if (!wc.hIcon) wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);
    const auto title = std::wstring(L"JY System Installer") + (app.demo ? L"（演示模式）" : L"");
    // WinPE often runs at 1024x768: keep the log inside the screen.
    RECT screen{0, 0, 10000, 10000};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &screen, 0);
    const int height = std::min<int>(MulDiv(840, app.dpi, 96), screen.bottom - screen.top);
    const bool small = height < MulDiv(840, app.dpi, 96);
    HWND wnd = CreateWindowExW(0, wc.lpszClassName, title.c_str(), WS_OVERLAPPEDWINDOW,
                               small ? screen.left : CW_USEDEFAULT, small ? screen.top : CW_USEDEFAULT,
                               MulDiv(900, app.dpi, 96), height, nullptr, nullptr, instance, nullptr);
    ShowWindow(wnd, show);
    if (check_disks) offer_new_disks();
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(wnd, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
    }
    return 0;
}
