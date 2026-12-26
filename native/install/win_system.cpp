// Real Windows / WinPE implementation of jy::System.
//
// SAFETY: this file contains the only code in the project that can format a
// volume, apply an image or change boot configuration (wipe.cpp deletes files,
// partition_space.cpp changes partitions, portable_disk.cpp clears a USB disk). It must only run inside an isolated
// virtual machine with disposable virtual disks until the whole flow has been
// accepted there. See AGENTS.md.
#include "win_system.h"
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <objbase.h>
#include <bcrypt.h>
#include <initguid.h>
#include <virtdisk.h>
#include <oleauto.h>
#include <wbemidl.h>
#include <intrin.h>
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include "engine.h"
#include "partition_space.h"
#include "portable_disk.h"
#include "text.h"
#include "wipe.h"

namespace jy {
namespace {

std::string lower(std::string s) {   // ASCII only: used on bcdedit field values
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

[[noreturn]] void fail(const std::string& operation, DWORD code = GetLastError()) {
    throw std::runtime_error(operation + " 失败（Windows 错误 " + std::to_string(code) + "）");
}

struct CloseHandleDeleter { void operator()(void* h) const { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); } };
using Handle = std::unique_ptr<void, CloseHandleDeleter>;

Handle open_query(const std::wstring& path) {
    // Zero access: only query controls are sent through this handle.
    auto h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    return Handle(h == INVALID_HANDLE_VALUE ? nullptr : h);
}

std::string guid_text(const GUID& guid) {
    wchar_t text[40]{};
    if (IsEqualGUID(guid, GUID{}) || !StringFromGUID2(guid, text, 40)) return {};
    return narrow(text);
}

std::wstring system_dir() {
    wchar_t buf[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) fail("读取系统目录");
    return std::wstring(buf) + L"\\";
}

void inspect_disk(HANDLE disk, std::vector<Partition>& out) {
    STORAGE_DEVICE_NUMBER device{};
    DWORD bytes{};
    if (!DeviceIoControl(disk, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &device, sizeof device, &bytes, nullptr))
        fail("读取磁盘编号");
    STORAGE_PROPERTY_QUERY query{StorageDeviceProperty, PropertyStandardQuery, {}};
    alignas(STORAGE_DEVICE_DESCRIPTOR) BYTE about[1024]{};
    const bool usb = DeviceIoControl(disk, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof query, about, sizeof about, &bytes, nullptr) &&
                     reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(about)->BusType == BusTypeUsb;
    std::vector<BYTE> buf(4096);
    while (!DeviceIoControl(disk, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, nullptr, 0, buf.data(),
                            static_cast<DWORD>(buf.size()), &bytes, nullptr)) {
        const auto err = GetLastError();
        if (err == ERROR_NOT_READY || err == ERROR_NO_MEDIA_IN_DRIVE) return;
        if (err != ERROR_INSUFFICIENT_BUFFER && err != ERROR_MORE_DATA) fail("读取分区表", err);
        if (buf.size() >= 16 * 1024 * 1024) throw std::runtime_error("分区表异常庞大");
        buf.resize(buf.size() * 2);
    }
    const auto header = offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry);
    const auto* layout = reinterpret_cast<const DRIVE_LAYOUT_INFORMATION_EX*>(buf.data());
    if (bytes < header || layout->PartitionCount > (bytes - header) / sizeof(PARTITION_INFORMATION_EX))
        throw std::runtime_error("分区表不完整");
    for (DWORD i = 0; i < layout->PartitionCount; ++i) {
        const auto& p = layout->PartitionEntry[i];
        if (!p.PartitionNumber || p.PartitionLength.QuadPart <= 0 || p.StartingOffset.QuadPart < 0) continue;
        Partition part;
        if (layout->PartitionStyle == PARTITION_STYLE_GPT && p.PartitionStyle == PARTITION_STYLE_GPT) {
            const auto d = guid_text(layout->Gpt.DiskId), g = guid_text(p.Gpt.PartitionId);
            if (d.empty() || g.empty()) continue;
            part.id = "JY1/GPT/" + d + "/" + g;
            part.style = "GPT";
            part.gpt_type = guid_text(p.Gpt.PartitionType);
        } else if (layout->PartitionStyle == PARTITION_STYLE_MBR && p.PartitionStyle == PARTITION_STYLE_MBR) {
            if (!layout->Mbr.Signature || !p.Mbr.PartitionType || IsContainerPartition(p.Mbr.PartitionType)) continue;
            part.id = "JY1/MBR/" + std::to_string(layout->Mbr.Signature) + "/" + std::to_string(p.StartingOffset.QuadPart);
            part.style = "MBR";
            part.mbr_type = p.Mbr.PartitionType;
            part.mbr_active = p.Mbr.BootIndicator != FALSE;
        } else continue;
        part.offset = p.StartingOffset.QuadPart;
        part.length = p.PartitionLength.QuadPart;
        part.disk = device.DeviceNumber;
        part.number = p.PartitionNumber;
        part.usb = usb;
        out.push_back(part);
    }
}

void for_each_disk(const std::function<void(HANDLE)>& visit) {
    const GUID disk_class{0x53f56307, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};
    HDEVINFO devices = SetupDiGetClassDevsW(&disk_class, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devices == INVALID_HANDLE_VALUE) fail("枚举磁盘");
    struct Guard { HDEVINFO h; ~Guard() { SetupDiDestroyDeviceInfoList(h); } } guard{devices};
    for (DWORD i = 0;; ++i) {
        SP_DEVICE_INTERFACE_DATA iface{};
        iface.cbSize = sizeof iface;
        if (!SetupDiEnumDeviceInterfaces(devices, nullptr, &disk_class, i, &iface)) {
            if (GetLastError() == ERROR_NO_MORE_ITEMS) break;
            fail("读取磁盘接口");
        }
        DWORD size{};
        SetupDiGetDeviceInterfaceDetailW(devices, &iface, nullptr, 0, &size, nullptr);
        if (size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) fail("读取磁盘接口大小");
        std::vector<BYTE> buf(size);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        detail->cbSize = sizeof *detail;
        if (!SetupDiGetDeviceInterfaceDetailW(devices, &iface, detail, size, nullptr, nullptr)) fail("读取磁盘路径");
        auto disk = open_query(detail->DevicePath);
        if (!disk) fail("打开磁盘查询句柄");
        visit(disk.get());
    }
}

std::vector<Partition> disk_partitions() {
    std::vector<Partition> parts;
    for_each_disk([&](HANDLE disk) { inspect_disk(disk, parts); });
    return parts;
}

// Attach \\?\Volume{...}\ names and file system names to single-extent partitions.
void attach_volumes(std::vector<Partition>& parts) {
    wchar_t name[MAX_PATH]{};
    HANDLE find = FindFirstVolumeW(name, MAX_PATH);
    if (find == INVALID_HANDLE_VALUE) fail("枚举卷");
    do {
        std::wstring volume = name;                       // ends with '\'
        if (volume.size() < 2 || volume.back() != L'\\') continue;
        auto h = open_query(volume.substr(0, volume.size() - 1));
        if (!h) continue;
        VOLUME_DISK_EXTENTS ext{};
        DWORD bytes{};
        if (!DeviceIoControl(h.get(), IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, &ext, sizeof ext, &bytes, nullptr))
            continue;                                     // spanned volumes are never accepted as a role
        if (ext.NumberOfDiskExtents != 1) continue;
        const auto& e = ext.Extents[0];
        for (auto& p : parts) {
            if (p.disk != e.DiskNumber || p.offset != e.StartingOffset.QuadPart || p.length != e.ExtentLength.QuadPart) continue;
            p.volume = volume;
            wchar_t fs[MAX_PATH + 1]{}, label[MAX_PATH + 1]{};
            if (GetVolumeInformationW(volume.c_str(), label, MAX_PATH + 1, nullptr, nullptr, nullptr, fs, MAX_PATH + 1)) {
                p.filesystem = narrow(fs);
                p.label = label;
            }
            std::vector<wchar_t> names(1024);
            DWORD needed{};
            if (GetVolumePathNamesForVolumeNameW(volume.c_str(), names.data(), static_cast<DWORD>(names.size()), &needed)) {
                for (const wchar_t* n = names.data(); *n; n += wcslen(n) + 1) {
                    if (wcslen(n) == 3 && n[1] == L':') { p.letter = std::wstring(n, 2); break; }
                }
            }
        }
    } while (FindNextVolumeW(find, name, MAX_PATH));
    FindVolumeClose(find);
}

// Reads the partition's first sector from the physical disk (read-only, needs administrator).
// Below the BitLocker driver an encrypted partition always starts with "-FVE-FS-" (BitLocker To Go
// on FAT: "MSWIN4.1" plus the BitLocker GUID at 424), whether it is unlocked or suspended.
// Works in WinPE too, where the WMI provider may be missing.
enum class Header { unreadable, plain, bitlocker };
Header read_header(const Partition& p) {
    const auto path = L"\\\\.\\PhysicalDrive" + std::to_wstring(p.disk);
    const HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return Header::unreadable;
    Handle disk(raw);
    LARGE_INTEGER at{};
    at.QuadPart = p.offset;
    BYTE sector[4096]{};   // a multiple of every common sector size
    DWORD got{};
    if (!SetFilePointerEx(disk.get(), at, nullptr, FILE_BEGIN) ||
        !ReadFile(disk.get(), sector, sizeof sector, &got, nullptr) || got != sizeof sector) return Header::unreadable;
    static const BYTE to_go[16] = {0x3B, 0xD6, 0x67, 0x49, 0x29, 0x2E, 0xD8, 0x4A, 0x83, 0x99, 0xF6, 0xA3, 0x39, 0xE3, 0xD0, 0x01};
    const bool fve = std::memcmp(sector + 3, "-FVE-FS-", 8) == 0 || std::memcmp(sector + 424, to_go, 16) == 0;
    return fve ? Header::bitlocker : Header::plain;
}

// State of a volume that is known to be encrypted. ProtectionStatus: 0 off, 1 on, 2 locked.
// It is also 0 while encryption is still running, and protection then turns on by itself at the end,
// so "off" only counts as suspended when fully encrypted (1) or being decrypted (3, 5).
// Anything unavailable is reported as the stricter `active`.
Encryption bitlocker_state(const std::wstring& volume) {
    struct Com {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ~Com() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } com;
    struct Release { void operator()(IUnknown* p) const { if (p) p->Release(); } };
    struct Bstr { BSTR s; explicit Bstr(const wchar_t* t) : s(SysAllocString(t)) {} ~Bstr() { SysFreeString(s); } };
    IWbemLocator* locator_raw{};
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator, reinterpret_cast<void**>(&locator_raw)))) return Encryption::active;
    std::unique_ptr<IWbemLocator, Release> locator(locator_raw);
    const Bstr ns(L"ROOT\\CIMV2\\Security\\MicrosoftVolumeEncryption"), wql(L"WQL"),
        query(L"SELECT DeviceID, ProtectionStatus, ConversionStatus FROM Win32_EncryptableVolume");
    IWbemServices* services_raw{};
    if (FAILED(locator->ConnectServer(ns.s, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &services_raw))) return Encryption::active;
    std::unique_ptr<IWbemServices, Release> services(services_raw);
    auto secure = [](IUnknown* p) {   // this namespace only answers encrypted connections
        return CoSetProxyBlanket(p, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_PKT_PRIVACY,
                                 RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    };
    if (FAILED(secure(services.get()))) return Encryption::active;
    IEnumWbemClassObject* rows_raw{};
    if (FAILED(services->ExecQuery(wql.s, query.s, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &rows_raw))) return Encryption::active;
    std::unique_ptr<IEnumWbemClassObject, Release> rows(rows_raw);
    if (FAILED(secure(rows.get()))) return Encryption::active;
    for (;;) {
        IWbemClassObject* row_raw{};
        ULONG n{};
        if (rows->Next(15000, 1, &row_raw, &n) != WBEM_S_NO_ERROR || n == 0) return Encryption::active;
        std::unique_ptr<IWbemClassObject, Release> row(row_raw);
        auto number = [&](const wchar_t* name) {
            VARIANT v;
            VariantInit(&v);
            const long n = SUCCEEDED(row->Get(name, 0, &v, nullptr, nullptr)) && v.vt == VT_I4 ? v.lVal : -1;
            VariantClear(&v);
            return n;
        };
        VARIANT id;
        VariantInit(&id);
        const bool mine = SUCCEEDED(row->Get(L"DeviceID", 0, &id, nullptr, nullptr)) && id.vt == VT_BSTR &&
                          _wcsicmp(id.bstrVal, volume.c_str()) == 0;
        VariantClear(&id);
        if (!mine) continue;
        const long protection = number(L"ProtectionStatus"), conversion = number(L"ConversionStatus");
        if (protection == 2) return Encryption::locked;
        if (protection == 0 && (conversion == 1 || conversion == 3 || conversion == 5)) return Encryption::suspended;
        return Encryption::active;
    }
}

