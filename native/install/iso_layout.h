// Where an install ISO keeps its files. Ordinary media have one \sources folder. Media Creation Tool
// media for "both architectures" have \x64\sources and \x86\sources, each with its own boot.wim.
#pragma once
#include <string>
#include <vector>
#include "system.h"

namespace jy {

struct IsoPayload {
    std::wstring prefix;                   // "", "x64\\" or "x86\\"
    std::wstring image;                    // prefix + "sources\\install.wim", ".esd" or ".swm" (then its first part)
    unsigned parts = 1;                    // files of a split image, named by part_path
    unsigned long long image_size = 0;     // all parts together
    unsigned long long boot_size = 0;      // prefix + "sources\\boot.wim", 0 when missing
    std::vector<WimImage> images;
};

// Reads the mounted ISO, disc, USB drive or unpacked folder at `root` ("F:\\", "D:\\ZFY\\"). Throws a user-facing reason when there is nothing to install.
std::vector<IsoPayload> find_iso_payloads(System& system, const std::wstring& root);

// Does this folder hold what an install disc holds? `root` ends in '\\'.
bool is_install_medium(System& system, const std::wstring& root);

// Opens an ISO file for as long as this object lives. A path that ends in '\\' is a medium that is already
// there (see above) and is used as it is.
class OpenMedium {
public:
    OpenMedium(System& system, const std::wstring& path);
    ~OpenMedium();
    OpenMedium(const OpenMedium&) = delete;
    OpenMedium& operator=(const OpenMedium&) = delete;
    const std::wstring& root() const { return root_; }
private:
    System& system_;
    std::wstring iso_, root_;
};
bool is_medium_folder(const std::wstring& path);   // ends in '\\'

// The medium this program belongs to. `start` is the folder it was started from: that folder or one above it,
// i.e. the program is on the disc itself. Started inside WinPE's own image, the drives are searched instead.
// Several of those and no hint which one WinPE came from: root stays empty, the user has to choose.
struct MediumSearch { std::wstring root; std::vector<std::wstring> candidates; };
MediumSearch find_medium(System& system, const std::wstring& start, bool winpe);

// Why this machine cannot start a Windows (or WinPE) of that architecture; empty when it can.
//   UEFI  Windows must match the firmware, which always matches the running Windows.
//   BIOS  32-bit always works, 64-bit needs a 64-bit CPU, whatever Windows is running now.
std::string architecture_problem(const Environment& env, const std::string& architecture);

}  // namespace jy
