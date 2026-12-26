#include "portable_disk.h"
#include <windows.h>
#include <winioctl.h>
#include <objbase.h>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <functional>
#include <memory>
#include <stdexcept>
#include <vector>
#include "text.h"

namespace jy {
namespace {

struct Close { void operator()(void* h) const { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); } };
using Handle = std::unique_ptr<void, Close>;

// Not in every SDK header set.
constexpr DWORD kGetDiskAttributes = CTL_CODE(IOCTL_DISK_BASE, 0x003c, METHOD_BUFFERED, FILE_ANY_ACCESS);
struct DiskAttributes { DWORD version, reserved; DWORDLONG attributes; };
constexpr DWORDLONG kNoDriveLetter = 0x8000000000000000ULL;

[[noreturn]] void fail(const std::string& what, DWORD code = GetLastError()) {
    throw std::runtime_error(what + "失败（Windows 错误 " + std::to_string(code) + "）");
}

std::string guid_text(const GUID& guid) {
    wchar_t text[40]{};
    StringFromGUID2(guid, text, 40);
    return narrow(text);
}

std::string trimmed(const BYTE* base, DWORD size, DWORD offset) {
    if (offset == 0 || offset >= size) return {};
    std::string s(reinterpret_cast<const char*>(base) + offset, strnlen(reinterpret_cast<const char*>(base) + offset, size - offset));
    for (auto& c : s) if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7E) c = ' ';
    const auto b = s.find_first_not_of(' ');
    return b == std::string::npos ? std::string() : s.substr(b, s.find_last_not_of(' ') - b + 1);
}

bool control(HANDLE h, DWORD code, const void* in = nullptr, DWORD in_size = 0) {
    DWORD bytes{};
    return DeviceIoControl(h, code, const_cast<void*>(in), in_size, nullptr, 0, &bytes, nullptr) != FALSE;
}