void make_parent_dirs(const std::wstring& path) {
    size_t start = 0;
    if (path.rfind(L"\\\\?\\Volume{", 0) == 0) start = path.find(L"}\\") + 2;
    else if (path.size() > 3 && path[1] == L':' && path[2] == L'\\') start = 3;
    else throw std::runtime_error("不支持的路径：" + narrow(path));
    for (auto pos = path.find(L'\\', start); pos != std::wstring::npos; pos = path.find(L'\\', pos + 1)) {
        const auto dir = path.substr(0, pos);
        if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            fail("创建目录 " + narrow(dir));
    }
}

struct ProcessResult { DWORD exit_code; std::string output; };

// Runs a System32 tool by absolute path. stdin is NUL so any prompt fails instead of hanging.
ProcessResult run_tool(const std::wstring& exe, const std::wstring& args, DWORD timeout_ms, const std::function<void()>& tick = {}) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE read_pipe{}, write_pipe{};
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) fail("创建管道");
    Handle read_end(read_pipe), write_end(write_pipe);
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
    Handle null_in(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr));
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = null_in.get();
    si.hStdOutput = write_pipe;
    si.hStdError = write_pipe;
    PROCESS_INFORMATION pi{};
    std::wstring command = L"\"" + exe + L"\" " + args;
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        fail("启动 " + narrow(exe));
    Handle process(pi.hProcess), thread(pi.hThread);
    write_end.reset();
    std::string raw;
    char chunk[4096];
    const auto deadline = GetTickCount64() + timeout_ms;
    auto drain = [&] {
        DWORD available{}, got{};
        while (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr) && available &&
               ReadFile(read_pipe, chunk, sizeof chunk, &got, nullptr) && got)
            raw.append(chunk, got);
    };
    // Poll instead of blocking on ReadFile so a silent, hanging tool still hits the timeout.
    while (WaitForSingleObject(pi.hProcess, 100) == WAIT_TIMEOUT) {
        drain();
        if (tick) tick();
        if (GetTickCount64() > deadline) {
            TerminateProcess(pi.hProcess, 1);
            throw std::runtime_error(narrow(exe) + " 超时");
        }
    }
    drain();
    DWORD code{};
    GetExitCodeProcess(pi.hProcess, &code);
    // Console tools write in the OEM code page.
    std::wstring wide;
    if (!raw.empty()) {
        const int n = MultiByteToWideChar(CP_OEMCP, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
        wide.resize(static_cast<size_t>(n));
        MultiByteToWideChar(CP_OEMCP, 0, raw.data(), static_cast<int>(raw.size()), wide.data(), n);
    }
    return {code, narrow(wide)};
}

// --- driver packages ---
// Calls visit(path, size) for every file below `folder` (ends with '\'). Never follows links.
void each_file(const std::wstring& folder, const std::function<void(const std::wstring&, unsigned long long)>& visit) {
    WIN32_FIND_DATAW d{};
    HANDLE h = FindFirstFileW((folder + L"*").c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) fail("读取 " + narrow(folder));
    struct Close { HANDLE h; ~Close() { FindClose(h); } } close{h};
    do {
        const std::wstring name = d.cFileName;
        if (name == L"." || name == L".." || (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) each_file(folder + name + L"\\", visit);
        else visit(folder + name, (static_cast<unsigned long long>(d.nFileSizeHigh) << 32) | d.nFileSizeLow);
    } while (FindNextFileW(h, &d));
    if (GetLastError() != ERROR_NO_MORE_FILES) fail("读取 " + narrow(folder));
}

bool ends_with(const std::wstring& s, const wchar_t* tail) {
    const size_t n = wcslen(tail);
    return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, tail) == 0;
}

// Names matching `pattern`: only files, or only folders.
std::vector<std::wstring> names_like(const std::wstring& pattern, bool files) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW d{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        const std::wstring name = d.cFileName;
        if (name != L"." && name != L".." && files == !(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(name);
    } while (FindNextFileW(h, &d));
    FindClose(h);
    return out;
}

// Windows publishes every package that is not its own as oem<number>.inf.
unsigned published_drivers(const std::wstring& windows_dir) {
    return static_cast<unsigned>(names_like(windows_dir + L"\\INF\\oem*.inf", true).size());
}

// The driver store folders ("...\FileRepository\x.inf_amd64_...\") of those packages in the running Windows.
std::vector<std::wstring> driver_store_folders() {
    wchar_t windows[MAX_PATH]{};
    const UINT n = GetWindowsDirectoryW(windows, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) fail("读取 Windows 目录");
    // Documented since Vista, but missing from MinGW's headers.
    using LocationFn = BOOL(WINAPI*)(PCWSTR, PVOID, PCWSTR, PWSTR, DWORD, PDWORD);
    const auto location = reinterpret_cast<LocationFn>(reinterpret_cast<void (*)()>(
        GetProcAddress(GetModuleHandleW(L"setupapi.dll"), "SetupGetInfDriverStoreLocationW")));
    if (!location) fail("查找 SetupGetInfDriverStoreLocationW");
    std::vector<std::wstring> folders;
    for (const auto& inf : names_like(std::wstring(windows) + L"\\INF\\oem*.inf", true)) {
        wchar_t path[MAX_PATH * 2]{};
        // Fails for an oem*.inf whose package is gone; there is nothing to copy then.
        if (!location(inf.c_str(), nullptr, nullptr, path, MAX_PATH * 2, nullptr)) continue;
        // Firmware updates are packaged as drivers too. The computer already has them, and installing
        // a system must never be what makes it flash its firmware.
        static const GUID firmware = {0xf2e7dd72, 0x6468, 0x4e36, {0xb6, 0xf1, 0x64, 0x88, 0xf4, 0x2c, 0x1b, 0x52}};
        GUID cls{};
        wchar_t name[64]{};
        if (SetupDiGetINFClassW(path, &cls, name, 64, nullptr) && IsEqualGUID(cls, firmware)) continue;
        const std::wstring p = path;
        const auto folder = p.substr(0, p.find_last_of(L'\\') + 1);
        if (std::find(folders.begin(), folders.end(), folder) == folders.end()) folders.push_back(folder);
    }
    return folders;
}

// .pnf files are a cache Windows makes itself.
bool wanted_driver_file(const std::wstring& path) { return !ends_with(path, L".pnf"); }

std::wstring windows_dir() {   // ends in a backslash
    wchar_t dir[MAX_PATH]{};
    GetWindowsDirectoryW(dir, MAX_PATH);
    return std::wstring(dir) + L"\\";
}

constexpr char kCa2023[] = "Windows UEFI CA 2023";

bool contains(const std::vector<char>& data, size_t size, const char* text) {
    return std::search(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(size), text, text + strlen(text)) != data.begin() + static_cast<std::ptrdiff_t>(size);
}

// The computer's own list of accepted signers. Needs SE_SYSTEM_ENVIRONMENT_NAME.
bool firmware_trusts_2023() {
    std::vector<char> db(1 << 18);
    const DWORD n = GetFirmwareEnvironmentVariableW(L"db", L"{d719b2cb-3d3a-4596-a3bc-dad00e67656f}", db.data(), static_cast<DWORD>(db.size()));
    return n && contains(db, n, kCa2023);
}

// The signer's name inside the signature of a boot manager. Tells the versions apart, does not verify anything.
bool mentions_2023(const std::wstring& file) {
    std::ifstream in(std::filesystem::path(file), std::ios::binary);
    const std::vector<char> data{std::istreambuf_iterator<char>(in), {}};
    return contains(data, data.size(), kCa2023);
}

// The security version that a computer compares with its own minimum. 0 = has none (old).
int boot_manager_version(const std::wstring& file) {
    const HMODULE m = LoadLibraryExW(file.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!m) return 0;
    int version = 0;
    const HRSRC r = FindResourceW(m, L"BOOTMGRSECURITYVERSIONNUMBER", MAKEINTRESOURCEW(10));
    if (r && SizeofResource(m, r) == 4) version = static_cast<int>(*static_cast<const DWORD*>(LockResource(LoadResource(m, r))) >> 16);
    FreeLibrary(m);
    return version;
}

void enable_privileges() {
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return;
    Handle guard(token);
    for (const wchar_t* name : {SE_BACKUP_NAME, SE_RESTORE_NAME, SE_SECURITY_NAME, SE_TAKE_OWNERSHIP_NAME, SE_MANAGE_VOLUME_NAME, SE_SYSTEM_ENVIRONMENT_NAME}) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        if (LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid))
            AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr);
    }
}

