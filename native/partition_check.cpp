#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <objbase.h>
#include <algorithm>
#include <cstddef>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#include "common/jy_identity.h"

// Only query controls are used. Both disk and volume handles request zero access.
namespace {
// Identity format and matching are shared with jy_install.
using jy::Partition;
using jy::token;
using jy::resolve;
using Status = jy::Match;
[[noreturn]] void fail(const char* operation) {
    const auto code = GetLastError();
    throw std::runtime_error(std::string(operation) + " failed (Windows " + std::to_string(code) + ")");
}
struct Close { void operator()(void* h) const { CloseHandle(h); } };
using Handle = std::unique_ptr<void, Close>;
Handle open_query(const wchar_t* path) {
    auto h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) fail("Open query handle");
    return Handle(h);
}
std::string guid_text(const GUID& guid) {
    wchar_t text[40]{};
    if (IsEqualGUID(guid, GUID{}) || !StringFromGUID2(guid, text, 40)) return {};
    std::wstring w(text);
    return {w.begin(), w.end()};
}
void inspect_disk(HANDLE disk, std::vector<Partition>& out) {
    STORAGE_DEVICE_NUMBER device{};
    DWORD bytes{};
    if (!DeviceIoControl(disk, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &device, sizeof device, &bytes, nullptr))
        fail("Query disk number");
    std::vector<BYTE> buf(4096);
    while (!DeviceIoControl(disk, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, nullptr, 0, buf.data(),
                            static_cast<DWORD>(buf.size()), &bytes, nullptr)) {
        const auto err = GetLastError();
        if (err == ERROR_NOT_READY || err == ERROR_NO_MEDIA_IN_DRIVE) return;
        if (err != ERROR_INSUFFICIENT_BUFFER && err != ERROR_MORE_DATA) fail("Query partition layout");
        if (buf.size() >= 16 * 1024 * 1024) throw std::runtime_error("Unexpectedly large layout");
        buf.resize(buf.size() * 2);
    }
    const auto header = offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry);
    const auto* layout = reinterpret_cast<const DRIVE_LAYOUT_INFORMATION_EX*>(buf.data());
    if (bytes < header || layout->PartitionCount > (bytes - header) / sizeof(PARTITION_INFORMATION_EX))
        throw std::runtime_error("Incomplete disk layout");
    for (DWORD i = 0; i < layout->PartitionCount; ++i) {
        const auto& p = layout->PartitionEntry[i];
        if (!p.PartitionNumber || p.PartitionLength.QuadPart <= 0 || p.StartingOffset.QuadPart < 0) continue;
        std::string id;
        if (layout->PartitionStyle == PARTITION_STYLE_GPT && p.PartitionStyle == PARTITION_STYLE_GPT) {
            const auto d = guid_text(layout->Gpt.DiskId), g = guid_text(p.Gpt.PartitionId);
            if (d.empty() || g.empty()) continue;
            id = "JY1/GPT/" + d + "/" + g;
        } else if (layout->PartitionStyle == PARTITION_STYLE_MBR && p.PartitionStyle == PARTITION_STYLE_MBR) {
            if (!layout->Mbr.Signature || !p.Mbr.PartitionType || IsContainerPartition(p.Mbr.PartitionType)) continue;
            id = "JY1/MBR/" + std::to_string(layout->Mbr.Signature) + "/" + std::to_string(p.StartingOffset.QuadPart);
        } else continue;
        out.push_back({id, p.StartingOffset.QuadPart, p.PartitionLength.QuadPart, device.DeviceNumber, p.PartitionNumber});
    }
}
struct DeviceList {
    HDEVINFO h;
    ~DeviceList() { SetupDiDestroyDeviceInfoList(h); }
};
std::vector<Partition> inventory() {
    const GUID disk_class{0x53f56307,0xb6bf,0x11d0,{0x94,0xf2,0x00,0xa0,0xc9,0x1e,0xfb,0x8b}};
    DeviceList devices{SetupDiGetClassDevsW(&disk_class, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE)};
    if (devices.h == INVALID_HANDLE_VALUE) fail("Enumerate disks");
    std::vector<Partition> parts;
    for (DWORD i = 0;; ++i) {
        SP_DEVICE_INTERFACE_DATA iface{};
        iface.cbSize = sizeof iface;
        if (!SetupDiEnumDeviceInterfaces(devices.h, nullptr, &disk_class, i, &iface)) {
            if (GetLastError() == ERROR_NO_MORE_ITEMS) break;
            fail("Read disk interface");
        }
        DWORD size{};
        SetupDiGetDeviceInterfaceDetailW(devices.h, &iface, nullptr, 0, &size, nullptr);
        if (size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) fail("Read disk interface size");
        std::vector<BYTE> buf(size);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        detail->cbSize = sizeof *detail;
        if (!SetupDiGetDeviceInterfaceDetailW(devices.h, &iface, detail, size, nullptr, nullptr)) fail("Read disk path");
        auto disk = open_query(detail->DevicePath);
        inspect_disk(disk.get(), parts);
    }
    return parts;
}
int capture(const std::string& drive) {
    if (drive.size() != 2 || drive[1] != ':' || !((drive[0] >= 'A' && drive[0] <= 'Z') || (drive[0] >= 'a' && drive[0] <= 'z')))
        throw std::runtime_error("Expected a volume letter, e.g. D:");
    std::wstring path = LR"(\\.\)";
    path.append(drive.begin(), drive.end());
    auto volume = open_query(path.c_str());
    VOLUME_DISK_EXTENTS ext{};
    DWORD bytes{};
    if (!DeviceIoControl(volume.get(), IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, &ext, sizeof ext, &bytes, nullptr))
        fail("Query single volume extent");
    if (ext.NumberOfDiskExtents != 1 || bytes < sizeof ext) throw std::runtime_error("Expected one complete volume extent");
    const auto parts = inventory();
    const auto& e = ext.Extents[0];
    const Partition* found = nullptr;
    for (const auto& p : parts) {
        if (p.disk != e.DiskNumber || p.offset != e.StartingOffset.QuadPart || p.length != e.ExtentLength.QuadPart) continue;
        if (found) throw std::runtime_error("Ambiguous volume extent");
        found = &p;
    }
    Partition ignored{};
    if (!found || resolve(parts, token(*found), ignored) != Status::match)
        throw std::runtime_error("No unique supported partition identity");
    std::cout << token(*found) << '\n';
    return 0;
}
int demo() {
    for (const char* id : {"JY1/GPT/test-disk/test-part", "JY1/MBR/100/4096"}) {
        Partition before{id, 4096, 1000000, 0, 3}, after = before, result{};
        auto saved = token(before);
        after.disk = 2; after.number = 1;
        if (resolve({after}, saved, result) != Status::match || result.disk != 2 ||
            resolve({}, saved, result) != Status::missing ||
            resolve({after, before}, saved, result) != Status::ambiguous) return 1;
        after.length++;
        if (resolve({after}, saved, result) != Status::changed) return 1;
    }
    std::cout << "Simulation passed: relocation, missing target, duplicate identity, resized target (GPT + MBR).\n";
    return 0;
}
}
int main(int argc, char** argv) {
    try {
        if (argc == 1 || (argc == 2 && std::string(argv[1]) == "--demo")) return demo();
        if (argc == 3 && std::string(argv[1]) == "--capture") return capture(argv[2]);
        if (argc == 3 && std::string(argv[1]) == "--verify") {
            Partition result{};
            switch (resolve(inventory(), argv[2], result)) {
            case Status::match: std::cout << "MATCH disk=" << result.disk << " partition=" << result.number << '\n'; return 0;
            case Status::missing: std::cerr << "Target missing or invalid token\n"; break;
            case Status::ambiguous: std::cerr << "Duplicate partition identity\n"; break;
            case Status::changed: std::cerr << "Partition geometry changed\n"; break;
            }
            return 2;
        }
        std::cerr << "Usage: jy_partition_check [--demo | --capture D: | --verify TOKEN]\n";
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; }
    return 1;
}
