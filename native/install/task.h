// JY-PE-TASK 1: the only input jy_install accepts.
//
// It is deliberately a different format from the Python simulation reports
// (JSON with simulation_only/executable flags). A report can never be fed to
// the executor by accident: parsing rejects anything that does not start with
// the exact header line.
//
//   JY-PE-TASK 1
//   [task]
//   id = zfy-20261212-01          ; letters, digits, '-', '_'
//   mode = dual                   ; replace | dual | portable (a USB hard disk, cleared completely, that also
//                                 ; starts on other computers; only x64 and uefi, no [boot] and no [keep])
//   firmware = uefi               ; uefi | bios
//   confirm_code = 7F3A9C21       ; >= 8 hex digits, must be repeated on the command line
//   bypass_win11_checks = yes     ; optional, yes | no (default no)
//   boot_menu = legacy            ; optional, legacy (text menu before any OS loads, default) | standard
//   copy_drivers = yes            ; optional, yes | no (default no): put the running Windows' third-party drivers
//                                 ; into the new system. Both must have the same architecture
//   [image]
//   partition = JY1/GPT/{...}/{...}/offset/length   ; partition holding the staged payload
//   medium = yes                  ; instead of partition, WinPE only: read the image straight from the disc, USB
//                                 ; drive or attached ISO. Where that is, is not recorded: the program finds it
//                                 ; (Options::medium_root), and size and SHA-256 decide whether it is the right one
//   path = \JY\install.wim        ; relative to that partition's root; .wim, .esd or .swm
//   index = 1
//   architecture = x64            ; x86 | x64
//   size = 8395581407
//   sha256 = <64 hex>
//   part2 = 4093640704 <64 hex>   ; split image only: size and SHA-256 of install2.swm, then part3 ...
//                                 ; path, size and sha256 above describe the first file, install.swm
//   [target]
//   partition = JY1/...           ; will be formatted
//   label = ZFY OS
//   boot_name = ZFY OS Alpha      ; optional: name of the new system in the boot menu (UTF-8, up to 64 bytes)
//   boot_locale = zh-CN           ; optional: locale of that entry and of {bootmgr} (bcdboot writes en-us,
//                                 ; and {bootmgr}'s locale picks the menu's language and font)
//   required_bytes = 40802189312
//   clear = format                ; optional, format (default) | files: delete the files instead. Only for
//                                 ; replace, when something on the target must survive: the payload in \\JY
//                                 ; (single partition) and/or the boot files (target is also [boot], bios only)
//   carve_from = JY1/...          ; instead of partition, dual only: make the target. This is the running Windows,
//                                 ; i.e. the same as [keep]; it is shrunk as far as needed and a new partition is
//                                 ; created behind it (carve.h). Its files stay
//   carve_bytes = 85899345920     ; with carve_from: size of the new partition, whole MiB, at least required_bytes
//   disk = JYD1/GPT/{...}/size/model/serial         ; portable only, instead of partition: the whole disk
//                                 ; (jy_install --disks lists them)
//   local_disks = yes             ; portable only, optional, yes (default) | no: the new system shows the internal
//                                 ; disks of the computer it is running on
//   allow_encrypted = yes         ; optional, yes | no (default no), dual only: the target may be encrypted with
//                                 ; BitLocker as long as it is unlocked; it is formatted without decrypting first
//   [boot]                        ; not for portable
//   partition = JY1/...           ; ESP (uefi) or active system partition (bios). Old bios layouts
//                                 ; have none of their own: then this is the target, and clear = files
//                                 ; (without it only in WinPE, on a partition without any boot files yet)
//   [keep]
//   partition = JY1/...           ; dual only: the existing Windows that must survive
#pragma once
#include <string>
#include <vector>

namespace jy {

struct ImagePart { unsigned long long size = 0; std::string sha256; };

struct Task {
    std::string id, mode, firmware, confirm_code;
    std::string image_partition;            // empty with from_medium
    bool from_medium = false;               // medium = yes
    std::string image_path, image_architecture, image_sha256;
    unsigned image_index = 0;
    unsigned long long image_size = 0;      // image_path, i.e. the first file
    std::vector<ImagePart> more_parts;      // split image: files 2, 3, ...
    std::string target_partition, target_label;   // target_partition is empty with carve_from and target_disk
    std::string target_disk;                // portable
    bool local_disks = true;                // portable
    std::string carve_from;
    unsigned long long carve_bytes = 0;
    bool clear_files = false;   // clear = files
    bool allow_encrypted = false;
    std::string boot_name;   // empty keeps the description bcdboot takes from the image ("Windows 11")
    std::string boot_locale; // empty keeps what bcdboot wrote
    unsigned long long required_bytes = 0;
    std::string boot_partition;   // empty in portable mode: it is made together with the target
    std::string keep_partition;   // only in dual mode
    bool bypass_win11_checks = false;
    std::string boot_menu = "legacy";   // "legacy" | "standard"
    bool copy_drivers = false;
};

// Throws std::runtime_error with a user-facing (Chinese) reason.
Task parse_task(const std::string& text);

}  // namespace jy