// --- WIMGAPI (loaded from System32 at runtime; MinGW ships no import library) ---
constexpr DWORD kWimMsgProgress = WM_APP + 0x1476 + 2, kWimMsgProcess = WM_APP + 0x1476 + 3;
using WIMCreateFileFn = HANDLE(WINAPI*)(PCWSTR, DWORD, DWORD, DWORD, DWORD, PDWORD);
using WIMSetTemporaryPathFn = BOOL(WINAPI*)(HANDLE, PCWSTR);
using WIMSetReferenceFileFn = BOOL(WINAPI*)(HANDLE, PCWSTR, DWORD);
using WIMLoadImageFn = HANDLE(WINAPI*)(HANDLE, DWORD);
using WIMApplyImageFn = BOOL(WINAPI*)(HANDLE, PCWSTR, DWORD);
using WIMCloseHandleFn = BOOL(WINAPI*)(HANDLE);
using WIMRegisterMessageCallbackFn = DWORD(WINAPI*)(HANDLE, FARPROC, PVOID);
using WIMUnregisterMessageCallbackFn = BOOL(WINAPI*)(HANDLE, FARPROC);
using WIMExportImageFn = BOOL(WINAPI*)(HANDLE, HANDLE, DWORD);
using WIMSetBootImageFn = BOOL(WINAPI*)(HANDLE, DWORD);
using WIMMountImageFn = BOOL(WINAPI*)(PWSTR, PWSTR, DWORD, PWSTR);
using WIMUnmountImageFn = BOOL(WINAPI*)(PWSTR, PWSTR, DWORD, BOOL);

// Solid images (install.esd, WIM version 0xE00) only open with WIM_FLAG_CHUNKED. Without it
// WIMCreateFile fails with ERROR_BAD_FORMAT.
DWORD wim_open_flags(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD head[4]{}, got{};
    const bool ok = ReadFile(h, head, sizeof head, &got, nullptr) && got == sizeof head;
    CloseHandle(h);
    return ok && head[3] == 0xE00 ? 0x20000000 : 0;
}

// The other parts of a split image. Each one is named, never "install*.swm": a part left over from an
// earlier copy must not take part.
bool add_parts(WIMSetReferenceFileFn reference, HANDLE wim, const std::vector<std::wstring>& files) {
    constexpr DWORD kAppend = 0x00010000;   // WIM_REFERENCE_APPEND
    for (size_t i = 1; i < files.size(); ++i) if (!reference(wim, files[i].c_str(), kAppend)) return false;
    return true;
}

struct CopyContext { const Progress* progress; int last; };
DWORD CALLBACK copy_callback(LARGE_INTEGER total, LARGE_INTEGER done, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE, LPVOID data) {
    auto* c = static_cast<CopyContext*>(data);
    const int pct = total.QuadPart ? static_cast<int>(done.QuadPart * 100 / total.QuadPart) : 100;
    if (pct != c->last) { c->last = pct; (*c->progress)(pct); }
    return PROGRESS_CONTINUE;
}

DWORD CALLBACK wim_callback(DWORD message, WPARAM wparam, LPARAM, PVOID user) {
    if (message == kWimMsgProgress && user) (*static_cast<const Progress*>(user))(static_cast<int>(wparam));
    return 0;   // WIM_MSG_SUCCESS
}

struct ApplyContext { const Progress* progress; std::wstring root; const std::vector<std::wstring>* skip; };
DWORD CALLBACK apply_callback(DWORD message, WPARAM wparam, LPARAM lparam, PVOID user) {
    const auto* c = static_cast<const ApplyContext*>(user);
    if (message == kWimMsgProgress) (*c->progress)(static_cast<int>(wparam));
    if (message == kWimMsgProcess && !c->skip->empty() && wparam && lparam) {   // asks for every entry: apply it?
        std::wstring path = reinterpret_cast<const wchar_t*>(wparam);
        if (path.rfind(L"\\\\?\\", 0) == 0) path.erase(0, 4);
        if (path.size() > c->root.size() && _wcsnicmp(path.c_str(), c->root.c_str(), c->root.size()) == 0) {
            const auto name = path.substr(c->root.size(), path.find(L'\\', c->root.size()) - c->root.size());
            for (const auto& s : *c->skip) if (_wcsicmp(name.c_str(), s.c_str()) == 0) *reinterpret_cast<BOOL*>(lparam) = FALSE;
        }
    }
    return 0;   // WIM_MSG_SUCCESS
}

class WinSystem final : public System {
public:
    ~WinSystem() override {
        for (const auto& root : temporary_letters_) DeleteVolumeMountPointW(root.c_str());
        for (auto& [path, h] : isos_) CloseHandle(h);   // non-permanent attach: closing the handle detaches the ISO
    }

    Environment environment() override {
        Environment env;
        HKEY key{};
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\MiniNT", 0, KEY_READ, &key) == ERROR_SUCCESS) {
            env.winpe = true;
            RegCloseKey(key);
        }
        // Some custom WinPE images delete that key so that more programs run. This one is written by the kernel.
        wchar_t options[1024]{};
        DWORD options_size = sizeof options - sizeof(wchar_t);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control", L"SystemStartOptions", RRF_RT_REG_SZ, nullptr, options, &options_size) == ERROR_SUCCESS &&
            wcsstr(options, L"MININT")) env.winpe = true;
        SYSTEM_INFO info{};
        GetNativeSystemInfo(&info);
        switch (info.wProcessorArchitecture) {
        case PROCESSOR_ARCHITECTURE_AMD64: env.arch = "x64"; break;
        case PROCESSOR_ARCHITECTURE_INTEL: env.arch = "x86"; break;
        case 12: env.arch = "arm64"; break;   // PROCESSOR_ARCHITECTURE_ARM64
        default: env.arch = "unknown";
        }
#ifdef _WIN64
        env.cpu_x64 = true;
#else
        int id[4]{};
        __cpuid(id, static_cast<int>(0x80000000u));
        if (static_cast<unsigned>(id[0]) >= 0x80000001u) {
            __cpuid(id, static_cast<int>(0x80000001u));
            env.cpu_x64 = (id[3] >> 29) & 1;   // long mode
        }
        BOOL emulated = FALSE;
        env.emulated = IsWow64Process(GetCurrentProcess(), &emulated) && emulated;
