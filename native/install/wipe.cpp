#include "wipe.h"
#include <windows.h>
#include <winioctl.h>
#include <algorithm>
#include <cwctype>
#include <stdexcept>
#include <vector>
#include "text.h"

namespace jy {
namespace {

struct Entry { std::wstring name; DWORD attributes, tag; };

struct File {
    HANDLE h;
    // Backup semantics: with the backup/restore privileges, ownership and permissions of the old
    // system do not matter. Open-reparse-point: always the entry itself, never what it links to.
    File(const std::wstring& path, DWORD access)
        : h(CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)) {}
    ~File() { if (ok()) CloseHandle(h); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
};

class Wiper {
public:
    explicit Wiper(const WipeProgress& progress) : progress_(progress) {}

    // Reads the whole listing first: deleting while enumerating can skip entries.
    bool list(const std::wstring& folder, std::vector<Entry>& out) {
        File f(folder, FILE_LIST_DIRECTORY | SYNCHRONIZE);
        if (!f.ok()) return note(folder);
        std::vector<LONGLONG> buffer(8192);   // 64 KiB, aligned for the structures
        for (auto what = FileIdBothDirectoryRestartInfo;; what = FileIdBothDirectoryInfo) {
            if (!GetFileInformationByHandleEx(f.h, what, buffer.data(), static_cast<DWORD>(buffer.size() * sizeof(LONGLONG))))
                return GetLastError() == ERROR_NO_MORE_FILES || note(folder);
            const auto* p = reinterpret_cast<const BYTE*>(buffer.data());
            for (;;) {
                const auto* e = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(p);
                std::wstring name(e->FileName, e->FileNameLength / sizeof(wchar_t));
                // For reparse points the EaSize field carries the tag.
                if (name != L"." && name != L"..")
                    out.push_back({std::move(name), e->FileAttributes, e->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ? e->EaSize : 0});
                if (!e->NextEntryOffset) break;
                p += e->NextEntryOffset;
            }
        }
    }

    void remove(const std::wstring& path, const Entry& e) {
        const bool reparse = (e.attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        // "Name surrogate" tags stand for something elsewhere: symbolic links, junctions, mounted
        // folders. Never look inside. Others (OneDrive, app execution aliases) are the thing itself.
        if ((e.attributes & FILE_ATTRIBUTE_DIRECTORY) && !(reparse && IsReparseTagNameSurrogate(e.tag))) {
            if (reparse && !strip_reparse(path, e.tag)) { note(path); return; }
            std::vector<Entry> children;
            list(path, children);
            for (const auto& c : children) remove(path + L"\\" + c.name, c);
        }
        File f(path, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE);
        if (!f.ok() || !dispose(f.h)) { note(path); return; }
        if (++deleted % 20000 == 0) progress_(deleted);
    }

    unsigned long long deleted = 0, failed = 0;
    std::string first_failure;

private:
    bool note(const std::wstring& path) {
        const DWORD error = GetLastError();
        if (!failed++) first_failure = narrow(path) + "（Windows 错误 " + std::to_string(error) + "）";
        return false;
    }

    // Without its filter driver (WinPE has none for OneDrive) nothing below such a folder can be
    // opened by path. Turned into a plain folder it can.
    static bool strip_reparse(const std::wstring& path, DWORD tag) {
        File f(path, GENERIC_WRITE);
        struct { DWORD tag; WORD length, reserved; } header{tag, 0, 0};
        DWORD got{};
        return f.ok() && DeviceIoControl(f.h, FSCTL_DELETE_REPARSE_POINT, &header, sizeof header, nullptr, 0, &got, nullptr);
    }

    static bool dispose(HANDLE h) {
        // FILE_DISPOSITION_INFO_EX: delete | POSIX semantics (gone at once) | ignore read-only.
        DWORD flags = 0x1 | 0x2 | 0x10;
        if (SetFileInformationByHandle(h, static_cast<FILE_INFO_BY_HANDLE_CLASS>(21), &flags, sizeof flags)) return true;
        const DWORD error = GetLastError();
        if (error == ERROR_DIR_NOT_EMPTY) return false;
        FILE_BASIC_INFO basic{};
        basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        SetFileInformationByHandle(h, FileBasicInfo, &basic, sizeof basic);
        FILE_DISPOSITION_INFO info{};
        info.DeleteFile = TRUE;
        return SetFileInformationByHandle(h, FileDispositionInfo, &info, sizeof info) != 0;
    }

    const WipeProgress& progress_;
};

void enable(const wchar_t* privilege) {
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (LookupPrivilegeValueW(nullptr, privilege, &tp.Privileges[0].Luid)) AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr);
    CloseHandle(token);
}

}  // namespace

unsigned long long empty_folder(const std::wstring& folder, const std::vector<std::wstring>& keep, const WipeProgress& progress) {
    enable(SE_BACKUP_NAME);
    enable(SE_RESTORE_NAME);
    // \\?\ takes names literally: long paths, trailing dots and spaces.
    std::wstring base = folder.rfind(L"\\\\?\\", 0) == 0 ? folder : L"\\\\?\\" + folder;
    if (base.back() != L'\\') base += L'\\';
    Wiper w(progress);
    std::vector<Entry> entries;
    if (!w.list(base, entries)) throw std::runtime_error("无法读取 " + w.first_failure);
    for (const auto& e : entries) {
        if (std::any_of(keep.begin(), keep.end(), [&](const std::wstring& k) { return _wcsicmp(e.name.c_str(), k.c_str()) == 0; })) continue;
        if (_wcsicmp(e.name.c_str(), L"System Volume Information") == 0) {
            // Windows keeps or recreates this one on every NTFS volume, a fresh one too.
            Wiper tolerant(progress);
            tolerant.remove(base + e.name, e);
            w.deleted += tolerant.deleted;
            continue;
        }
        w.remove(base + e.name, e);
    }
    if (w.failed) throw std::runtime_error("有 " + std::to_string(w.failed) + " 项删不掉，例如 " + w.first_failure);
    return w.deleted;
}

unsigned long long empty_volume(const std::wstring& root, const std::vector<std::wstring>& keep, const WipeProgress& progress) {
    if (root.size() != 3 || root[1] != L':' || root[2] != L'\\') throw std::runtime_error("清空需要盘符根目录");
    wchar_t windows[MAX_PATH]{};
    if (!GetWindowsDirectoryW(windows, MAX_PATH) || towupper(windows[0]) == towupper(root[0]))
        throw std::runtime_error("拒绝清空正在运行的系统所在分区");
    if (keep.empty() || keep[0].empty() || keep[0].find_first_of(L"\\/:*?") != std::wstring::npos) throw std::runtime_error("清空时必须指定要保留的文件夹");
    const DWORD a = GetFileAttributesW((root + keep[0]).c_str());
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || (a & FILE_ATTRIBUTE_REPARSE_POINT))
        throw std::runtime_error("找不到要保留的文件夹 " + narrow(root + keep[0]));
    return empty_folder(root, keep, progress);
}

}  // namespace jy
