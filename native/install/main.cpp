// jy_install: executes a verified JY-PE-TASK 1 file.
//
//   jy_install --sample                              print a task file template
//   jy_install --check TASK                          read-only rehearsal (queries real devices)
//   jy_install --execute TASK --confirm CODE         format + apply + boot (destructive)
//
// --execute additionally requires the environment variable
// JY_INSTALL_ALLOW_WRITE=1. During development this interlock is set only
// inside the disposable test VM, never on the physical host.
#include <windows.h>
#include <shellapi.h>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>
#include "engine.h"
#include "portable.h"
#include "split_image.h"
#include "task.h"
#include "text.h"
#include "win_system.h"

namespace {

void print(const std::string& utf8) {
    std::fwrite(utf8.data(), 1, utf8.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

const char* kSample =
    "JY-PE-TASK 1\n"
    "; 本文件交给 jy_install 执行。模拟报告（JSON）不能代替它。\n"
    "[task]\n"
    "id = zfy-sample-01\n"
    "mode = dual                 ; replace（覆盖当前系统，仅 WinPE）| dual（保留原系统）| portable（装到移动硬盘）\n"
    "firmware = uefi             ; uefi | bios\n"
    "confirm_code = 7F3A9C21     ; 执行时需在命令行重复输入\n"
    "bypass_win11_checks = no    ; yes：向新系统写入跳过 Win11 硬件限制的设置\n"
    "boot_menu = legacy          ; legacy：开机即显示文字菜单（默认）| standard：Windows 图形菜单\n"
    "copy_drivers = no           ; yes：把当前系统的第三方驱动装进新系统（位数必须相同）\n"
    "[image]\n"
    "partition = JY1/GPT/{磁盘GUID}/{分区GUID}/偏移/长度   ; 用 jy_partition_check --capture 获取\n"
    "path = \\JY\\install.wim\n"
    "index = 1\n"
    "architecture = x64\n"
    "size = 8395581407\n"
    "sha256 = 0000000000000000000000000000000000000000000000000000000000000000\n"
    "[target]\n"
    "partition = JY1/GPT/...     ; 将被格式化。portable 改写 disk = JYD1/...（用 jy_install --disks 获取），整块硬盘会被清空\n"
    "label = ZFY OS\n"
    "required_bytes = 40802189312\n"
    "[boot]                      ; portable 不写 [boot] 和 [keep]\n"
    "partition = JY1/GPT/...     ; EFI 系统分区或活动系统分区\n"
    "[keep]\n"
    "partition = JY1/GPT/...     ; 仅 dual：要保留的现有 Windows\n";

std::string read_task(const std::wstring& path) {
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in) throw std::runtime_error("无法打开任务文件 " + jy::narrow(path));
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.size() > 64 * 1024) throw std::runtime_error("任务文件过大");
    return text;
}

int usage() {
    print("用法：\n"
          "  jy_install --sample\n"
          "  jy_install --hash 载荷文件             （只读：大小、WIM 头、SHA-256）\n"
          "  jy_install --disks                     （只读：列出可以整块清空的 USB 硬盘）\n"
          "  jy_install --check 任务文件\n"
          "  jy_install --execute 任务文件 --confirm 确认码   （另需环境变量 JY_INSTALL_ALLOW_WRITE=1）\n"
          "退出码：0 演练通过/安装完成，2 检查未通过且未写入，3 写入过程失败，1 用法或内部错误");
    return 1;
}

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;
    std::vector<std::wstring> args(argv + 1, argv + argc);
    LocalFree(argv);
    try {
        if (args.size() == 1 && args[0] == L"--sample") { print(kSample); return 0; }
        if (args.size() == 1 && args[0] == L"--disks") {
            auto system = jy::make_windows_system();
            const auto parts = system->inventory();
            int shown = 0;
            for (const auto& d : system->disks()) {
                if (!d.usb) continue;
                ++shown;
                const auto why = jy::portable_disk_problem(d, parts, {system->environment().windows_volume, system->boot_volume()}, 1);
                print(jy::disk_name(d) + (d.removable ? "，U 盘" : "") + "：" + (why.empty() ? jy::disk_contents(jy::partitions_of(d, parts)) : why));
                print("disk = " + jy::token(d));
            }
            if (!shown) print("没有找到 USB 硬盘");
            return shown ? 0 : 2;
        }
        if (args.size() == 2 && args[0] == L"--hash") {
            // Read-only: size, WIM header and SHA-256 of a staged payload, for building a task file.
            auto system = jy::make_windows_system();
            // A split image adds one line per further part, in the form the task file wants.
            const auto header = system->wim_header(args[1]);
            const auto files = header.valid ? jy::image_files(*system, args[1]) : std::vector<std::wstring>{args[1]};
            for (size_t i = 0; i < files.size(); ++i) {
                const auto size = std::to_string(system->file_size(files[i])), digest = system->sha256(files[i], [](int) {});
                print(i ? "part" + std::to_string(i + 1) + " = " + size + " " + digest : "size = " + size + "\nsha256 = " + digest);
            }
            print("wim_valid = " + std::string(header.valid ? "1" : "0"));
            print("wim_images = " + std::to_string(header.image_count));
            return header.valid ? 0 : 2;
        }
        jy::Options options;
        if (args.size() == 2 && args[0] == L"--check") {
            options.execute = false;
        } else if (args.size() == 4 && args[0] == L"--execute" && args[2] == L"--confirm") {
            wchar_t flag[8]{};
            const DWORD n = GetEnvironmentVariableW(L"JY_INSTALL_ALLOW_WRITE", flag, 8);
            if (n != 1 || flag[0] != L'1') {
                print("拒绝执行：未设置 JY_INSTALL_ALLOW_WRITE=1。开发阶段只允许在隔离虚拟机内设置该变量。");
                return 2;
            }
            options.execute = true;
            options.confirm_code = jy::narrow(args[3]);
            for (auto& ch : options.confirm_code) ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
        } else {
            return usage();
        }
        options.task_path = args[1];
        const auto task = jy::parse_task(read_task(args[1]));
        auto system = jy::make_windows_system();
        const auto result = jy::run_install(task, *system, options, print);
        return jy::exit_code(result.outcome);
    } catch (const std::exception& error) {
        print(std::string("错误：") + error.what());
        return 1;
    }
}
