// "Replace the current system": Windows cannot format the partition it runs from, so the install
// itself happens in WinPE. This prepares that WinPE from the ISO's own boot.wim and starts it once.
#pragma once
#include <string>
#include <vector>
#include "engine.h"

namespace jy {

struct PeRequest {
    std::wstring iso;                      // source of sources\boot.wim and boot\boot.sdi, only read: an ISO file,
                                           // or the root of a disc or USB drive ("E:\\", see OpenMedium)
    std::wstring iso_prefix;               // "", or "x64\" / "x86\" on media for both architectures
    // Folders with jy_install_pe.exe and its runtime DLLs, end with '\'. The program must match the
    // architecture of boot.wim, which on a BIOS machine may differ from the running Windows.
    std::wstring tool_dir_x64, tool_dir_x86;
    std::string confirm_code;
    std::string loader_id, device_id;      // new GUIDs "{...}" for the two temporary BCD objects
};

// Everything below \JY in the WinPE image that jy_install_pe.exe needs besides the task itself.
struct PeTicket {
    std::string loader_id, device_id, confirm_code;
};
std::string write_ticket(const PeTicket& t);
PeTicket parse_ticket(const std::string& text);   // throws on anything malformed

// How far this task got, remembered on the payload partition across restarts of WinPE.
//   fresh        nothing was written; cancelling returns to the old system
//   interrupted  formatting had begun (power cut, failure): the old system is gone, so the only way
//                out is to install again. Never offer to cancel and never remove the boot entry.
//   finished     installed; only clean up, never wipe the new system
enum class PeProgress { fresh, interrupted, finished };
PeProgress pe_progress(System& system, const Partition& image, const std::string& task_id);
void mark_pe_progress(System& system, const Partition& image, const std::string& task_id, PeProgress reached);

// Re-runs every check, builds the image, adds the boot entry and arms it for the next start.
// The target is not touched. On failure the boot entry is removed again.
Result prepare_pe(const std::string& task_text, System& system, const PeRequest& request, const Reporter& report);
// Takes back what prepare_pe did to the boot configuration ("not now").
void cancel_pe(const std::string& task_text, System& system, const PeRequest& request);

}  // namespace jy
