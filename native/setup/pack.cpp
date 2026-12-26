// Build tool: jy_pack <starter.exe> <folder> <out.exe>   appends every file below <folder> to the starter.
#include <windows.h>
#include <shellapi.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <iterator>
#include "pack_format.h"

namespace fs = std::filesystem;

static std::string read(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + p.string());
    return {std::istreambuf_iterator<char>(in), {}};
}

int main() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv || argc != 4) { std::puts("jy_pack <starter.exe> <folder> <out.exe>"); return 1; }
    try {
        const fs::path folder = argv[2];
        std::vector<jy::PackedFile> files;
        for (const auto& entry : fs::recursive_directory_iterator(folder))
            if (entry.is_regular_file()) files.push_back({fs::relative(entry.path(), folder).make_preferred().string(), read(entry.path())});
        std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.name < b.name; });   // same input, same output
        const auto packed = jy::append_pack(read(argv[1]), files);
        if (jy::read_pack(packed).size() != files.size()) throw std::runtime_error("the result cannot be read back");
        std::ofstream out(fs::path(argv[3]), std::ios::binary | std::ios::trunc);
        out.write(packed.data(), static_cast<std::streamsize>(packed.size()));
        out.close();
        if (!out) throw std::runtime_error("cannot write the output file");
        std::printf("%u files, %.1f MB\n", static_cast<unsigned>(files.size()), static_cast<double>(packed.size()) / (1 << 20));
        return 0;
    } catch (const std::exception& e) {
        std::printf("jy_pack: %s\n", e.what());
        return 1;
    }
}
