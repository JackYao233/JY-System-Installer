#pragma once
#include <functional>
#include <string>
#include <utility>
#include <vector>
#include "system.h"
#include "task.h"

namespace jy {

enum class Outcome {
    rehearsed,   // all checks passed, nothing written (default mode)
    installed,   // all steps completed
    prepared,    // WinPE is ready and starts on the next boot; the target is untouched (pe_prepare.h)
    refused,     // a check failed before any write; disks untouched
    failed,      // a write step failed; target may be partially written
};

struct Options {
    bool execute = false;
    std::string confirm_code;              // must equal task.confirm_code when execute
    std::wstring task_path;                // task file location, must not be on the target
    // For a task with medium = yes: the folder on the disc, USB drive or attached ISO that image.path starts
    // from, ending in '\\'. Only the program that runs the task knows it.
    std::wstring medium_root;
    std::wstring medium_file;              // the ISO file behind it, if there is one: must not be on the target
    // Where such a task logs while it runs, ending in '\\' (WinPE: the RAM disk). The log is copied to the
    // new system in the end.
    std::wstring medium_logs;
    // Rehearse replacing the running Windows from inside it. Never combined with execute: the
    // install itself then runs in WinPE and repeats every check there.
    bool prepare_pe = false;
    // WinPE only: an earlier attempt already wiped the old system, so anything optional that is
    // missing by now must not stop the install.
    bool old_system_gone = false;
    // Called right before formatting, after the last check (WinPE: re-arm the boot entry so that a
    // power cut brings the machine back here). Failure is logged and does not stop the install.
    std::function<void(const std::wstring& boot_root)> before_write;
};

struct Result {
    Outcome outcome = Outcome::refused;
    std::string reason;                    // first failing check or error
};

using Reporter = std::function<void(const std::string& utf8_line)>;

// Runs the full check sequence and, only with options.execute, the install.
// Every refusal happens before the first write; every check is repeated
// immediately before formatting.
Result run_install(const Task& task, System& system, const Options& options, const Reporter& report);

// Nothing in the root of this partition starts a computer: no boot manager, no menu, nothing of a Windows XP.
bool without_boot_files(System& system, const std::wstring& root);
// When a boot.stl (the list of revoked boot programs, signed by Microsoft) was issued: "YYMMDDhhmmssZ", which
// can be compared as text. Empty if it is not one.
std::string revocation_list_date(const std::string& file);

// What to keep in mind when a portable system can see the disks of the computer it runs on.
extern const char* const kPortableNote;

bool is_encrypted(Encryption state);   // known to be, in any state

// Where a task keeps the exported drivers, relative to the payload partition's root: "JY\\drivers\\<id>\\".
std::wstring driver_folder(const Task& task);

int exit_code(Outcome outcome);   // 0 rehearsed/prepared/installed, 2 refused, 3 failed

// Why this BitLocker state blocks the install; empty when it does not. The GUI asks before
// staging a large payload, the engine asks again before and right before writing.
// allow_encrypted: an unlocked target may be wiped as it is. A locked one never: nobody can see what is in it.
std::string target_encryption_problem(const Partition& target, Encryption state, bool allow_encrypted);
std::string keep_encryption_problem(const Partition& keep, Encryption state);
// Taking space from the running Windows is stricter: it must not be encrypted at all, suspended or not.
std::string carve_encryption_problem(const Partition& source, Encryption state);

// Hive file (relative to the target root) -> values written when bypass_win11_checks = yes.
std::vector<std::pair<std::wstring, std::vector<RegistryValue>>> win11_bypass_values();

}  // namespace jy
