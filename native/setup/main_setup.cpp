// setup.exe: takes the place of Microsoft's setup.exe in the root of an install disc, and is the stand-alone
// edition as well. It carries the 64-bit and the 32-bit programs (pack_format.h), copies them to a folder that
// only administrators can change, runs the window that fits this Windows and removes the folder afterwards.
// It does not install anything itself.
//
//   setup.exe                     asks for administrator rights, then opens the installer. The disc setup.exe
//                                 is on is passed along, so that its image is used without asking.
//   setup.exe --demo              fictional disks, nothing is touched, no administrator rights
//   setup.exe --extract <folder>  only unpacks the programs, for make-iso.ps1. No windows.
//   Anything else is handed to jy_install_gui.exe.
//
// 32-bit and without extra DLLs, so that the one file starts on every Windows 10 and 11 and on WinPE with
// 32-bit support. A 64-bit WinPE without that needs the unpacked 64-bit program.
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>
#include "../install/text.h"
#include "pack_format.h"

using namespace jy;

namespace {

constexpr const wchar_t* kTitle = L"JY System Installer";

int stop(const std::wstring& text, UINT icon = MB_ICONERROR) {
    MessageBoxW(nullptr, text.c_str(), kTitle, icon);
    return 1;
}

std::wstring self_path() {
    std::vector<wchar_t> buf(32768);
    GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    return buf.data();
}

bool elevated() {
    HANDLE token{};
    TOKEN_ELEVATION e{};
    DWORD size{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    const bool ok = GetTokenInformation(token, TokenElevation, &e, sizeof e, &size) && e.TokenIsElevated;
    CloseHandle(token);
    return ok;
}

USHORT native_machine() {
    using Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
    const auto ask = reinterpret_cast<Fn>(reinterpret_cast<void (*)()>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2")));
    USHORT process{}, machine{};
    if (ask && ask(GetCurrentProcess(), &process, &machine)) return machine;
    BOOL emulated = FALSE;
    return IsWow64Process(GetCurrentProcess(), &emulated) && emulated ? IMAGE_FILE_MACHINE_AMD64 : IMAGE_FILE_MACHINE_I386;
}

std::vector<PackedFile> own_files() {
    std::ifstream in(self_path().c_str(), std::ios::binary);
    if (!in) throw std::runtime_error("读不到程序文件");
    return read_pack({std::istreambuf_iterator<char>(in), {}});
}

// `folder` without '\\' at the end. Its subfolders ("x86") are created as needed.
void unpack(const std::vector<PackedFile>& files, const std::wstring& folder) {
    for (const auto& f : files) {
        const auto path = folder + L"\\" + widen(f.name);
        for (auto slash = path.find(L'\\', folder.size() + 1); slash != std::wstring::npos; slash = path.find(L'\\', slash + 1))
            CreateDirectoryW(path.substr(0, slash).c_str(), nullptr);
        std::ofstream out(path.c_str(), std::ios::binary | std::ios::trunc);
        out.write(f.data.data(), static_cast<std::streamsize>(f.data.size()));
        out.close();
        if (!out) throw std::runtime_error("无法写入 " + narrow(path));
    }
}

void remove_unpacked(const std::vector<PackedFile>& files, const std::wstring& folder) {
    for (const auto& f : files) DeleteFileW((folder + L"\\" + widen(f.name)).c_str());
    RemoveDirectoryW((folder + L"\\x86").c_str());
    RemoveDirectoryW(folder.c_str());
}

// With administrator rights the programs must not lie where any other program of the user could swap them.
std::wstring make_folder(bool admin) {
    GUID g{};
    wchar_t name[40]{}, base[MAX_PATH]{};
    if (FAILED(CoCreateGuid(&g)) || !StringFromGUID2(g, name, 40)) throw std::runtime_error("无法生成临时文件夹名");
    std::wstring folder;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, FALSE};
    if (admin) {
        if (!GetWindowsDirectoryW(base, MAX_PATH)) throw std::runtime_error("找不到 Windows 文件夹");
        folder = std::wstring(base) + L"\\Temp";
        CreateDirectoryW(folder.c_str(), nullptr);
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, nullptr))
            throw std::runtime_error("无法设置临时文件夹的权限");
    } else {
        if (!GetTempPathW(MAX_PATH, base)) throw std::runtime_error("找不到临时文件夹");
        folder = base;
        if (folder.back() == L'\\') folder.pop_back();
    }
    folder += L"\\JY-" + std::wstring(name + 1, 8);
    const bool made = CreateDirectoryW(folder.c_str(), sa.lpSecurityDescriptor ? &sa : nullptr);   // fails when it exists
    if (sa.lpSecurityDescriptor) LocalFree(sa.lpSecurityDescriptor);
    if (!made) throw std::runtime_error("无法创建临时文件夹 " + narrow(folder));
    return folder;
}

int run(const std::wstring& arguments, const std::vector<std::wstring>& argv) {
    const auto self = self_path();
    if (argv.size() == 3 && argv[1] == L"--extract") {
        try {
            auto folder = argv[2];
            while (!folder.empty() && (folder.back() == L'\\' || folder.back() == L'/')) folder.pop_back();
            CreateDirectoryW(folder.c_str(), nullptr);
            unpack(own_files(), folder);
            return 0;
        } catch (const std::exception&) { return 2; }
    }
    bool demo = false;
    for (const auto& a : argv) demo = demo || a == L"--demo";
    const bool admin = elevated();
    if (!demo && !admin) {
        SHELLEXECUTEINFOW start{};
        start.cbSize = sizeof start;
        start.lpVerb = L"runas";
        start.lpFile = self.c_str();
        start.lpParameters = arguments.c_str();
        start.nShow = SW_SHOWNORMAL;
        if (ShellExecuteExW(&start)) return 0;
        return GetLastError() == ERROR_CANCELLED ? stop(L"安装系统需要管理员权限。请重新打开，并在弹出的窗口里选「是」。", MB_ICONINFORMATION)
                                                 : stop(L"没能以管理员身份打开，请右键选择「以管理员身份运行」。");
    }
    const auto machine = native_machine();
    if (machine != IMAGE_FILE_MACHINE_AMD64 && machine != IMAGE_FILE_MACHINE_I386) return stop(L"不支持这台电脑的处理器（ARM）。");
    try {
        const auto files = own_files();
        const auto folder = make_folder(admin);
        struct Remove { const std::vector<PackedFile>& f; const std::wstring& d; ~Remove() { remove_unpacked(f, d); } } remove{files, folder};
        unpack(files, folder);
        const auto exe = folder + (machine == IMAGE_FILE_MACHINE_AMD64 ? L"\\jy_install_gui.exe" : L"\\x86\\jy_install_gui.exe");
        // No backslash at the end: \" would be read as a quotation mark.
        std::wstring command = L"\"" + exe + L"\" --media \"" + self.substr(0, self.find_last_of(L'\\')) + L"\"" + (arguments.empty() ? L"" : L" " + arguments);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        // Not started from the disc's folder: a current folder there would keep the disc from being ejected.
        if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, folder.c_str(), &si, &pi))
            return stop(L"安装程序没能打开（Windows 错误 " + std::to_wstring(GetLastError()) + L"），可能被杀毒软件拦截了。");
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        return static_cast<int>(code);
    } catch (const std::exception& e) {
        return stop(L"无法打开安装程序：" + widen(e.what()));
    }
}

}  // namespace

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    int argc = 0;
    std::vector<std::wstring> args;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        args.assign(argv, argv + argc);
        LocalFree(argv);
    }
    return run(PathGetArgsW(GetCommandLineW()), args);
}
