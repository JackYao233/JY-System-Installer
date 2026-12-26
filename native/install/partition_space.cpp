#include "partition_space.h"
#include <windows.h>
#include <winioctl.h>
#include <objbase.h>
#include <oleauto.h>
#include <wbemidl.h>
#include <algorithm>
#include <cstddef>
#include <cwchar>
#include <memory>
#include <stdexcept>
#include <vector>
#include "carve.h"
#include "text.h"

namespace jy {
namespace {

struct Release { void operator()(IUnknown* p) const { if (p) p->Release(); } };
template <class T> using Com = std::unique_ptr<T, Release>;
struct Bstr {
    BSTR s;
    explicit Bstr(const std::wstring& t) : s(SysAllocString(t.c_str())) {}
    ~Bstr() { SysFreeString(s); }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
};
struct Var {
    VARIANT v;
    Var() { VariantInit(&v); }
    ~Var() { VariantClear(&v); }
    Var(const Var&) = delete;
    Var& operator=(const Var&) = delete;
};

[[noreturn]] void fail(const std::string& what, HRESULT hr) {
    char code[16];
    snprintf(code, sizeof code, "0x%08lX", static_cast<unsigned long>(hr));
    throw std::runtime_error(what + " 失败（" + code + "）");
}

// 64-bit numbers arrive as decimal text, smaller ones as integers.
std::wstring text(IWbemClassObject* row, const wchar_t* name) {
    Var value, as_text;
    if (FAILED(row->Get(name, 0, &value.v, nullptr, nullptr)) || value.v.vt == VT_NULL || value.v.vt == VT_EMPTY) return {};
    if (FAILED(VariantChangeType(&as_text.v, &value.v, 0, VT_BSTR))) return {};
    return as_text.v.bstrVal ? as_text.v.bstrVal : L"";
}
unsigned long long number(IWbemClassObject* row, const wchar_t* name) {
    const auto t = text(row, name);
    // VT_I4 holds unsigned 32-bit values such as an MBR signature as negative numbers.
    if (!t.empty() && t[0] == L'-') return static_cast<unsigned long>(wcstol(t.c_str(), nullptr, 10));
    return t.empty() ? ~0ULL : wcstoull(t.c_str(), nullptr, 10);
}

struct Argument { std::wstring name, value; };   // Put converts text to the parameter's type

class Storage {
public:
    Storage() {
        IWbemLocator* locator{};
        auto hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator, reinterpret_cast<void**>(&locator));
        if (FAILED(hr)) fail("连接 Windows 存储管理", hr);
        const Com<IWbemLocator> keep(locator);
        const Bstr ns(L"ROOT\\Microsoft\\Windows\\Storage");
        IWbemServices* services{};
        hr = locator->ConnectServer(ns.s, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &services);
        if (FAILED(hr)) fail("连接 Windows 存储管理", hr);
        services_.reset(services);
        secure(services);
    }

    std::vector<Com<IWbemClassObject>> query(const std::wstring& wql) {
        const Bstr language(L"WQL"), statement(wql);
        IEnumWbemClassObject* rows_raw{};
        auto hr = services_->ExecQuery(language.s, statement.s, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &rows_raw);
        if (FAILED(hr)) fail("查询分区", hr);
        const Com<IEnumWbemClassObject> rows(rows_raw);
        secure(rows_raw);
        std::vector<Com<IWbemClassObject>> all;
        for (;;) {
            IWbemClassObject* row{};
            ULONG n{};
            hr = rows->Next(60000, 1, &row, &n);
            if (hr == WBEM_S_FALSE) return all;
            if (hr != WBEM_S_NO_ERROR || n == 0) fail("查询分区", hr);
            all.emplace_back(row);
        }
    }

    struct Reply { unsigned long code = 0; std::string message; Com<IWbemClassObject> out; };