// Everything on the disk that Windows has a volume for, opened and locked for ourselves alone.
struct Volumes {
    std::vector<Handle> locked;
    explicit Volumes(unsigned long disk) {
        wchar_t name[MAX_PATH]{};
        const HANDLE find = FindFirstVolumeW(name, MAX_PATH);
        if (find == INVALID_HANDLE_VALUE) throw NothingWritten("读不到卷的列表");
        struct End { HANDLE h; ~End() { FindVolumeClose(h); } } end{find};
        do {
            std::wstring volume = name;
            if (volume.empty()) continue;
            volume.pop_back();
            const Handle query(CreateFileW(volume.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
            if (query.get() == INVALID_HANDLE_VALUE) continue;
            alignas(VOLUME_DISK_EXTENTS) BYTE buf[4096]{};
            DWORD bytes{};
            if (!DeviceIoControl(query.get(), IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, buf, sizeof buf, &bytes, nullptr)) continue;
            const auto* extents = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(buf);
            bool here = false, elsewhere = false;
            for (DWORD i = 0; i < extents->NumberOfDiskExtents; ++i) (extents->Extents[i].DiskNumber == disk ? here : elsewhere) = true;
            if (!here) continue;
            if (elsewhere) throw NothingWritten("移动硬盘上有跨越多块硬盘的卷，不能清空");
            lock(volume);
        } while (FindNextVolumeW(find, name, MAX_PATH));
    }
private:
    void lock(const std::wstring& volume) {
        wchar_t letters[64]{};
        DWORD needed{};
        GetVolumePathNamesForVolumeNameW((volume + L"\\").c_str(), letters, 64, &needed);
        const auto where = letters[0] ? narrow(std::wstring(letters, wcsnlen(letters, 2))) : std::string("移动硬盘");
        for (int attempt = 0; attempt < 10; ++attempt) {   // a virus scanner or the search indexer may need a moment
            if (attempt) Sleep(1000);
            Handle h(CreateFileW(volume.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
            if (h.get() == INVALID_HANDLE_VALUE) continue;
            if (!control(h.get(), FSCTL_LOCK_VOLUME)) continue;
            locked.push_back(std::move(h));
            return;
        }
        throw NothingWritten("有程序正在使用 " + where + "。请关闭打开着的文件和文件夹窗口，再重新演练");
    }
};

Handle open_disk(unsigned long number) {
    return Handle(CreateFileW((L"\\\\.\\PhysicalDrive" + std::to_wstring(number)).c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
}

void clear_range(HANDLE disk, unsigned long long offset) {
    static const std::vector<BYTE> zeros(1 << 20);
    LARGE_INTEGER at{};
    at.QuadPart = static_cast<LONGLONG>(offset);
    DWORD written{};
    if (!SetFilePointerEx(disk, at, nullptr, FILE_BEGIN) ||
        !WriteFile(disk, zeros.data(), static_cast<DWORD>(zeros.size()), &written, nullptr) || written != zeros.size()) fail("清除旧数据");
}

}  // namespace

bool describe_disk(void* handle, Disk& d) {
    d = {};
    DWORD bytes{};
    STORAGE_DEVICE_NUMBER number{};
    alignas(DISK_GEOMETRY_EX) BYTE geometry[1024]{};
    if (!DeviceIoControl(handle, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &number, sizeof number, &bytes, nullptr)) return false;
    if (!DeviceIoControl(handle, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0, geometry, sizeof geometry, &bytes, nullptr)) return false;
    d.number = number.DeviceNumber;
    d.size = static_cast<unsigned long long>(reinterpret_cast<const DISK_GEOMETRY_EX*>(geometry)->DiskSize.QuadPart);

    STORAGE_PROPERTY_QUERY query{StorageDeviceProperty, PropertyStandardQuery, {}};
    alignas(STORAGE_DEVICE_DESCRIPTOR) BYTE about[4096]{};
    if (DeviceIoControl(handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof query, about, sizeof about, &bytes, nullptr)) {
        const auto* a = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(about);
        d.usb = a->BusType == BusTypeUsb;
        d.removable = a->RemovableMedia != FALSE;
        const auto vendor = trimmed(about, bytes, a->VendorIdOffset), product = trimmed(about, bytes, a->ProductIdOffset);
        d.model = vendor + (vendor.empty() || product.empty() ? "" : " ") + product;
        d.serial = trimmed(about, bytes, a->SerialNumberOffset);
    }
    DiskAttributes attributes{};
    if (DeviceIoControl(handle, kGetDiskAttributes, nullptr, 0, &attributes, sizeof attributes, &bytes, nullptr)) {
        d.offline = attributes.attributes & 1;
        d.read_only = attributes.attributes & 2;
    }
    if (!control(handle, IOCTL_DISK_IS_WRITABLE) && GetLastError() == ERROR_WRITE_PROTECT) d.read_only = true;

    d.style = "RAW";
    std::vector<BYTE> layout(64 * 1024);
    if (DeviceIoControl(handle, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, nullptr, 0, layout.data(), static_cast<DWORD>(layout.size()), &bytes, nullptr) &&
        bytes >= offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry)) {
        const auto* l = reinterpret_cast<const DRIVE_LAYOUT_INFORMATION_EX*>(layout.data());
        if (l->PartitionStyle == PARTITION_STYLE_GPT) { d.style = "GPT"; d.id = guid_text(l->Gpt.DiskId); }
        if (l->PartitionStyle == PARTITION_STYLE_MBR) { d.style = "MBR"; d.id = std::to_string(l->Mbr.Signature); }
    }
    return true;
}

std::string rebuild_disk_as(const Disk& expected, const PortableLayout& layout) {
    if (layout.system_length == 0 || layout.system_offset + layout.system_length >= expected.size) throw NothingWritten("分区方案无效");
    const auto disk = open_disk(expected.number);
    if (disk.get() == INVALID_HANDLE_VALUE) throw NothingWritten("打不开移动硬盘（Windows 错误 " + std::to_string(GetLastError()) + "），需要管理员权限");
    // Through this very handle, so what is compared is what is written to.
    Disk now;
    if (!describe_disk(disk.get(), now) || token(now) != token(expected) || !now.usb || now.offline || now.read_only)
        throw NothingWritten("移动硬盘与之前看到的不一致");
    GUID disk_id{}, boot_id{}, system_id{};
    if (FAILED(CoCreateGuid(&disk_id)) || FAILED(CoCreateGuid(&boot_id)) || FAILED(CoCreateGuid(&system_id))) throw NothingWritten("生成硬盘标识失败");
    const Volumes volumes(expected.number);
    for (const auto& v : volumes.locked) control(v.get(), FSCTL_DISMOUNT_VOLUME);
    // ---- from here on the old contents are gone ----
    // The new table replaces the old one directly. Windows shows a removable disk without partitions as one
    // big drive, and Explorer would ask to format that.
    // An old file system or BitLocker header right where a new partition starts would come back to life with it.
    for (const auto offset : {0ULL, layout.boot_offset, layout.system_offset}) clear_range(disk.get(), offset);

    CREATE_DISK create{};
    create.PartitionStyle = PARTITION_STYLE_GPT;
    create.Gpt.DiskId = disk_id;
    create.Gpt.MaxPartitionCount = 128;
    if (!control(disk.get(), IOCTL_DISK_CREATE_DISK, &create, sizeof create)) fail("新建分区表");

    std::vector<BYTE> buf(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry) + 2 * sizeof(PARTITION_INFORMATION_EX));
    auto* l = reinterpret_cast<DRIVE_LAYOUT_INFORMATION_EX*>(buf.data());
    l->PartitionStyle = PARTITION_STYLE_GPT;
    l->PartitionCount = 2;
    l->Gpt.DiskId = disk_id;
    l->Gpt.MaxPartitionCount = 128;
    const auto entry = [&](int i, unsigned long long offset, unsigned long long length, const char* type, const GUID& id, const wchar_t* name) {
        auto& p = l->PartitionEntry[i];
        p.PartitionStyle = PARTITION_STYLE_GPT;
        p.StartingOffset.QuadPart = static_cast<LONGLONG>(offset);
        p.PartitionLength.QuadPart = static_cast<LONGLONG>(length);
        p.PartitionNumber = static_cast<DWORD>(i + 1);
        p.RewritePartition = TRUE;
        CLSIDFromString(widen(type).c_str(), &p.Gpt.PartitionType);
        p.Gpt.PartitionId = id;
        // No drive letter: Explorer would ask to format it before the installer gets to that. A removable
        // disk gets one all the same, unless it is an EFI partition, so both are one until they are formatted.
        p.Gpt.Attributes = kNoDriveLetter;
        wcsncpy(p.Gpt.Name, name, 35);
    };
    entry(0, layout.boot_offset, layout.boot_length, kGptEsp, boot_id, L"EFI system partition");
    entry(1, layout.system_offset, layout.system_length, kGptEsp, system_id, L"Basic data partition");
    if (!control(disk.get(), IOCTL_DISK_SET_DRIVE_LAYOUT_EX, buf.data(), static_cast<DWORD>(buf.size()))) fail("新建分区");
    if (!control(disk.get(), IOCTL_DISK_UPDATE_PROPERTIES)) fail("新建分区");
    if (!FlushFileBuffers(disk.get())) fail("把分区表写入硬盘");
    return guid_text(disk_id);
}

namespace {

// Flushes the partition and changes its entry in the partition table.
void change_entry(const Partition& p, const std::function<void(PARTITION_INFORMATION_GPT&)>& change) {
    const Handle volume(CreateFileW(p.volume.substr(0, p.volume.size() - 1).c_str(), GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
    if (volume.get() == INVALID_HANDLE_VALUE || !FlushFileBuffers(volume.get())) fail("把数据写入移动硬盘");
    PARTITION_INFORMATION_EX now{};
    DWORD bytes{};
    if (!DeviceIoControl(volume.get(), IOCTL_DISK_GET_PARTITION_INFO_EX, nullptr, 0, &now, sizeof now, &bytes, nullptr) ||
        now.PartitionStyle != PARTITION_STYLE_GPT) fail("读取分区属性");
    SET_PARTITION_INFORMATION_EX next{};
    next.PartitionStyle = PARTITION_STYLE_GPT;
    next.Gpt = now.Gpt;
    change(next.Gpt);
    if (!control(volume.get(), IOCTL_DISK_SET_PARTITION_INFO_EX, &next, sizeof next)) fail("修改分区属性");
    const auto disk = open_disk(p.disk);
    if (disk.get() == INVALID_HANDLE_VALUE || !FlushFileBuffers(disk.get())) fail("把数据写入移动硬盘");
}

}  // namespace

void reveal_partition_of(const Partition& p) {
    change_entry(p, [](PARTITION_INFORMATION_GPT& e) { CLSIDFromString(widen(kGptBasicData).c_str(), &e.PartitionType); });
}

void release_partition_of(const Partition& p) {
    change_entry(p, [](PARTITION_INFORMATION_GPT& e) { e.Attributes &= ~kNoDriveLetter; });
}

}  // namespace jy