#endif
        FIRMWARE_TYPE type{};
        env.firmware = !GetFirmwareType(&type) ? "unknown" : type == FirmwareTypeUefi ? "uefi" : type == FirmwareTypeBios ? "bios" : "unknown";
        wchar_t windir[MAX_PATH]{};
        if (GetWindowsDirectoryW(windir, MAX_PATH)) env.windows_volume = volume_of_path(windir);
        SYSTEM_POWER_STATUS power{};
        env.on_battery = GetSystemPowerStatus(&power) && power.ACLineStatus == 0;   // 255: unknown, as on some desktops
        HANDLE token{};
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            TOKEN_ELEVATION elevation{};
            DWORD size{};
            if (GetTokenInformation(token, TokenElevation, &elevation, sizeof elevation, &size)) env.elevated = elevation.TokenIsElevated != 0;
            CloseHandle(token);
        }
        return env;
    }

    std::vector<Partition> inventory() override {
        auto parts = disk_partitions();
        attach_volumes(parts);
        return parts;
    }

    Encryption encryption(const Partition& p) override {
        switch (read_header(p)) {
        case Header::unreadable: return Encryption::unknown;
        case Header::plain: return Encryption::none;
        case Header::bitlocker: break;
        }
        return bitlocker_state(p.volume);
    }

    std::wstring volume_of_path(const std::wstring& path) override {
        wchar_t full[MAX_PATH]{}, mount[MAX_PATH]{}, volume[64]{};
        if (!GetFullPathNameW(path.c_str(), MAX_PATH, full, nullptr)) return {};
        if (!GetVolumePathNameW(full, mount, MAX_PATH)) return {};
        if (!GetVolumeNameForVolumeMountPointW(mount, volume, 64)) return {};
        return volume;
    }

    std::vector<Disk> disks() override {
        std::vector<Disk> all;
        for_each_disk([&](HANDLE h) { Disk d; if (describe_disk(h, d)) all.push_back(d); });
        return all;
    }

    // Written by the kernel at every start: "\\Device\\HarddiskVolume1".
    std::wstring boot_volume() override {
        wchar_t device[MAX_PATH]{};
        DWORD size = sizeof device;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\Setup", L"SystemPartition", RRF_RT_REG_SZ, nullptr, device, &size) != ERROR_SUCCESS) return {};
        for (const auto& p : inventory()) {
            wchar_t target[MAX_PATH]{};
            // The name of a volume without "\\?\" and the last backslash is a DOS device.
            if (p.volume.size() > 5 && QueryDosDeviceW(p.volume.substr(4, p.volume.size() - 5).c_str(), target, MAX_PATH) && _wcsicmp(target, device) == 0) return p.volume;
        }
        return {};
    }

    std::vector<std::wstring> volumes_in_use() override {
        std::vector<std::wstring> result;
        wchar_t buf[MAX_PATH]{};
        if (GetWindowsDirectoryW(buf, MAX_PATH)) result.push_back(volume_of_path(buf));
        if (GetSystemDirectoryW(buf, MAX_PATH)) result.push_back(volume_of_path(buf));
        if (GetModuleFileNameW(nullptr, buf, MAX_PATH)) result.push_back(volume_of_path(buf));
        if (GetCurrentDirectoryW(MAX_PATH, buf)) result.push_back(volume_of_path(buf));
        return result;
    }

    bool file_exists(const std::wstring& path) override {
        const auto a = GetFileAttributesW(path.c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    }

    unsigned long long file_size(const std::wstring& path) override {
        Handle h(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        if (h.get() == nullptr || h.get() == INVALID_HANDLE_VALUE) fail("打开载荷");
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(h.get(), &size)) fail("读取载荷大小");
        return static_cast<unsigned long long>(size.QuadPart);
    }

    WimHeader wim_header(const std::wstring& path) override {
        Handle h(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        if (h.get() == nullptr || h.get() == INVALID_HANDLE_VALUE) fail("打开载荷");
        unsigned char header[208]{};
        DWORD got{};
        WimHeader result;
        if (!ReadFile(h.get(), header, sizeof header, &got, nullptr) || got != sizeof header) return result;
        auto u32 = [&](size_t at) { DWORD v; std::memcpy(&v, header + at, 4); return v; };
        auto u16 = [&](size_t at) { WORD v; std::memcpy(&v, header + at, 2); return v; };
        result.valid = std::memcmp(header, "MSWIM\0\0\0", 8) == 0 && u32(8) == 208 && u16(40) >= 1 && u16(40) <= u16(42);
        result.image_count = result.valid ? u32(44) : 0;
        result.boot_index = result.valid ? u32(120) : 0;
        if (result.valid) {
            result.part = u16(40);
            result.parts = u16(42);
            result.set_id.assign(reinterpret_cast<const char*>(header) + 24, 16);
        }
        return result;
    }

    std::string image_problem(const std::vector<std::wstring>& files) override {
        HMODULE wim = LoadLibraryExW(L"wimgapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!wim) return "系统缺少 wimgapi.dll";
        struct Unload { HMODULE m; ~Unload() { FreeLibrary(m); } } unload{wim};
        const auto create = reinterpret_cast<WIMCreateFileFn>(reinterpret_cast<void (*)()>(GetProcAddress(wim, "WIMCreateFile")));
        const auto close = reinterpret_cast<WIMCloseHandleFn>(reinterpret_cast<void (*)()>(GetProcAddress(wim, "WIMCloseHandle")));
        const auto reference = reinterpret_cast<WIMSetReferenceFileFn>(reinterpret_cast<void (*)()>(GetProcAddress(wim, "WIMSetReferenceFile")));
        if (!create || !close || !reference) return "系统的 wimgapi.dll 不完整";
        DWORD created{};
        HANDLE file = create(files[0].c_str(), GENERIC_READ, OPEN_EXISTING, wim_open_flags(files[0]), 0, &created);
        if (!file || !add_parts(reference, file, files)) {
            const auto error = GetLastError();
            if (file) close(file);
            return "本机的安装组件打不开这个镜像（Windows 错误 " + std::to_string(error) + "），可能是文件损坏，或当前系统太旧，不认识它的压缩格式";
        }
        close(file);
        return {};
    }

    std::vector<WimImage> wim_images(const std::wstring& path) override {
        Handle h(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        if (h.get() == nullptr || h.get() == INVALID_HANDLE_VALUE) fail("打开镜像");
        unsigned char header[208]{};
        DWORD got{};
        if (!ReadFile(h.get(), header, sizeof header, &got, nullptr) || got != sizeof header ||
            std::memcmp(header, "MSWIM\0\0\0", 8) != 0)
            throw std::runtime_error("不是受支持的 WIM/ESD/SWM 文件");
        unsigned long long packed{}, offset{}, original{};
        std::memcpy(&packed, header + 72, 8);
        std::memcpy(&offset, header + 80, 8);
        std::memcpy(&original, header + 88, 8);
        const auto size = packed & ((1ULL << 56) - 1), flags = packed >> 56;
        if ((flags & ~2ULL) != 0 || size != original || size == 0 || size > 4 * 1024 * 1024 || size % 2)
            throw std::runtime_error("暂不支持此镜像的 XML 编码");
        LARGE_INTEGER at{};
        at.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(h.get(), at, nullptr, FILE_BEGIN)) fail("定位镜像 XML");
        std::wstring xml(static_cast<size_t>(size / 2), L'\0');
        if (!ReadFile(h.get(), xml.data(), static_cast<DWORD>(size), &got, nullptr) || got != size) fail("读取镜像 XML");
        if (!xml.empty() && xml[0] == 0xFEFF) xml.erase(0, 1);
        return parse_wim_xml(xml);
    }

    std::wstring mount_iso(const std::wstring& iso) override {
        if (isos_.count(iso)) throw std::runtime_error("ISO 已挂载");
        VIRTUAL_STORAGE_TYPE type{VIRTUAL_STORAGE_TYPE_DEVICE_ISO, VIRTUAL_STORAGE_TYPE_VENDOR_MICROSOFT};
        HANDLE h{};
        // Read access only; ISO images can only ever be attached read-only.
        DWORD rc = OpenVirtualDisk(&type, iso.c_str(), VIRTUAL_DISK_ACCESS_READ, OPEN_VIRTUAL_DISK_FLAG_NONE, nullptr, &h);
        if (rc != ERROR_SUCCESS) fail("打开 ISO", rc);
        rc = AttachVirtualDisk(h, nullptr, ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY, 0, nullptr, nullptr);
        if (rc != ERROR_SUCCESS) { CloseHandle(h); fail("挂载 ISO", rc); }
        isos_[iso] = h;
        wchar_t physical[MAX_PATH]{};
        ULONG size = sizeof physical;
        rc = GetVirtualDiskPhysicalPath(h, &size, physical);
        if (rc != ERROR_SUCCESS) { unmount_iso(iso); fail("查询 ISO 设备", rc); }
        // "\\.\CdRom3" -> "\Device\CdRom3"; find the drive letter Windows gave that device (may take a moment).
        std::wstring device = physical;
        if (device.rfind(L"\\\\.\\", 0) == 0) device = L"\\Device\\" + device.substr(4);
        for (int attempt = 0; attempt < 50; ++attempt) {
            for (wchar_t d = L'D'; d <= L'Z'; ++d) {
                const wchar_t drive[3] = {d, L':', 0};
                wchar_t target[MAX_PATH]{};
                if (QueryDosDeviceW(drive, target, MAX_PATH) && _wcsicmp(target, device.c_str()) == 0) return std::wstring(drive) + L"\\";
            }
            Sleep(200);
        }
        unmount_iso(iso);
        throw std::runtime_error("ISO 已挂载但没有分配盘符");
    }

    void unmount_iso(const std::wstring& iso) override {
        const auto it = isos_.find(iso);
        if (it == isos_.end()) return;
        DetachVirtualDisk(it->second, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
        CloseHandle(it->second);
        isos_.erase(it);
    }

    unsigned long long free_bytes(const std::wstring& volume) override {
        ULARGE_INTEGER free{};
        return GetDiskFreeSpaceExW(volume.c_str(), &free, nullptr, nullptr) ? free.QuadPart : 0;
    }

    bool same_copy(const std::wstring& from, const std::wstring& to) override {
        WIN32_FILE_ATTRIBUTE_DATA a{}, b{};
        if (!GetFileAttributesExW(from.c_str(), GetFileExInfoStandard, &a) || !GetFileAttributesExW(to.c_str(), GetFileExInfoStandard, &b))
            return false;
        return a.nFileSizeHigh == b.nFileSizeHigh && a.nFileSizeLow == b.nFileSizeLow &&
               CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) == 0;
    }

    void copy_file(const std::wstring& from, const std::wstring& to, const Progress& progress) override {
        // Create the folders of `to` one level at a time, below its root ("X:\\" or "\\\\?\\Volume{...}\\").
        const size_t root_end = to.rfind(L"\\\\?\\", 0) == 0 ? to.find(L'\\', 4) : 2;
        if (root_end == std::wstring::npos || root_end >= to.size()) throw std::runtime_error("暂存路径无效");
        for (auto slash = to.find(L'\\', root_end + 1); slash != std::wstring::npos; slash = to.find(L'\\', slash + 1)) {
            const auto dir = to.substr(0, slash);
            if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) fail("创建目录 " + narrow(dir));
        }
        CopyContext ctx{&progress, -1};
        const auto temp = to + L".partial";
        // Files on an ISO are read-only and the copy inherits that, which would block replacing it later.
        auto writable = [](const std::wstring& f) {
            const DWORD a = GetFileAttributesW(f.c_str());
            if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(f.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
        };
        writable(temp);
        DeleteFileW(temp.c_str());
        if (!CopyFileExW(from.c_str(), temp.c_str(), copy_callback, &ctx, nullptr, COPY_FILE_NO_BUFFERING)) fail("复制安装文件");
        // CopyFileEx keeps the source's last-write time, which same_copy relies on.
        writable(temp);
        writable(to);
        if (!MoveFileExW(temp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) fail("重命名暂存文件");
    }

    DriverPackages driver_packages() override {
        DriverPackages d;
        for (const auto& folder : driver_store_folders()) {
            ++d.count;
            each_file(folder, [&](const std::wstring& path, unsigned long long size) { if (wanted_driver_file(path)) d.bytes += size; });
        }
        return d;
    }

    unsigned exported_drivers(const std::wstring& folder) override {
        unsigned n = 0;
        for (const auto& name : names_like(folder + L"*", false)) if (!names_like(folder + name + L"\\*.inf", true).empty()) ++n;
        return n;
    }

    void export_drivers(const std::wstring& folder, const Progress& progress) override {
        const auto total = driver_packages().bytes;
        const auto sources = driver_store_folders();
        unsigned long long done = 0;
        for (const auto& source : sources) {
            const auto name = source.substr(source.find_last_of(L'\\', source.size() - 2) + 1);   // "x.inf_amd64_...\"
            each_file(source, [&](const std::wstring& path, unsigned long long size) {
                if (!wanted_driver_file(path)) return;
                const auto to = folder + name + path.substr(source.size());
                make_parent_dirs(to);
                if (!CopyFileW(path.c_str(), to.c_str(), FALSE)) fail("复制驱动文件 " + narrow(path));
                done += size;
                if (total) progress(static_cast<int>(std::min(100ULL, done * 100 / total)));
            });
        }
        if (exported_drivers(folder) != sources.size()) throw std::runtime_error("导出的驱动不完整");
    }

    void remove_drivers(const std::wstring& root) override { remove_folder(root + L"JY\\drivers"); }

    unsigned add_drivers(const std::wstring& target_root, const std::wstring& folder, const std::wstring& scratch_dir,
                         const std::wstring& log_file, const Progress& progress) override {
        if (target_root.size() != 3 || target_root[1] != L':') throw std::runtime_error("装入驱动需要盘符根目录");
        wchar_t windows[MAX_PATH]{};
        GetWindowsDirectoryW(windows, MAX_PATH);
        if (towlower(windows[0]) == towlower(target_root[0])) throw std::runtime_error("拒绝修改正在运行的系统");
        const auto dism = system_dir() + L"dism.exe";
        if (!file_exists(dism)) throw std::runtime_error("这个环境里没有 dism.exe");
        make_parent_dirs(scratch_dir);
        make_parent_dirs(log_file);
        const auto total = exported_drivers(folder), before = published_drivers(target_root + L"Windows");
        auto quoted = [](std::wstring path) {   // a '\' before the closing quote would escape it
            while (path.size() > 3 && path.back() == L'\\') path.pop_back();
            return L"\"" + path + L"\"";
        };
        // DISM's own progress depends on the display language, the published packages do not.
        ULONGLONG next = 0;
        const auto r = run_tool(dism, L"/Image:" + target_root + L" /Add-Driver /Driver:" + quoted(folder) + L" /Recurse /ScratchDir:" +
                                          quoted(scratch_dir) + L" /LogPath:" + quoted(log_file) + L" /NoRestart",
                                3 * 60 * 60 * 1000, [&] {
            if (!total || GetTickCount64() < next) return;
            next = GetTickCount64() + 2000;
            const auto now = published_drivers(target_root + L"Windows");
            progress(static_cast<int>(std::min(99u, (now > before ? now - before : 0) * 100 / total)));
        });
        const auto after = published_drivers(target_root + L"Windows");
        const auto added = after > before ? after - before : 0;
        if (r.exit_code != 0) {
            char code[16];
            std::snprintf(code, sizeof code, "0x%08lX", r.exit_code);
            throw std::runtime_error("DISM 退出码 " + std::string(code) + "，" + std::to_string(total) + " 个里新增了 " + std::to_string(added) + " 个");
        }
        progress(100);
        return added;
    }

    std::vector<std::wstring> drive_roots() override {
        wchar_t windows[MAX_PATH]{};
        GetWindowsDirectoryW(windows, MAX_PATH);
        std::vector<std::wstring> roots;
        const DWORD used = GetLogicalDrives();
        for (wchar_t letter = L'C'; letter <= L'Z'; ++letter) {   // A: and B: are floppy drives, slow to ask
            const std::wstring root{letter, L':', L'\\'};
            if ((used & (1u << (letter - L'A'))) && towupper(windows[0]) != letter && GetDriveTypeW(root.c_str()) != DRIVE_REMOTE) roots.push_back(root);
        }
        return roots;
    }

    std::wstring boot_medium() override {   // written by wpeinit
        wchar_t drive[MAX_PATH]{};
        DWORD size = sizeof drive - sizeof(wchar_t);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control", L"PEBootRamdiskSourceDrive", RRF_RT_REG_SZ, nullptr, drive, &size) != ERROR_SUCCESS || !drive[0]) return {};
        std::wstring root = drive;
        if (root.back() != L'\\') root += L'\\';
        return root;
    }

    bool locate(const std::wstring& path, std::wstring& volume, std::wstring& relative) override {
        wchar_t full[MAX_PATH]{}, mount[MAX_PATH]{}, name[64]{};
        if (!GetFullPathNameW(path.c_str(), MAX_PATH, full, nullptr)) return false;
        if (!GetVolumePathNameW(full, mount, MAX_PATH)) return false;
        if (!GetVolumeNameForVolumeMountPointW(mount, name, 64)) return false;
        const std::wstring root = mount;                 // ends with '\'
        const std::wstring f = full;
        if (f.size() <= root.size() || _wcsnicmp(f.c_str(), root.c_str(), root.size()) != 0) return false;
        volume = name;
        relative = L"\\" + f.substr(root.size());
        return true;
    }

    std::string sha256(const std::wstring& path, const Progress& progress) override {
        Handle h(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (h.get() == nullptr || h.get() == INVALID_HANDLE_VALUE) fail("打开载荷");
        LARGE_INTEGER size{};
        GetFileSizeEx(h.get(), &size);
        BCRYPT_ALG_HANDLE alg{};
        BCRYPT_HASH_HANDLE hash{};
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) throw std::runtime_error("SHA-256 不可用");
        struct Guard {
            BCRYPT_ALG_HANDLE& a; BCRYPT_HASH_HANDLE& h;
            ~Guard() { if (h) BCryptDestroyHash(h); if (a) BCryptCloseAlgorithmProvider(a, 0); }
        } guard{alg, hash};
        if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) != 0) throw std::runtime_error("SHA-256 初始化失败");
        std::vector<unsigned char> buf(4 * 1024 * 1024);
        unsigned long long done = 0;
        DWORD got{};
        while (ReadFile(h.get(), buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got) {
            if (BCryptHashData(hash, buf.data(), got, 0) != 0) throw std::runtime_error("SHA-256 计算失败");
            done += got;
            if (size.QuadPart > 0) progress(static_cast<int>(done * 100 / static_cast<unsigned long long>(size.QuadPart)));
        }
        if (done != static_cast<unsigned long long>(size.QuadPart)) throw std::runtime_error("载荷读取不完整");
        unsigned char digest[32]{};
        if (BCryptFinishHash(hash, digest, sizeof digest, 0) != 0) throw std::runtime_error("SHA-256 完成失败");
        static const char* hex = "0123456789abcdef";
        std::string text;
        for (auto b : digest) { text += hex[b >> 4]; text += hex[b & 15]; }
        return text;
    }

    void append_log(const std::wstring& path, const std::string& line) override {
        make_parent_dirs(path);
        Handle h(CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (h.get() == nullptr || h.get() == INVALID_HANDLE_VALUE) fail("打开日志");
        DWORD written{};
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            // New file: UTF-8 BOM so Notepad and editors pick the right encoding.
            WriteFile(h.get(), "\xEF\xBB\xBF", 3, &written, nullptr);
        }
        SYSTEMTIME t{};
        GetLocalTime(&t);
        char stamp[32];
        std::snprintf(stamp, sizeof stamp, "%04u-%02u-%02u %02u:%02u:%02u ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        const auto text = stamp + line + "\r\n";
        if (!WriteFile(h.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr)) fail("写入日志");
    }

    CarveSpace carve_space(const Partition& p) override { return query_carve_space(p); }
    void shrink_partition(const Partition& p, unsigned long long new_length, const std::function<void(const std::string&)>& say) override {
        shrink_partition_to(p, new_length, say);
        settle([&](const Partition& x) { return x.id == p.id && x.length != p.length; });
    }
    void create_partition(const Partition& behind, unsigned long long offset, unsigned long long length) override {
        create_partition_at(behind, offset, length);
        settle([&](const Partition& x) { return x.disk == behind.disk && static_cast<unsigned long long>(x.offset) == offset; });
    }
    std::string rebuild_disk(const Disk& d, const PortableLayout& layout) override {
        const auto guid = rebuild_disk_as(d, layout);
        for (int i = 0; i < 60; ++i) {   // until Windows has found both volumes
            int ready = 0;
            for (const auto& p : inventory()) if (p.id.rfind("JY1/GPT/" + guid + "/", 0) == 0 && !p.volume.empty()) ++ready;
            if (ready == 2) break;
            Sleep(500);
        }
        return guid;
    }
    void reveal_partition(const Partition& p) override { reveal_partition_of(p); }
    void release_partition(const Partition& p) override { release_partition_of(p); }
    std::wstring mount_root(const Partition& p) override {
        std::vector<wchar_t> names(1024);
        DWORD needed{};
        if (GetVolumePathNamesForVolumeNameW(p.volume.c_str(), names.data(), static_cast<DWORD>(names.size()), &needed)) {
            for (const wchar_t* n = names.data(); *n; n += wcslen(n) + 1) {
                if (wcslen(n) == 3 && n[1] == L':' && n[2] == L'\\') return n;
            }
        }
        const DWORD used = GetLogicalDrives();
        for (wchar_t letter = L'Z'; letter >= L'D'; --letter) {
            if (used & (1u << (letter - L'A'))) continue;
            const std::wstring root{letter, L':', L'\\'};
            if (!SetVolumeMountPointW(root.c_str(), p.volume.c_str())) fail("分配临时盘符");
            temporary_letters_.push_back(root);
            return root;
        }
        throw std::runtime_error("没有可用的临时盘符");
    }

    static bool is_volume(const std::wstring& root) { return root.size() == 49 && root.rfind(L"\\\\?\\Volume{", 0) == 0 && root.substr(47) == L"}\\"; }
    void format_fat32(const std::wstring& volume) override {
        if (!is_volume(volume)) throw std::runtime_error("格式化需要卷标识");
        const auto r = run_tool(system_dir() + L"format.com", volume.substr(0, volume.size() - 1) + L" /FS:FAT32 /Q /X /Y /V:JYBOOT", 30 * 60 * 1000);
        if (r.exit_code != 0) throw std::runtime_error("format.com 退出码 " + std::to_string(r.exit_code) + "：" + r.output);
    }

    void format_ntfs(const std::wstring& root, const std::wstring& label) override {
        const bool drive = root.size() == 3 && root[1] == L':' && root[2] == L'\\';
        if (!drive && !is_volume(root)) throw std::runtime_error("格式化需要盘符或卷标识");
        // /V uses a fixed ASCII label so no quoting is needed; the real label is set afterwards.
        const auto r = run_tool(system_dir() + L"format.com", root.substr(0, root.size() - 1) + L" /FS:NTFS /Q /X /Y /V:JYTARGET", 30 * 60 * 1000);
        if (r.exit_code != 0) throw std::runtime_error("format.com 退出码 " + std::to_string(r.exit_code) + "：" + r.output);
        if (!SetVolumeLabelW(root.c_str(), label.c_str())) fail("设置卷标");
    }

    void apply_image(const std::vector<std::wstring>& files, unsigned index, const std::wstring& root, const std::wstring& scratch_dir,
                     const std::vector<std::wstring>& skip, const Progress& progress) override {
        HMODULE wim = LoadLibraryExW(L"wimgapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!wim) fail("加载 System32\\wimgapi.dll");
        struct Unload { HMODULE m; ~Unload() { FreeLibrary(m); } } unload{wim};
        auto get = [&](const char* name) {
            auto f = GetProcAddress(wim, name);
            if (!f) throw std::runtime_error(std::string("wimgapi.dll 缺少 ") + name);
            return reinterpret_cast<void (*)()>(f);   // generic function pointer, cast to the real signature below
        };
        const auto create = reinterpret_cast<WIMCreateFileFn>(get("WIMCreateFile"));
        const auto set_temp = reinterpret_cast<WIMSetTemporaryPathFn>(get("WIMSetTemporaryPath"));
        const auto reference = reinterpret_cast<WIMSetReferenceFileFn>(get("WIMSetReferenceFile"));
        const auto load = reinterpret_cast<WIMLoadImageFn>(get("WIMLoadImage"));
        const auto apply = reinterpret_cast<WIMApplyImageFn>(get("WIMApplyImage"));
        const auto close = reinterpret_cast<WIMCloseHandleFn>(get("WIMCloseHandle"));
        const auto reg = reinterpret_cast<WIMRegisterMessageCallbackFn>(get("WIMRegisterMessageCallback"));
        const auto unreg = reinterpret_cast<WIMUnregisterMessageCallbackFn>(get("WIMUnregisterMessageCallback"));

        enable_privileges();
        make_parent_dirs(scratch_dir);
        DWORD created{};
        HANDLE file = create(files[0].c_str(), GENERIC_READ, OPEN_EXISTING, wim_open_flags(files[0]), 0, &created);
        if (!file) fail("打开 WIM");
        struct CloseWim { WIMCloseHandleFn c; HANDLE h; ~CloseWim() { if (h) c(h); } } close_file{close, file};
        if (!set_temp(file, scratch_dir.c_str())) fail("设置 WIM 临时目录");
        if (!add_parts(reference, file, files)) fail("打开其余分卷");
        const auto callback = reinterpret_cast<FARPROC>(reinterpret_cast<void (*)()>(&apply_callback));
        ApplyContext context{&progress, root, &skip};
        if (reg(file, callback, &context) == static_cast<DWORD>(-1)) fail("注册 WIM 进度回调");
        struct Unregister { WIMUnregisterMessageCallbackFn u; HANDLE h; FARPROC cb; ~Unregister() { u(h, cb); } } unregister{unreg, file, callback};
        HANDLE img = load(file, index);
        if (!img) fail("加载镜像索引 " + std::to_string(index));
        CloseWim close_image{close, img};
        if (!apply(img, root.c_str(), 0)) fail("应用镜像");
        progress(100);
    }

    void write_offline_registry(const std::wstring& hive_file, const std::vector<RegistryValue>& values) override {
        // Refuse anything that is not under a mounted target root ("X:\Windows\System32\config\...").
        if (hive_file.size() < 4 || hive_file[1] != L':' || hive_file[2] != L'\\') throw std::runtime_error("离线注册表路径无效");
        wchar_t windows[MAX_PATH]{};
        // A WinPE image is mounted in a folder of the running system's own partition when that is the only one.
        const UINT n = GetWindowsDirectoryW(windows, MAX_PATH);
        if (n == 0 || n >= MAX_PATH || _wcsnicmp(hive_file.c_str(), (std::wstring(windows) + L"\\").c_str(), n + 1) == 0)
            throw std::runtime_error("拒绝修改运行中系统的注册表");
        enable_privileges();
        const std::wstring mount = L"JY_OFFLINE_" + std::to_wstring(GetCurrentProcessId());
        const LONG rc = RegLoadKeyW(HKEY_LOCAL_MACHINE, mount.c_str(), hive_file.c_str());
        if (rc != ERROR_SUCCESS) fail("加载离线注册表 " + narrow(hive_file), static_cast<DWORD>(rc));
        struct Unload { std::wstring m; ~Unload() { RegUnLoadKeyW(HKEY_LOCAL_MACHINE, m.c_str()); } } unload{mount};
        for (const auto& v : values) {
            HKEY key{};
            const auto path = mount + L"\\" + v.subkey;
            LONG r = RegCreateKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
            if (r != ERROR_SUCCESS) fail("创建注册表项 " + narrow(v.subkey), static_cast<DWORD>(r));
            if (v.type == RegistryValue::Type::dword) {
                const DWORD data = v.dword;
                r = RegSetValueExW(key, v.name.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&data), sizeof data);
            } else if (v.type == RegistryValue::Type::sz) {
                const auto& s = v.strings.at(0);
                r = RegSetValueExW(key, v.name.c_str(), 0, REG_SZ, reinterpret_cast<const BYTE*>(s.c_str()),
                                   static_cast<DWORD>((s.size() + 1) * sizeof(wchar_t)));
            } else {
                std::wstring data;
                for (const auto& s : v.strings) { data += s; data.push_back(L'\0'); }
                data.push_back(L'\0');
                r = RegSetValueExW(key, v.name.c_str(), 0, REG_MULTI_SZ, reinterpret_cast<const BYTE*>(data.data()),
                                   static_cast<DWORD>(data.size() * sizeof(wchar_t)));
            }
            RegCloseKey(key);   // all handles must be closed before RegUnLoadKey
            if (r != ERROR_SUCCESS) fail("写入注册表值 " + narrow(v.name), static_cast<DWORD>(r));
        }
    }

    void configure_boot(const std::wstring& windows_dir, const std::wstring& boot_root,
                        const std::string& firmware, bool keep_existing_default) override {
        if (boot_root.size() != 3 || boot_root[1] != L':') throw std::runtime_error("引导分区需要盘符根目录");
        std::wstring args = L"\"" + windows_dir + L"\" /s " + boot_root.substr(0, 2) + (firmware == "uefi" ? L" /f UEFI" : L" /f BIOS");
        if (keep_existing_default) args += L" /d";
        const auto r = run_tool(system_dir() + L"bcdboot.exe", args, 10 * 60 * 1000);
        if (r.exit_code != 0) throw std::runtime_error("bcdboot 退出码 " + std::to_string(r.exit_code) + "：" + r.output);
    }

    static std::string file_bytes(const std::wstring& path) {
        std::ifstream f(std::filesystem::path(path), std::ios::binary);
        return {std::istreambuf_iterator<char>(f), {}};
    }

    // Same rules as JYPE's own bootfiles.cmd, and boot.stl as well: a new boot manager next to an old list stops
    // with 0xc0430001 (rollback), unless the firmware already has the new list from starting JYPE's disc. That is
    // not so when WinPE was started from the hard disk, to replace the running system.
    std::string renew_boot_manager(const std::wstring& boot_root) override {
        const auto own = windows_dir() + L"Boot\\EFI_EX\\";
        const auto source = own + L"bootmgfw_EX.efi";
        if (!file_exists(source) || !firmware_trusts_2023()) return {};
        const auto target = boot_root + L"EFI\\Microsoft\\Boot\\bootmgfw.efi";
        const auto ours = boot_manager_version(source), theirs = boot_manager_version(target);
        if (mentions_2023(target) && theirs >= ours) return "启动文件已经是 2023 签名";
        const auto list = windows_dir() + L"Boot\\EFI\\boot.stl", old_list = boot_root + L"EFI\\Microsoft\\Boot\\boot.stl";
        const auto date = revocation_list_date(file_bytes(list)), old_date = revocation_list_date(file_bytes(old_list));
        if (date.empty()) throw std::runtime_error("PE 里没有配套的 boot.stl");
        if (old_date < date) {   // first: the old boot manager also starts with the new list, not the other way round
            copy_file(list, old_list, [](int) {});
            if (sha256(list, [](int) {}) != sha256(old_list, [](int) {})) throw std::runtime_error("boot.stl 写入后核对不一致");
        }
        copy_file(source, target, [](int) {});
        copy_file(source, boot_root + L"EFI\\Boot\\bootx64.efi", [](int) {});
        for (const wchar_t* language : {L"zh-CN", L"en-US"}) {
            const auto from = own + language + L"\\bootmgfw_EX.efi.mui", to = boot_root + L"EFI\\Microsoft\\Boot\\" + language + L"\\bootmgfw.efi.mui";
            if (file_exists(from) && file_exists(to)) copy_file(from, to, [](int) {});
        }
        if (sha256(source, [](int) {}) != sha256(target, [](int) {})) throw std::runtime_error("写入后核对不一致");
        return "启动文件换成 PE 自带的 2023 签名版（安全版本 " + std::to_string(theirs) + " → " + std::to_string(ours) + "）";
    }

    struct LoaderEntry {
        std::string id;                   // {guid}
        std::vector<std::string> lines;   // the entry's lines after the identifier
    };

    // Always name the store explicitly, so only the boot partition we configured is touched.
    static std::wstring bcd_store(const std::wstring& boot_root, const std::string& firmware) {
        if (boot_root.size() != 3 || boot_root[1] != L':') throw std::runtime_error("引导分区需要盘符根目录");
        const std::wstring store = boot_root + (firmware == "uefi" ? L"EFI\\Microsoft\\Boot\\BCD" : L"Boot\\BCD");
        if (GetFileAttributesW(store.c_str()) == INVALID_FILE_ATTRIBUTES) throw std::runtime_error("找不到 BCD：" + narrow(store));
        return store;
    }

    static std::vector<LoaderEntry> osloaders(const std::wstring& store) {
        const auto list = run_tool(system_dir() + L"bcdedit.exe", L"/store \"" + store + L"\" /enum osloader /v", 60 * 1000);
        if (list.exit_code != 0) throw std::runtime_error("bcdedit 枚举失败：" + list.output);
        // Locale-independent parse: each entry is "title / ----- / identifier {guid} / name value ...".
        // Titles and the identifier label are localised; the field names below it (device, ...) are not.
        std::vector<LoaderEntry> entries;
        bool after_rule = false;
        size_t pos = 0;
        while (pos < list.output.size()) {
            auto end = list.output.find('\n', pos);
            if (end == std::string::npos) end = list.output.size();
            auto line = list.output.substr(pos, end - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            pos = end + 1;
            if (after_rule) {
                const auto open = line.find('{'), close = line.find('}');
                if (open != std::string::npos && close != std::string::npos && close - open == 37)
                    entries.push_back({line.substr(open, 38), {}});
                after_rule = false;
            } else if (!entries.empty() && !line.empty()) {
                entries.back().lines.push_back(line);
            }
            if (line.rfind("---", 0) == 0) after_rule = true;
        }
        if (entries.empty()) throw std::runtime_error("BCD 中没有找到 Windows 启动加载项");
        return entries;
    }

    void set_boot_menu_policy(const std::wstring& boot_root, const std::string& firmware, bool legacy) override {
        const auto store = bcd_store(boot_root, firmware);
        const auto bcdedit = system_dir() + L"bcdedit.exe";
        std::vector<std::string> ids;
        for (const auto& e : osloaders(store)) ids.push_back(e.id);
        for (const auto& id : ids) {
            const auto r = run_tool(bcdedit, L"/store \"" + store + L"\" /set " + widen(id) +
                                                 (legacy ? L" bootmenupolicy Legacy" : L" bootmenupolicy Standard"), 60 * 1000);
            if (r.exit_code != 0) throw std::runtime_error("bcdedit 设置 " + id + " 失败：" + r.output);
        }
    }

    void leave_firmware_alone(const std::wstring& boot_root) override {
        // BcdBootMgrBoolean "nofirmwaresync", what bcdboot /nofirmwaresync sets. By number, because the tools of
        // Windows 10 do not know the name.
        const auto store = L"/store \"" + bcd_store(boot_root, "uefi") + L"\" ";
        const auto bcdedit = system_dir() + L"bcdedit.exe";
        const auto set = run_tool(bcdedit, store + L"/set {bootmgr} custom:16000082 true", 60 * 1000);
        if (set.exit_code != 0) throw std::runtime_error("bcdedit 设置启动管理器失败：" + set.output);
        const auto now = run_tool(bcdedit, store + L"/enum {bootmgr}", 60 * 1000);
        const auto text = lower(now.output);
        if (now.exit_code != 0 || (text.find("16000082") == std::string::npos && text.find("nofirmwaresync") == std::string::npos))
            throw std::runtime_error("启动管理器里没有这项设置");
    }

    int set_boot_entry(const std::wstring& boot_root, const std::string& firmware, const std::wstring& target_root,
                       const std::wstring& name, const std::string& locale) override {
        if (target_root.size() != 3 || target_root[1] != L':') throw std::runtime_error("目标分区需要盘符根目录");
        if (name.find(L'"') != std::wstring::npos) throw std::runtime_error("启动项名称无效");
        for (char c : locale) if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-') throw std::runtime_error("启动项语言无效");
        const auto store = bcd_store(boot_root, firmware);
        // bcdedit shows the target as "partition=T:" while it has that letter, otherwise as the NT device path.
        std::vector<std::string> wanted{"partition=" + lower(narrow(target_root.substr(0, 2)))};
        wchar_t device[MAX_PATH]{};
        if (QueryDosDeviceW(target_root.substr(0, 2).c_str(), device, MAX_PATH)) wanted.push_back("partition=" + lower(narrow(device)));
        std::vector<std::string> ids;
        for (const auto& e : osloaders(store)) {
            for (const auto& line : e.lines) {
                if (line.rfind("device", 0) != 0 || line.size() < 7 || (line[6] != ' ' && line[6] != '\t')) continue;   // not osdevice etc.
                auto value = line.substr(6);
                value.erase(0, value.find_first_not_of(" \t"));
                while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
                if (std::find(wanted.begin(), wanted.end(), lower(value)) != wanted.end()) ids.push_back(e.id);
                break;
            }
        }
        if (ids.empty()) throw std::runtime_error("BCD 中没有指向目标分区 " + narrow(target_root.substr(0, 2)) + " 的启动项");
        const auto bcdedit = system_dir() + L"bcdedit.exe";
        for (const auto& id : ids) {
            const auto set = L"/store \"" + store + L"\" /set " + widen(id);
            if (!name.empty()) {
                const auto r = run_tool(bcdedit, set + L" description \"" + name + L"\"", 60 * 1000);
                if (r.exit_code != 0) throw std::runtime_error("bcdedit 改名 " + id + " 失败：" + r.output);
            }
            if (!locale.empty()) {
                const auto r = run_tool(bcdedit, set + L" locale " + widen(locale), 60 * 1000);
                if (r.exit_code != 0) throw std::runtime_error("bcdedit 设置语言 " + id + " 失败：" + r.output);
            }
        }
        if (!locale.empty()) {
            const auto r = run_tool(bcdedit, L"/store \"" + store + L"\" /set {bootmgr} locale " + widen(locale), 60 * 1000);
            if (r.exit_code != 0) throw std::runtime_error("bcdedit 设置启动管理器语言失败：" + r.output);
        }
        return static_cast<int>(ids.size());
    }

    // Does a "device" value of the BCD point at this root? bcdedit prints "partition=T:" while the
    // partition has that letter and the NT device path otherwise; RAM disks print "ramdisk=[T:]\\...".
    static bool points_at(const std::string& value, const std::wstring& root) {
        const auto v = lower(value);
        std::vector<std::string> names{lower(narrow(root.substr(0, 2)))};
        wchar_t device[MAX_PATH]{};
        if (QueryDosDeviceW(root.substr(0, 2).c_str(), device, MAX_PATH)) names.push_back(lower(narrow(device)));
        for (const auto& n : names) if (v == "partition=" + n || v.rfind("ramdisk=[" + n + "]", 0) == 0) return true;
        return false;
    }

    static ProcessResult bcd(const std::wstring& store, const std::wstring& args) {
        return run_tool(system_dir() + L"bcdedit.exe", L"/store \"" + store + L"\" " + args, 60 * 1000);
    }

    unsigned long long clear_files(const std::wstring& root, const std::vector<std::wstring>& keep, const std::wstring& label,
                                   const std::function<void(unsigned long long)>& progress) override {
        const auto n = empty_volume(root, keep, progress);
        if (!SetVolumeLabelW(root.c_str(), label.c_str())) fail("设置卷标");
        return n;
    }

    static void remove_folder(const std::wstring& folder) {
        const DWORD a = GetFileAttributesW(folder.c_str());
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || (a & FILE_ATTRIBUTE_REPARSE_POINT)) return;
        empty_folder(folder, {}, [](unsigned long long) {});
        RemoveDirectoryW(folder.c_str());
    }

    void remove_work_files(const std::wstring& root, bool all) override {
        for (const wchar_t* name : {L"JY\\pe", L"JY\\staging", L"JY\\scratch"}) {
            remove_folder(root + name);
            if (!all) break;
        }
    }

    int remove_target_entries(const std::wstring& boot_root, const std::string& firmware, const std::wstring& target_root) override {
        const auto store = bcd_store(boot_root, firmware);
        int removed = 0;
        for (const auto& e : osloaders(store)) {
            bool ours = false;
            for (const auto& line : e.lines) {
                if (line.rfind("device", 0) != 0 || line.size() < 7 || (line[6] != ' ' && line[6] != '\t')) continue;
                const auto from = line.find_first_not_of(" \t", 6);
                if (from == std::string::npos) break;
                const auto value = line.substr(from, line.find_last_not_of(" \t") - from + 1);
                // With a single partition our own armed entry points at the target as well. It must
                // stay until the install is finished, or a power cut would have nowhere to go.
                ours = points_at(value, target_root) && lower(value).find("\\jy\\pe\\boot.wim") == std::string::npos;
                break;
            }
            if (!ours) continue;
            const auto r = bcd(store, L"/delete " + widen(e.id) + L" /cleanup");
            if (r.exit_code != 0) throw std::runtime_error("bcdedit 删除 " + e.id + " 失败：" + r.output);
            ++removed;
        }
        return removed;
    }

    void build_pe(const PeImage& pe, const Progress& progress) override {
        HMODULE wim = LoadLibraryExW(L"wimgapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!wim) fail("加载 System32\\wimgapi.dll");
        struct Unload { HMODULE m; ~Unload() { FreeLibrary(m); } } unload{wim};
        auto get = [&](const char* name) {
            auto f = GetProcAddress(wim, name);
            if (!f) throw std::runtime_error(std::string("wimgapi.dll 缺少 ") + name);
            return reinterpret_cast<void (*)()>(f);
        };
        const auto create = reinterpret_cast<WIMCreateFileFn>(get("WIMCreateFile"));
        const auto set_temp = reinterpret_cast<WIMSetTemporaryPathFn>(get("WIMSetTemporaryPath"));
        const auto load = reinterpret_cast<WIMLoadImageFn>(get("WIMLoadImage"));
        const auto close = reinterpret_cast<WIMCloseHandleFn>(get("WIMCloseHandle"));
        const auto reg = reinterpret_cast<WIMRegisterMessageCallbackFn>(get("WIMRegisterMessageCallback"));
        const auto unreg = reinterpret_cast<WIMUnregisterMessageCallbackFn>(get("WIMUnregisterMessageCallback"));
        const auto export_image = reinterpret_cast<WIMExportImageFn>(get("WIMExportImage"));
        const auto set_boot = reinterpret_cast<WIMSetBootImageFn>(get("WIMSetBootImage"));
        const auto mount = reinterpret_cast<WIMMountImageFn>(get("WIMMountImage"));
        const auto unmount = reinterpret_cast<WIMUnmountImageFn>(get("WIMUnmountImage"));

        enable_privileges();
        // The image is started from RAM; refuse early when that cannot work.
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof memory;
        const auto source_size = file_size(pe.source);
        if (GlobalMemoryStatusEx(&memory) && memory.ullTotalPhys < source_size + (1ULL << 30))
            throw std::runtime_error("内存不足：安装环境需要约 " + std::to_string((source_size >> 20) + 1024) + " MB");

        const auto scratch = pe.directory + L"scratch\\";
        make_parent_dirs(scratch);
        std::wstring target = pe.directory + L"boot.wim", temp = pe.directory + L"scratch";
        std::wstring folder = pe.directory + L"mount-" + std::to_wstring(GetTickCount64());
        DeleteFileW(target.c_str());

        // Copy just the one image. The ISO's file is opened read-only and never changed.
        {
            struct Wim { WIMCloseHandleFn c; HANDLE h; ~Wim() { if (h) c(h); } };
            BYTE header[208]{};
            DWORD got{}, created{};
            {
                Handle f(CreateFileW(pe.source.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
                if (f.get() == INVALID_HANDLE_VALUE || !ReadFile(f.get(), header, sizeof header, &got, nullptr) || got != sizeof header)
                    fail("读取 boot.wim");
            }
            DWORD flags{};
            std::memcpy(&flags, header + 16, 4);
            const DWORD compression = flags & 0x40000 ? 2 : flags & 0x20000 ? 1 : 0;   // LZX, XPRESS, none: same as the source
            Wim in{close, create(pe.source.c_str(), GENERIC_READ, OPEN_EXISTING, wim_open_flags(pe.source), 0, &created)};
            if (!in.h || !set_temp(in.h, temp.c_str())) fail("打开 boot.wim");
            Wim out{close, create(target.c_str(), GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS, 0, compression, &created)};
            if (!out.h || !set_temp(out.h, temp.c_str())) fail("创建安装环境");
            const auto callback = reinterpret_cast<FARPROC>(reinterpret_cast<void (*)()>(&wim_callback));
            if (reg(in.h, callback, const_cast<Progress*>(&progress)) == static_cast<DWORD>(-1)) fail("注册 WIM 进度回调");
            struct Unregister { WIMUnregisterMessageCallbackFn u; HANDLE h; FARPROC cb; ~Unregister() { u(h, cb); } } unregister{unreg, in.h, callback};
            Wim image{close, load(in.h, pe.index)};
            if (!image.h || !export_image(image.h, out.h, 0)) fail("复制安装环境");
            if (!set_boot(out.h, 1)) fail("设置启动镜像");
        }

        if (!CreateDirectoryW(folder.c_str(), nullptr)) fail("创建挂载目录");
        if (!mount(folder.data(), target.data(), 1, temp.data())) {
            const auto error = GetLastError();
            RemoveDirectoryW(folder.c_str());
            fail("挂载安装环境", error);
        }
        std::string problem;
        try {
            const auto root = folder + L"\\";
            if (!file_exists(root + L"Windows\\System32\\winpeshl.exe") || !file_exists(root + L"Windows\\System32\\bcdboot.exe") ||
                !file_exists(root + L"Windows\\System32\\wimgapi.dll"))
                throw std::runtime_error("这个 boot.wim 缺少安装需要的程序");
            if (pe.needs_dism && (!file_exists(root + L"Windows\\System32\\Dism.exe") || !file_exists(root + L"Windows\\System32\\Dism\\DmiProvider.dll")))
                throw std::runtime_error("这个 ISO 的安装环境不能装驱动，请取消带上驱动");
            for (const auto& [from, to] : pe.files) {
                make_parent_dirs(root + to);
                if (!CopyFileW(from.c_str(), (root + to).c_str(), FALSE)) fail("放入 " + narrow(to));
            }
            for (const auto& [to, content] : pe.texts) {
                make_parent_dirs(root + to);
                SetFileAttributesW((root + to).c_str(), FILE_ATTRIBUTE_NORMAL);
                Handle f(CreateFileW((root + to).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
                DWORD written{};
                if (f.get() == INVALID_HANDLE_VALUE ||
                    !WriteFile(f.get(), content.data(), static_cast<DWORD>(content.size()), &written, nullptr) || written != content.size())
                    fail("写入 " + narrow(to));
            }
            if (!pe.system_values.empty()) write_offline_registry(root + L"Windows\\System32\\config\\SYSTEM", pe.system_values);
        } catch (const std::exception& e) { problem = e.what(); }
        // Commit only a complete image. A virus scanner may still hold a file for a moment.
        BOOL done = FALSE;
        DWORD error = 0;
        for (int i = 0; i < 10 && !done; ++i) {
            if (i) Sleep(1000);
            done = unmount(folder.data(), target.data(), 1, problem.empty());
            error = GetLastError();
        }
        RemoveDirectoryW(folder.c_str());
        RemoveDirectoryW(temp.c_str());
        if (!problem.empty()) { DeleteFileW(target.c_str()); throw std::runtime_error(problem); }
        if (!done) fail("保存安装环境", error);
        progress(100);
    }

    void create_pe_entry(const std::wstring& boot_root, const std::string& firmware, const std::wstring& image_root,
                         const std::string& loader_id, const std::string& device_id) override {
        const auto store = bcd_store(boot_root, firmware);
        const auto loader = widen(loader_id), device = widen(device_id), drive = image_root.substr(0, 2);
        const auto ram = L"ramdisk=[" + drive + L"]\\JY\\pe\\boot.wim," + device;
        for (const auto& args : {
                 L"/create " + device + L" /d \"JY installer RAM disk\" /device",
                 L"/set " + device + L" ramdisksdidevice partition=" + drive,
                 L"/set " + device + L" ramdisksdipath \\JY\\pe\\boot.sdi",
                 L"/create " + loader + L" /d \"JY System Installer\" /application osloader",
                 L"/set " + loader + L" device " + ram,
                 L"/set " + loader + L" osdevice " + ram,
                 L"/set " + loader + L" path \\Windows\\System32\\Boot\\winload." + (firmware == "uefi" ? L"efi" : L"exe"),
                 L"/set " + loader + L" systemroot \\Windows",
                 L"/set " + loader + L" detecthal yes",
                 L"/set " + loader + L" winpe yes"}) {
            const auto r = bcd(store, args);
            if (r.exit_code != 0) throw std::runtime_error("bcdedit " + narrow(args) + " 失败：" + r.output);
        }
    }

    void arm_pe_entry(const std::wstring& boot_root, const std::string& firmware, const std::string& loader_id) override {
        const auto r = bcd(bcd_store(boot_root, firmware), L"/set {bootmgr} bootsequence " + widen(loader_id));
        if (r.exit_code != 0) throw std::runtime_error("bcdedit 设置下次启动失败：" + r.output);
    }

    void remove_pe_entry(const std::wstring& boot_root, const std::string& firmware, const std::string& loader_id,
                         const std::string& device_id) override {
        const auto store = bcd_store(boot_root, firmware);
        auto listed = [&] { const auto r = bcd(store, L"/enum all /v"); return lower(r.output); };
        const auto before = listed();
        bcd(store, L"/deletevalue {bootmgr} bootsequence");   // fails harmlessly once it was used
        for (const auto& id : {loader_id, device_id})
            if (before.find(lower(id)) != std::string::npos) bcd(store, L"/delete " + widen(id) + L" /cleanup");
        const auto after = listed();
        if (after.find(lower(loader_id)) != std::string::npos || after.find(lower(device_id)) != std::string::npos)
            throw std::runtime_error("临时启动项仍在启动配置里");
    }

private:
    // The volume follows a changed partition table with a delay. The engine judges the result.
    void settle(const std::function<bool(const Partition&)>& changed) {
        for (int i = 0; i < 60; ++i) {
            for (const auto& p : inventory()) if (changed(p) && !p.volume.empty()) return;
            Sleep(500);
        }
    }
    std::vector<std::wstring> temporary_letters_;
    std::map<std::wstring, HANDLE> isos_;   // attached ISO path -> virtual disk handle
};

}  // namespace

std::unique_ptr<System> make_windows_system() { return std::make_unique<WinSystem>(); }

}  // namespace jy
