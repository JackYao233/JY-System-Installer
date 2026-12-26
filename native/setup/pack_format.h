// setup.exe is a small starter with all programs appended to it, so that the one file can take the place of
// setup.exe on an install disc and is also the whole download of the stand-alone edition.
//
//   <starter> <file contents ...> <index> <footer>
//   index:  per file  u32 name length, name (UTF-8, relative, '\\'), u64 size
//   footer: "JYPACK01"  u64 start of the contents  u64 start of the index  u32 files  u32 CRC-32 of contents + index
//
// The CRC finds damaged or cut-off copies. It is no protection against someone changing the file on purpose.
#pragma once
#include <string>
#include <vector>

namespace jy {

struct PackedFile { std::string name, data; };

std::string append_pack(std::string starter, const std::vector<PackedFile>& files);
// Throws std::runtime_error with a user-facing reason: no files inside, damaged, or a name that leaves the folder.
std::vector<PackedFile> read_pack(const std::string& program);

}  // namespace jy