    Reply call(IWbemClassObject* object, const wchar_t* class_name, const wchar_t* method, const std::vector<Argument>& arguments,
               const std::function<void(unsigned)>& waiting = {}) {
        const auto what = "调用 " + narrow(method);
        const Bstr class_text(class_name), method_text(method), path(text(object, L"__PATH"));
        IWbemClassObject *class_raw{}, *in_class_raw{}, *in_raw{};
        auto hr = services_->GetObject(class_text.s, 0, nullptr, &class_raw, nullptr);
        if (FAILED(hr)) fail(what, hr);
        const Com<IWbemClassObject> definition(class_raw);
        hr = definition->GetMethod(method, 0, &in_class_raw, nullptr);
        if (FAILED(hr)) fail(what, hr);
        const Com<IWbemClassObject> in_class(in_class_raw);
        if (in_class) {
            hr = in_class->SpawnInstance(0, &in_raw);
            if (FAILED(hr)) fail(what, hr);
        }
        const Com<IWbemClassObject> in(in_raw);
        for (const auto& a : arguments) {
            Var value;
            CIMTYPE type{};
            hr = in->Get(a.name.c_str(), 0, nullptr, &type, nullptr);
            if (FAILED(hr)) fail(what + " 参数 " + narrow(a.name), hr);
            if (type == CIM_BOOLEAN) { value.v.vt = VT_BOOL; value.v.boolVal = a.value == L"true" ? VARIANT_TRUE : VARIANT_FALSE; }
            else if (type == CIM_STRING || type == CIM_UINT64) { value.v.vt = VT_BSTR; value.v.bstrVal = SysAllocString(a.value.c_str()); }
            else { value.v.vt = VT_I4; value.v.lVal = wcstol(a.value.c_str(), nullptr, 10); }
            hr = in->Put(a.name.c_str(), 0, &value.v, 0);
            if (FAILED(hr)) fail(what + " 参数 " + narrow(a.name), hr);
        }
        // Semi-synchronous: shrinking can take long, the log should show that it is still running.
        IWbemCallResult* result_raw{};
        const auto begun = GetTickCount64();
        hr = services_->ExecMethod(path.s, method_text.s, WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, in.get(), nullptr, &result_raw);
        if (FAILED(hr)) fail(what, hr);
        const Com<IWbemCallResult> result(result_raw);
        secure(result_raw);
        unsigned told = 0;
        for (;;) {
            LONG status{};
            hr = result->GetCallStatus(1000, &status);
            if (hr == WBEM_S_NO_ERROR) { if (FAILED(status)) fail(what, status); break; }
            if (FAILED(hr)) fail(what, hr);
            const auto seconds = static_cast<unsigned>((GetTickCount64() - begun) / 1000);
            if (waiting && seconds >= told + 15) { told = seconds; waiting(seconds); }
        }
        IWbemClassObject* out{};
        hr = result->GetResultObject(WBEM_INFINITE, &out);
        if (FAILED(hr) || !out) fail(what, hr);
        Reply reply;
        reply.out.reset(out);
        reply.code = static_cast<unsigned long>(number(out, L"ReturnValue"));
        Var extended;
        IWbemClassObject* status_raw{};
        if (reply.code && SUCCEEDED(out->Get(L"ExtendedStatus", 0, &extended.v, nullptr, nullptr)) && extended.v.vt == VT_UNKNOWN && extended.v.punkVal &&
            SUCCEEDED(extended.v.punkVal->QueryInterface(IID_IWbemClassObject, reinterpret_cast<void**>(&status_raw)))) {
            const Com<IWbemClassObject> status(status_raw);
            reply.message = narrow(text(status_raw, L"Message"));
            while (!reply.message.empty() && (reply.message.back() == '\n' || reply.message.back() == '\r' || reply.message.back() == ' ')) reply.message.pop_back();
        }
        return reply;
    }

private:
    static void secure(IUnknown* p) {
        const auto hr = CoSetProxyBlanket(p, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_PKT_PRIVACY,
                                          RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
        if (FAILED(hr)) fail("连接 Windows 存储管理", hr);
    }
    struct Apartment {   // declared first: outlives the interfaces
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } apartment_;
    Com<IWbemServices> services_;
};

constexpr unsigned long kAccessDenied = 40001, kSizeNotSupported = 4097;

std::string explain(const Storage::Reply& r) {
    if (r.code == kAccessDenied) return "需要管理员权限";
    std::string known;
    if (r.code == 42008) known = "，文件系统有错误，请先检查并修复磁盘（管理员运行 chkdsk /f）";
    if (r.code == kSizeNotSupported) known = "，现在腾不出这么多空间，可能有文件暂时不能移动。分区没有改动，可以重启电脑后再试，或者少分一些";
    return "Windows 返回 " + std::to_string(r.code) + known + (r.message.empty() ? "" : "：" + r.message);
}

// The parts of "JY1/GPT/{disk}/{partition}" or "JY1/MBR/signature/offset".
struct Identity { std::wstring disk, partition; };
Identity split(const Partition& p) {
    const auto a = p.id.find('/', 4), b = a == std::string::npos ? a : p.id.find('/', a + 1);
    if (b == std::string::npos) throw std::runtime_error("分区标识无效");
    return {widen(p.id.substr(a + 1, b - a - 1)), widen(p.id.substr(b + 1))};
}

Com<IWbemClassObject> find_disk(Storage& storage, const Partition& p) {
    auto rows = storage.query(L"SELECT * FROM MSFT_Disk WHERE Number = " + std::to_wstring(p.disk));
    const auto id = split(p);
    const bool same = rows.size() == 1 && (p.style == "GPT" ? _wcsicmp(text(rows[0].get(), L"Guid").c_str(), id.disk.c_str()) == 0
                                                            : std::to_wstring(number(rows[0].get(), L"Signature")) == id.disk);
    if (!same) throw std::runtime_error("磁盘身份与之前读到的不一致");
    return std::move(rows[0]);
}

Com<IWbemClassObject> find_partition(Storage& storage, const Partition& p) {
    find_disk(storage, p);
    const auto id = split(p);
    Com<IWbemClassObject> found;
    for (auto& row : storage.query(L"SELECT * FROM MSFT_Partition WHERE DiskNumber = " + std::to_wstring(p.disk))) {
        if (number(row.get(), L"Offset") != static_cast<unsigned long long>(p.offset) || number(row.get(), L"Size") != static_cast<unsigned long long>(p.length)) continue;
        if (p.style == "GPT" && _wcsicmp(text(row.get(), L"Guid").c_str(), id.partition.c_str()) != 0) continue;
        if (found) throw std::runtime_error("有不止一个分区符合");
        found = std::move(row);
    }
    if (!found) throw std::runtime_error("Windows 存储管理里找不到这个分区");
    return found;
}

// Fills space.gap or space.problem from the partition table. Only queries.
void read_gap(const Partition& p, CarveSpace& space) {
    const HANDLE raw = CreateFileW((L"\\\\.\\PhysicalDrive" + std::to_wstring(p.disk)).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (raw == INVALID_HANDLE_VALUE) { space.problem = "读不到分区表"; return; }
    struct Close { HANDLE h; ~Close() { CloseHandle(h); } } close{raw};
    DWORD bytes{};
    std::vector<BYTE> buf(64 * 1024), geometry_buf(1024);
    if (!DeviceIoControl(raw, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, nullptr, 0, buf.data(), static_cast<DWORD>(buf.size()), &bytes, nullptr) ||
        bytes < offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry) ||
        !DeviceIoControl(raw, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0, geometry_buf.data(), static_cast<DWORD>(geometry_buf.size()), &bytes, nullptr)) {
        space.problem = "读不到分区表";
        return;
    }
    const auto* layout = reinterpret_cast<const DRIVE_LAYOUT_INFORMATION_EX*>(buf.data());
    const auto* geometry = reinterpret_cast<const DISK_GEOMETRY_EX*>(geometry_buf.data());
    const bool gpt = layout->PartitionStyle == PARTITION_STYLE_GPT;
    if (gpt != (p.style == "GPT")) { space.problem = "分区表与之前读到的不一致"; return; }
    std::vector<std::pair<unsigned long long, unsigned long long>> others;
    DWORD used = 0;
    bool seen = false;
    // MBR: the first four entries are the primary slots, one of them may be the container of all logical ones.
    const DWORD count = gpt ? layout->PartitionCount : std::min<DWORD>(layout->PartitionCount, 4);
    for (DWORD i = 0; i < count; ++i) {
        const auto& e = layout->PartitionEntry[i];
        if (e.PartitionLength.QuadPart <= 0 || (!gpt && !e.Mbr.PartitionType)) continue;
        ++used;
        if (e.StartingOffset.QuadPart == p.offset && e.PartitionLength.QuadPart == p.length) seen = true;
        else others.push_back({static_cast<unsigned long long>(e.StartingOffset.QuadPart), static_cast<unsigned long long>(e.PartitionLength.QuadPart)});
    }
    if (!seen) { space.problem = gpt ? "分区表与之前读到的不一致" : "它是扩展分区里的逻辑分区，后面不能新建可以安装 Windows 的分区"; return; }
    if (used >= (gpt ? layout->Gpt.MaxPartitionCount : 4)) {
        space.problem = gpt ? "这块硬盘的分区数量已到上限" : "这块硬盘用的是 MBR 分区表，最多 4 个主分区，已经用满了";
        return;
    }
    unsigned long long usable = 0;
    if (gpt) usable = static_cast<unsigned long long>(layout->Gpt.StartingUsableOffset.QuadPart + layout->Gpt.UsableLength.QuadPart);
    else {
        // The last MiB stays free, as Windows leaves it. MBR cannot describe anything behind 2^32 sectors.
        usable = static_cast<unsigned long long>(geometry->DiskSize.QuadPart) - (1ULL << 20);
        usable = std::min(usable, (1ULL << 32) * geometry->Geometry.BytesPerSector);
    }
    space.gap = gap_behind(static_cast<unsigned long long>(p.offset + p.length), usable, others);
}

}  // namespace

CarveSpace query_carve_space(const Partition& p) {
    CarveSpace space;
    read_gap(p, space);
    if (!space.problem.empty()) return space;
    try {
        Storage storage;
        const auto partition = find_partition(storage, p);
        const auto reply = storage.call(partition.get(), L"MSFT_Partition", L"GetSupportedSize", {});
        if (reply.code) { space.problem = "问不到能分出多少空间：" + explain(reply); return space; }
        const auto least = number(reply.out.get(), L"SizeMin"), length = static_cast<unsigned long long>(p.length);
        space.shrink = least < length ? length - least : 0;
    } catch (const std::exception& e) { space.problem = std::string("问不到能分出多少空间：") + e.what(); }
    return space;
}

namespace {
// Everything that is only in memory so far goes to the disk, and the disk is told to write its own cache:
// a power cut must not find files half moved or a partition table that is older than the file system.
void flush_to_disk(const Partition& p) {
    for (const auto& name : {p.volume.substr(0, p.volume.size() - 1), L"\\\\.\\PhysicalDrive" + std::to_wstring(p.disk)}) {
        const HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        const bool ok = h != INVALID_HANDLE_VALUE && FlushFileBuffers(h);
        const auto error = GetLastError();
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (!ok) throw std::runtime_error("把改动写入硬盘失败（错误 " + std::to_string(error) + "）");
    }
}
}  // namespace

void shrink_partition_to(const Partition& p, unsigned long long new_length, const std::function<void(const std::string&)>& say) {
    if (new_length == 0 || new_length >= static_cast<unsigned long long>(p.length)) throw std::runtime_error("缩小后的大小无效");
    Storage storage;
    // Windows sometimes refuses a size it offered before, because something holds a file at the end just then.
    for (int attempt = 1;; ++attempt) {
        const auto partition = find_partition(storage, p);   // also proves that a refused attempt changed nothing
        flush_to_disk(p);
        const auto reply = storage.call(partition.get(), L"MSFT_Partition", L"Resize", {{L"Size", std::to_wstring(new_length)}},
                                        [&](unsigned seconds) { say("仍在缩小，已用 " + std::to_string(seconds) + " 秒"); });
        flush_to_disk(p);
        if (!reply.code) return;
        if (reply.code != kSizeNotSupported || attempt == 3) throw std::runtime_error("缩小分区失败：" + explain(reply));
        say("Windows 暂时腾不出空间（可能有文件正在使用），分区没有改动，10 秒后再试");
        Sleep(10000);
    }
}

void create_partition_at(const Partition& behind, unsigned long long offset, unsigned long long length) {
    if (offset < static_cast<unsigned long long>(behind.offset + behind.length)) throw std::runtime_error("新分区的位置无效");
    Storage storage;
    find_partition(storage, behind);
    const auto disk = find_disk(storage, behind);
    // No drive letter: Explorer would ask to format it before the installer gets to that.
    std::vector<Argument> arguments{{L"Size", std::to_wstring(length)}, {L"Offset", std::to_wstring(offset)}, {L"AssignDriveLetter", L"false"}};
    if (behind.style == "GPT") arguments.push_back({L"GptType", widen(kGptBasicData)});
    else { arguments.push_back({L"MbrType", L"7"}); arguments.push_back({L"IsActive", L"false"}); }
    const auto reply = storage.call(disk.get(), L"MSFT_Disk", L"CreatePartition", arguments);
    if (reply.code) throw std::runtime_error("新建分区失败：" + explain(reply));
    flush_to_disk(behind);
}

}  // namespace jy
