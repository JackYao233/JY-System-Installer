// Test of install/wipe.cpp on a throw-away folder. Run it in the test VM only.
//   jy_wipe_test C:\JYWIPE     creates that folder and C:\JYWIPE.outside, fills both, empties the first;
//                              then applies a small image in C:\JYWIPE.apply over files that must stay,
//                              and a split one in C:\JYWIPE.split
#include <windows.h>
#include <winioctl.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include "../install/split_image.h"
#include "../install/text.h"
#include "../install/win_system.h"
#include "../install/wipe.h"

namespace {
int bad = 0;
void check(bool ok, const char* what) { std::printf("[%s] %s\n", ok ? "ok" : "FAIL", what); if (!ok) ++bad; }
bool exists(const std::wstring& p) { return GetFileAttributesW((L"\\\\?\\" + p).c_str()) != INVALID_FILE_ATTRIBUTES; }
bool dir(const std::wstring& p) { return CreateDirectoryW((L"\\\\?\\" + p).c_str(), nullptr) != 0; }
bool file(const std::wstring& p, DWORD attributes = FILE_ATTRIBUTE_NORMAL) {
    HANDLE h = CreateFileW((L"\\\\?\\" + p).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, attributes, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n; WriteFile(h, "x", 1, &n, nullptr); CloseHandle(h); return true;
}
bool put(const std::wstring& p, char c) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD n{};
    const bool ok = h != INVALID_HANDLE_VALUE && WriteFile(h, &c, 1, &n, nullptr);
    CloseHandle(h);
    return ok;
}
char get(const std::wstring& p) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    char c = '-';
    DWORD n{};
    if (h != INVALID_HANDLE_VALUE) { ReadFile(h, &c, 1, &n, nullptr); CloseHandle(h); }
    return c;
}

// The boot files next to the old Windows must not be replaced by ones inside a custom image.
void test_apply(const std::wstring& base) {
    const auto image = base + L"\\image", wim = base + L"\\x.wim";
    bool made = dir(base) && dir(image) && dir(image + L"\\Boot") && dir(image + L"\\Boot\\zh-CN") && dir(image + L"\\Windows") && dir(image + L"\\Windows\\Boot") &&
                put(image + L"\\Boot\\BCD", 'i') && put(image + L"\\Boot\\zh-CN\\new", 'i') && put(image + L"\\bootmgr", 'i') && put(image + L"\\bootmgr2", 'i') &&
                put(image + L"\\Windows\\bootmgr", 'i') && put(image + L"\\Windows\\Boot\\BCD", 'i');
    made = made && _wsystem((L"dism /English /Quiet /Capture-Image /ImageFile:\"" + wim + L"\" /CaptureDir:\"" + image + L"\" /Name:x").c_str()) == 0;
    check(made, "setup: small image with its own boot files");
    if (!made) return;
    for (const bool skip : {true, false}) {
        const auto to = base + (skip ? L"\\kept" : L"\\plain");
        check(dir(to) && dir(to + L"\\Boot") && put(to + L"\\Boot\\BCD", 'd') && put(to + L"\\bootmgr", 'd'), "setup: disk with boot files");
        try {
            jy::make_windows_system()->apply_image({wim}, 1, to + L"\\", base + L"\\scratch\\",
                                                   skip ? std::vector<std::wstring>{L"boot", L"BOOTMGR", L"BOOTNXT"} : std::vector<std::wstring>{}, [](int) {});
        } catch (const std::exception& e) { std::printf("error: %s\n", e.what()); ++bad; }
        const char want = skip ? 'd' : 'i';
        check(get(to + L"\\Boot\\BCD") == want && get(to + L"\\bootmgr") == want && exists(to + L"\\Boot\\zh-CN\\new") != skip,
              skip ? "apply: boot files of the disk stay" : "apply: without the list the image wins (control)");
        check(get(to + L"\\Windows\\bootmgr") == 'i' && get(to + L"\\Windows\\Boot\\BCD") == 'i' && get(to + L"\\bootmgr2") == 'i', "apply: the same names elsewhere are applied");
    }
}

