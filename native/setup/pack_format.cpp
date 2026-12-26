#include "pack_format.h"
#include <cstdint>
#include <stdexcept>

namespace jy {
namespace {
const std::string kMagic = "JYPACK01";
constexpr size_t kFooter = 8 + 8 + 8 + 4 + 4;

void put(std::string& out, std::uint64_t value, int bytes) { for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>(value >> (8 * i))); }

std::uint64_t get(const std::string& in, size_t at, int bytes) {
    std::uint64_t value = 0;
    for (int i = 0; i < bytes; ++i) value |= static_cast<std::uint64_t>(static_cast<unsigned char>(in[at + i])) << (8 * i);
    return value;
}

std::uint32_t crc32(const std::string& in, size_t from, size_t to) {
    std::uint32_t table[256];
    for (std::uint32_t i = 0; i < 256; ++i) {
        table[i] = i;
        for (int bit = 0; bit < 8; ++bit) table[i] = (table[i] >> 1) ^ (table[i] & 1 ? 0xEDB88320u : 0);
    }
    std::uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = from; i < to; ++i) crc = (crc >> 8) ^ table[(crc ^ static_cast<unsigned char>(in[i])) & 0xFF];
    return ~crc;
}

// Only what the build puts in: "jy_install_gui.exe", "x86\\libgcc_s_seh-1.dll". Never out of the folder.
bool good_name(const std::string& name) {
    if (name.empty() || name.size() > 100 || name.front() == '\\' || name.back() == '\\' || name.find("..") != std::string::npos ||
        name.find("\\\\") != std::string::npos) return false;
    for (const char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' || c == '+' || c == '\\')) return false;
    return true;
}
}  // namespace

std::string append_pack(std::string out, const std::vector<PackedFile>& files) {
    const auto start = out.size();
    std::string index;
    for (const auto& f : files) {
        if (!good_name(f.name)) throw std::runtime_error("不能打包的文件名：" + f.name);
        out += f.data;
        put(index, f.name.size(), 4);
        index += f.name;
        put(index, f.data.size(), 8);
    }
    const auto index_at = out.size();
    out += index;
    const auto crc = crc32(out, start, out.size());
    out += kMagic;
    put(out, start, 8);
    put(out, index_at, 8);
    put(out, files.size(), 4);
    put(out, crc, 4);
    return out;
}

std::vector<PackedFile> read_pack(const std::string& in) {
    const std::string damaged = "文件不完整或已损坏，请重新复制或下载";
    const auto footer = in.size() - kFooter;
    if (in.size() < kFooter || in.compare(footer, 8, kMagic) != 0) throw std::runtime_error(damaged);
    const auto start = get(in, footer + 8, 8), index_at = get(in, footer + 16, 8), count = get(in, footer + 24, 4);
    if (start > index_at || index_at > footer || crc32(in, static_cast<size_t>(start), footer) != get(in, footer + 28, 4)) throw std::runtime_error(damaged);
    std::vector<PackedFile> files;
    auto at = static_cast<size_t>(index_at), data = static_cast<size_t>(start);
    for (std::uint64_t i = 0; i < count; ++i) {
        if (footer - at < 4) throw std::runtime_error(damaged);
        const auto length = static_cast<size_t>(get(in, at, 4));
        at += 4;
        if (footer - at < 8 || length > footer - at - 8) throw std::runtime_error(damaged);
        PackedFile f;
        f.name = in.substr(at, length);
        at += length;
        const auto size = get(in, at, 8);
        at += 8;
        if (size > index_at - data || !good_name(f.name)) throw std::runtime_error(damaged);
        f.data = in.substr(data, static_cast<size_t>(size));
        data += static_cast<size_t>(size);
        files.push_back(std::move(f));
    }
    if (files.empty() || at != footer || data != index_at) throw std::runtime_error(damaged);
    return files;
}

}  // namespace jy
