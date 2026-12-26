#include "pe_prepare.h"
#include <sstream>
#include <algorithm>
#include <stdexcept>
#include "iso_layout.h"
#include "text.h"

namespace jy {
namespace {

bool is_guid(const std::string& s) {
    if (s.size() != 38 || s.front() != '{' || s.back() != '}') return false;
    for (size_t i = 1; i < 37; ++i) {
        const bool dash = i == 9 || i == 14 || i == 19 || i == 24;
        if (dash ? s[i] != '-' : !isxdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    return true;
}

Partition find(System& s, const std::string& saved, const char* what) {
    Partition p;
    const auto m = resolve(s.inventory(), saved, p);
    if (m != Match::match || p.volume.empty()) throw std::runtime_error(std::string(what) + "：" + describe(m));
    return p;
}

}  // namespace

std::string write_ticket(const PeTicket& t) {
    return "JY-PE-TICKET 1\nloader = " + t.loader_id + "\ndevice = " + t.device_id + "\ncode = " + t.confirm_code + "\n";
}

PeTicket parse_ticket(const std::string& text) {
    std::istringstream in(text);
    std::string line;
    PeTicket t;
    std::getline(in, line);
    if (line != "JY-PE-TICKET 1") throw std::runtime_error("安装环境的凭据格式不对");
    while (std::getline(in, line)) {
        if (line.rfind("loader = ", 0) == 0) t.loader_id = line.substr(9);
        else if (line.rfind("device = ", 0) == 0) t.device_id = line.substr(9);
        else if (line.rfind("code = ", 0) == 0) t.confirm_code = line.substr(7);
        else throw std::runtime_error("安装环境的凭据含有未知内容");
    }
    if (!is_guid(t.loader_id) || !is_guid(t.device_id) || t.confirm_code.empty()) throw std::runtime_error("安装环境的凭据不完整");
    return t;
}

static std::wstring marker(const Partition& image, const std::string& task_id, PeProgress p) {
    return image.volume + L"JY\\tasks\\" + widen(task_id) + (p == PeProgress::finished ? L".done" : L".started");
}

PeProgress pe_progress(System& s, const Partition& image, const std::string& task_id) {
    for (const auto p : {PeProgress::finished, PeProgress::interrupted})
        if (s.file_exists(marker(image, task_id, p))) return p;
    return PeProgress::fresh;
}

void mark_pe_progress(System& s, const Partition& image, const std::string& task_id, PeProgress reached) {
    s.append_log(marker(image, task_id, reached), reached == PeProgress::finished ? "installed" : "formatting begins");
}

Result prepare_pe(const std::string& task_text, System& s, const PeRequest& q, const Reporter& report) {
    const auto task = parse_task(task_text);
    if (task.mode != "replace") return {Outcome::refused, "只有覆盖当前系统才需要安装环境"};
    if (q.confirm_code != task.confirm_code) return {Outcome::refused, "确认码与任务不一致"};
    if (!is_guid(q.loader_id) || !is_guid(q.device_id) || q.loader_id == q.device_id) return {Outcome::refused, "启动项标识无效"};

    // Same checks as the rehearsal, on the state of right now.
    Options o;
    o.prepare_pe = true;
    const auto checked = run_install(task, s, o, report);
    if (checked.outcome != Outcome::rehearsed) return checked;

    std::string step = "读取 ISO";
    std::wstring boot_root, work_root;
    bool entry_added = false;
    try {
        const auto env = s.environment();
        if (!env.elevated) throw std::runtime_error("需要管理员权限");
        const auto image = find(s, task.image_partition, "安装文件所在分区");
        const auto boot = find(s, task.boot_partition, "引导分区");
        const auto root = s.mount_root(image);        // letters: the WIM mount and bcdedit both need one
        const auto dir = root + L"JY\\pe\\";
        work_root = root;

        s.remove_drivers(root);                       // left from an earlier task
        if (task.copy_drivers) {                      // WinPE cannot ask the old Windows any more
            step = "导出驱动";
            report("准备 · 从当前系统导出驱动");
            int shown = -1;
            s.export_drivers(root + driver_folder(task), [&](int percent) {
                if (percent / 25 != shown) { shown = percent / 25; report("  导出进度 " + std::to_string(percent) + "%"); }
            });
            report("完成 · 从当前系统导出驱动（" + std::to_string(s.exported_drivers(root + driver_folder(task))) + " 个）");
            step = "读取 ISO";
        }
        report("准备 · 从 ISO 制作安装环境");
        {
            const OpenMedium medium(s, q.iso);
            const auto& iso = medium.root();
            const auto wim = iso + q.iso_prefix + L"sources\\boot.wim";
            auto sdi = iso + q.iso_prefix + L"boot\\boot.sdi";
            if (!s.file_exists(sdi)) sdi = iso + L"boot\\boot.sdi";
            if (!s.file_exists(wim) || !s.file_exists(sdi)) throw std::runtime_error("ISO 中没有 sources\\boot.wim 或 boot\\boot.sdi");
            const auto images = s.wim_images(wim);
            if (images.empty()) throw std::runtime_error("boot.wim 中没有可识别的镜像");
            // The image the disc itself starts. The other one on Media Creation Tool media is set up for
            // X:\$windows.~bt and refuses to start from X:\.
            const auto boot_index = s.wim_header(wim).boot_index;
            const auto bootable = std::find_if(images.begin(), images.end(), [&](const WimImage& i) { return i.index == boot_index; });
            const auto& environment = bootable == images.end() ? images[0] : *bootable;
            if (const auto why = architecture_problem(env, environment.architecture); !why.empty())
                throw std::runtime_error("ISO 的安装环境是 " + environment.architecture + "：" + why);
            const auto tool_dir = environment.architecture == "x64" ? q.tool_dir_x64 : q.tool_dir_x86;
            if (tool_dir.empty() || !s.file_exists(tool_dir + L"jy_install_pe.exe"))
                throw std::runtime_error("缺少 " + environment.architecture + " 版的 jy_install_pe.exe，请使用完整的工具包");

            step = "制作安装环境";
            PeImage pe;
            pe.source = wim;
            pe.index = environment.index;
            pe.directory = dir;
            pe.needs_dism = task.copy_drivers;
            pe.files.push_back({tool_dir + L"jy_install_pe.exe", L"JY\\jy_install_pe.exe"});
            for (const wchar_t* dll : {L"libstdc++-6.dll", L"libgcc_s_seh-1.dll", L"libgcc_s_dw2-1.dll", L"libwinpthread-1.dll"})
                if (s.file_exists(tool_dir + dll)) pe.files.push_back({tool_dir + dll, std::wstring(L"JY\\") + dll});
            // WinPE from non-Chinese media has no Chinese font. Every Windows 10 and 11 has this one.
            const auto cjk_font = env.windows_volume + L"Windows\\Fonts\\msyh.ttc";
            if (s.file_exists(cjk_font)) pe.files.push_back({cjk_font, L"JY\\msyh.ttc"});
            else report("提示 · 当前系统没有微软雅黑字体。如果 ISO 不是中文版，重启后的安装窗口可能无法显示中文");
            pe.texts.push_back({L"JY\\task.jytask", task_text});
            pe.texts.push_back({L"JY\\ticket.txt", write_ticket({q.loader_id, q.device_id, q.confirm_code})});
            // ASCII only: cmd.exe reads it in the OEM code page.
            pe.texts.push_back({L"JY\\start.cmd",
                                "@echo off\r\nwpeinit\r\n"
                                // JYPE keeps drivers for RAID and VMD disks here and normally loads them itself.
                                "if exist %SYSTEMDRIVE%\\Drivers\\storage for /r %SYSTEMDRIVE%\\Drivers\\storage %%i in (*.inf) do drvload \"%%i\"\r\n"
                                "set JY_INSTALL_ALLOW_WRITE=1\r\n"
                                "start /wait \"\" \"%~dp0jy_install_pe.exe\"\r\n"});
            // Custom images (e.g. Win10XPE) start their own shell. Always start winpeshl, and through it only us.
            pe.texts.push_back({L"Windows\\System32\\winpeshl.ini",
                                "[LaunchApps]\r\n%SYSTEMROOT%\\System32\\cmd.exe, /c %SYSTEMDRIVE%\\JY\\start.cmd\r\n"});
            RegistryValue shell;
            shell.subkey = L"Setup";
            shell.name = L"CmdLine";
            shell.type = RegistryValue::Type::sz;
            shell.strings = {L"winpeshl.exe"};
            pe.system_values = {shell};
            int shown = -1;
            s.build_pe(pe, [&](int percent) {
                if (percent / 10 != shown) { shown = percent / 10; report("  制作进度 " + std::to_string(percent) + "%"); }
            });
            s.copy_file(sdi, dir + L"boot.sdi", [](int) {});
        }
        report("完成 · 安装环境已放到 " + narrow(dir));

        step = "添加一次性启动项";
        boot_root = s.mount_root(boot);
        entry_added = true;                           // from here on a partial entry must be cleaned up
        s.create_pe_entry(boot_root, task.firmware, root, q.loader_id, q.device_id);
        s.arm_pe_entry(boot_root, task.firmware, q.loader_id);
        report("完成 · 下次启动进入安装环境，只生效一次。原来的系统和文件到现在为止没有改动");
        return {Outcome::prepared, {}};
    } catch (const std::exception& e) {
        report("停止 · " + step + "：" + e.what());
        if (entry_added) {
            try { s.remove_pe_entry(boot_root, task.firmware, q.loader_id, q.device_id); report("已撤销启动项。"); }
            catch (const std::exception& e2) { report(std::string("警告 · 启动项没有撤销干净：") + e2.what()); }
        }
        if (!work_root.empty()) {
            try { s.remove_work_files(work_root, false); } catch (const std::exception&) {}   // only space, not worth a message
            try { s.remove_drivers(work_root); } catch (const std::exception&) {}
        }
        report("原来的系统和文件没有改动。");
        return {Outcome::refused, step + "：" + e.what()};
    }
}

void cancel_pe(const std::string& task_text, System& s, const PeRequest& q) {
    const auto task = parse_task(task_text);
    s.remove_pe_entry(s.mount_root(find(s, task.boot_partition, "引导分区")), task.firmware, q.loader_id, q.device_id);
    const auto root = s.mount_root(find(s, task.image_partition, "安装文件所在分区"));
    s.remove_work_files(root, false);
    s.remove_drivers(root);
}

}  // namespace jy