// A split image made by DISM: all parts are found, read by the real component and applied completely.
void test_split(const std::wstring& base) {
    const auto image = base + L"\\image", wim = base + L"\\x.wim", first = base + L"\\x.swm";
    bool made = dir(base) && dir(image) && dir(image + L"\\Boot") && put(image + L"\\bootmgr", 'i') && put(image + L"\\Boot\\BCD", 'i');
    std::vector<std::string> content;
    std::mt19937 random(7);
    for (int i = 0; i < 6; ++i) {   // does not compress, so the parts really fill up
        std::string data(1500000, 0);
        for (auto& c : data) c = static_cast<char>(random());
        std::ofstream((image + L"\\f" + std::to_wstring(i)).c_str(), std::ios::binary) << data;
        content.push_back(data);
    }
    made = made && _wsystem((L"dism /English /Quiet /Capture-Image /ImageFile:\"" + wim + L"\" /CaptureDir:\"" + image + L"\" /Name:x").c_str()) == 0 &&
           _wsystem((L"dism /English /Quiet /Split-Image /ImageFile:\"" + wim + L"\" /SWMFile:\"" + first + L"\" /FileSize:4").c_str()) == 0;
    check(made, "setup: small split image");
    if (!made) return;
    try {
        const auto system = jy::make_windows_system();
        const auto files = jy::image_files(*system, first);
        std::printf("parts: %u\n", static_cast<unsigned>(files.size()));
        check(files.size() >= 3 && exists(files.back()) && !exists(jy::part_path(first, static_cast<unsigned>(files.size()) + 1)), "split: every part found");
        check(jy::image_files(*system, wim).size() == 1, "split: the original is a single file");
        const auto images = system->wim_images(first);
        check(images.size() == 1 && images[0].name == L"x", "split: versions are read from the first part");
        check(system->image_problem(files).empty(), "split: opens with all parts");
        const auto fails = [&](const std::vector<std::wstring>& use, const wchar_t* folder) {
            const auto to = base + folder;
            dir(to);
            try { system->apply_image(use, 1, to + L"\\", base + L"\\scratch\\", {}, [](int) {}); return false; }
            catch (const std::exception& e) { std::printf("expected: %s\n", e.what()); return true; }
        };
        check(fails({first}, L"\\alone"), "split: without the other parts applying fails (control)");
        const auto to = base + L"\\to";
        check(dir(to) && put(to + L"\\bootmgr", 'd'), "setup: disk with a boot file");
        system->apply_image(files, 1, to + L"\\", base + L"\\scratch\\", {L"bootmgr"}, [](int) {});
        bool same = true;
        for (size_t i = 0; i < content.size(); ++i) {
            std::ifstream in((to + L"\\f" + std::to_wstring(i)).c_str(), std::ios::binary);
            same = same && std::string(std::istreambuf_iterator<char>(in), {}) == content[i];
        }
        check(same, "split: every file has its original content");
        check(get(to + L"\\bootmgr") == 'd' && get(to + L"\\Boot\\BCD") == 'i', "split: names to keep still work");
        const auto refused = [&](const char* what) {
            try { jy::image_files(*system, first); return false; } catch (const std::exception& e) { std::printf("%s: %s\n", what, e.what()); return true; }
        };
        check(MoveFileW(files[2].c_str(), (files[2] + L".x").c_str()) && refused("missing part"), "split: missing part refused");
        // Part 3 of the same image split again is part 3 of another set.
        const auto again = base + L"\\y.swm";
        check(_wsystem((L"dism /English /Quiet /Split-Image /ImageFile:\"" + wim + L"\" /SWMFile:\"" + again + L"\" /FileSize:3").c_str()) == 0 &&
                  CopyFileW(jy::part_path(again, 3).c_str(), files[2].c_str(), FALSE) && refused("other part"), "split: part of another set refused");
    } catch (const std::exception& e) { std::printf("error: %s\n", e.what()); ++bad; }
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    wchar_t flag[8]{};
    if (argc != 2 || GetEnvironmentVariableW(L"JY_INSTALL_ALLOW_WRITE", flag, 8) != 1) { std::puts("test VM only"); return 1; }
    const std::wstring w = argv[1], out = w + L".outside";
    if (exists(w) || exists(out) || !dir(w) || !dir(out)) { std::puts("folders must not exist yet"); return 1; }
    check(file(out + L"\\precious.txt"), "setup: outside file");
    check(file(w + L"\\plain.txt") && file(w + L"\\readonly.txt", FILE_ATTRIBUTE_READONLY) &&
          file(w + L"\\hidden.sys", FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM), "setup: read-only, hidden, system");
    check(file(w + L"\\trailing. ") && file(w + L"\\中文 文件.txt"), "setup: odd names");
    std::wstring deep = w;
    bool made = true;
    for (int i = 0; i < 25; ++i) { deep += L"\\a-rather-long-folder-name-" + std::to_wstring(i); made = made && dir(deep); }
    check(made && deep.size() > 600 && file(deep + L"\\f"), "setup: path far beyond 260 characters");
    check(dir(w + L"\\many"), "setup: many");
    for (int i = 0; i < 3000; ++i) file(w + L"\\many\\file-with-a-long-enough-name-" + std::to_wstring(i));
    check(dir(w + L"\\denied") && file(w + L"\\denied\\secret") &&
          _wsystem((L"icacls \"" + w + L"\\denied\" /inheritance:r /deny *S-1-1-0:(OI)(CI)F >nul").c_str()) == 0, "setup: access denied to everyone");
    check(_wsystem((L"mklink /J \"" + w + L"\\junction\" \"" + out + L"\" >nul").c_str()) == 0, "setup: junction to outside");
    check(CreateSymbolicLinkW((w + L"\\dirlink").c_str(), out.c_str(), SYMBOLIC_LINK_FLAG_DIRECTORY) &&
          CreateSymbolicLinkW((w + L"\\filelink").c_str(), (out + L"\\precious.txt").c_str(), 0), "setup: symbolic links to outside");
    wchar_t volume[64]{};
    check(dir(w + L"\\mounted") && GetVolumeNameForVolumeMountPointW(w.substr(0, 3).c_str(), volume, 64) &&
          SetVolumeMountPointW((w + L"\\mounted\\").c_str(), volume), "setup: a whole volume mounted in a folder");
    // Like a OneDrive folder: a reparse tag that is not a link, on a folder with content.
    check(dir(w + L"\\cloud") && file(w + L"\\cloud\\inside"), "setup: cloud-like folder");
    {
        struct { DWORD tag; WORD length, reserved; BYTE data[8]; } r{0x9000701A, 8, 0, {}};   // IO_REPARSE_TAG_CLOUD_7
        HANDLE h = CreateFileW((w + L"\\cloud").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        DWORD n{};
        const bool set = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, &r, 16, nullptr, 0, &n, nullptr) != 0;
        std::printf("[%s] cloud tag set (error %lu)\n", set ? "ok" : "skipped", set ? 0 : GetLastError());
        CloseHandle(h);
    }
    check(file(w + L"\\bootmgr", FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM), "setup: second name to keep");
    check(dir(w + L"\\JY") && dir(w + L"\\JY\\staging") && file(w + L"\\JY\\staging\\install.wim"), "setup: payload");

    try {
        const auto n = jy::empty_folder(w, {L"jy", L"BOOTMGR", L"not there"}, [](unsigned long long) {});
        std::printf("deleted %llu entries\n", n);
    } catch (const std::exception& e) { std::printf("error: %s\n", e.what()); ++bad; }

    check(exists(w + L"\\JY\\staging\\install.wim") && exists(w + L"\\bootmgr"), "payload and second name kept");
    check(exists(out + L"\\precious.txt"), "nothing behind links was touched");
    check(exists(w.substr(0, 3) + L"Windows\\System32\\ntdll.dll"), "mounted volume was not entered");
    WIN32_FIND_DATAW d{};
    int left = 0;
    HANDLE f = FindFirstFileW((L"\\\\?\\" + w + L"\\*").c_str(), &d);
    do { const std::wstring name = d.cFileName; if (name != L"." && name != L".." && name != L"JY" && name != L"bootmgr") { ++left; std::printf("left: %s\n", jy::narrow(name).c_str()); } } while (FindNextFileW(f, &d));
    FindClose(f);
    check(left == 0, "everything else is gone");
    bool refused = false;
    try { jy::empty_volume(w.substr(0, 3), {L"JY"}, [](unsigned long long) {}); } catch (const std::exception&) { refused = true; }
    check(refused, "refuses the volume Windows is running from");
    test_apply(w + L".apply");
    test_split(w + L".split");
    std::puts(bad ? "WIPE TEST FAILED" : "WIPE TEST OK");
    return bad != 0;
}
