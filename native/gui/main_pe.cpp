// jy_install_pe: the only program started in the WinPE made by prepare_pe (install/pe_prepare.h).
// It performs the one task embedded next to it and refuses to run anywhere but in WinPE.
//
// Nothing is written during the countdown. All checks run again here; the boot entry is re-armed
// right before formatting, so a power cut leads back to this window, and removed at the end.
// Closing the window ends WinPE, which restarts the computer.
#include <windows.h>
#include <commctrl.h>
#include <atomic>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include "../install/engine.h"
#include "../install/pe_prepare.h"
#include "../install/task.h"
#include "../install/text.h"
#include "../install/win_system.h"

using namespace jy;

namespace {

enum : int { ID_ACTION = 100 };
constexpr UINT WM_APP_LINE = WM_APP + 1, WM_APP_DONE = WM_APP + 2, WM_APP_READY = WM_APP + 3;
enum class State { probing, countdown, working, installed, refused, failed };

struct App {
    HWND wnd{}, title{}, status{}, progress{}, log{}, action{};
    std::string task_text;
    PeTicket ticket;
    State state = State::probing;
    int seconds = 10;
    std::atomic<bool> wiped{false};   // the old system is gone: no way back, keep the boot entry
} app;

std::string read_file(const std::wstring& path) {
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in) throw std::runtime_error("找不到 " + narrow(path));
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void append_log(const std::wstring& line) {
    const int len = GetWindowTextLengthW(app.log);
    SendMessageW(app.log, EM_SETSEL, len, len);
    SendMessageW(app.log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>((line + L"\r\n").c_str()));
}

void post(const std::string& line) { PostMessageW(app.wnd, WM_APP_LINE, 0, reinterpret_cast<LPARAM>(new std::wstring(widen(line)))); }

void show(State s, const std::wstring& status, const wchar_t* button) {
    app.state = s;
    SetWindowTextW(app.status, status.c_str());
    SetWindowTextW(app.action, button ? button : L"");
    ShowWindow(app.action, button ? SW_SHOW : SW_HIDE);
    if (button) SetFocus(app.action);   // WinPE may have no mouse: Enter and Space press it
}

Partition find(System& s, const std::string& saved) {
    Partition p;
    if (resolve(s.inventory(), saved, p) != Match::match) throw std::runtime_error("找不到任务中的分区");
    return p;
}

void drop_entry(System& s, const Task& t) {
    s.remove_pe_entry(s.mount_root(find(s, t.boot_partition)), t.firmware, app.ticket.loader_id, app.ticket.device_id);
}

// Finds out whether an earlier attempt was cut off, before offering any choice.
void probe() {
    auto progress = PeProgress::fresh;
    try {
        const auto task = parse_task(app.task_text);
        auto sys = make_windows_system();
        // Disks can take a moment to appear after WinPE has started.
        for (int i = 0; i < 30; ++i) {
            Partition target, image;
            const auto parts = sys->inventory();
            if (resolve(parts, task.target_partition, target) == Match::match && resolve(parts, task.image_partition, image) == Match::match &&
                !target.volume.empty() && !image.volume.empty()) {
                progress = pe_progress(*sys, image, task.id);
                break;
            }
            Sleep(1000);
        }
    } catch (const std::exception& e) { post(std::string("警告 · ") + e.what()); }
    PostMessageW(app.wnd, WM_APP_READY, static_cast<WPARAM>(progress), 0);
}

void work(bool cancelled) {
    auto done = Outcome::refused;
    try {
        const auto task = parse_task(app.task_text);
        auto sys = make_windows_system();
        // Also when cancelling: if this cannot be read, nothing below runs and the boot entry stays.
        const auto image = find(*sys, task.image_partition);
        const auto progress = pe_progress(*sys, image, task.id);
        if (progress == PeProgress::interrupted) app.wiped = true;
        if (cancelled) {
            post("已取消，没有改动任何分区。");
        } else {
            if (progress == PeProgress::finished) {
                post("这个任务已经完成过，不会再次安装。");
                done = Outcome::installed;
            } else {
                Options o;
                o.execute = true;
                o.old_system_gone = progress == PeProgress::interrupted;
                o.confirm_code = app.ticket.confirm_code;
                o.before_write = [&](const std::wstring& boot_root) {
                    app.wiped = true;
                    mark_pe_progress(*sys, image, task.id, PeProgress::interrupted);
                    sys->arm_pe_entry(boot_root, task.firmware, app.ticket.loader_id);
                };
                done = run_install(task, *sys, o, post).outcome;
                if (done == Outcome::installed) {
                    try { mark_pe_progress(*sys, image, task.id, PeProgress::finished); }
                    catch (const std::exception& e) { post(std::string("警告 · 完成标记没有写入：") + e.what()); }
                }
            }
        }
        if (done == Outcome::installed || !app.wiped) {
            try {
                drop_entry(*sys, task);
                post("完成 · 移除临时启动项");
                // Only now: until the entry is gone, a restart still needs these files.
                const bool all = done == Outcome::installed && task.image_partition == task.target_partition;
                sys->remove_work_files(sys->mount_root(image), all);
                sys->remove_drivers(sys->mount_root(image));
                post(all ? "完成 · 删除安装文件" : "完成 · 删除安装环境。安装文件还在 \\JY\\staging，不需要时可以删除");
            }
            catch (const std::exception& e) { post(std::string("警告 · 临时启动项没有移除，或临时文件没有删干净：") + e.what()); }
        }
    } catch (const std::exception& e) {
        post(std::string("停止 · ") + e.what());
    }
    PostMessageW(app.wnd, WM_APP_DONE, static_cast<WPARAM>(done), 0);
}

void start(bool cancelled) {
    show(State::working, cancelled ? L"正在取消……" : L"正在安装，请不要关机……", nullptr);
    std::thread(work, cancelled).detach();
}

LRESULT CALLBACK wnd_proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        if (app.state == State::working || app.state == State::probing) return 0;
        --app.seconds;
        if (app.state == State::countdown) {
            if (app.seconds <= 0) start(false);
            else SetWindowTextW(app.status, (std::to_wstring(app.seconds) + (app.wiped ? L" 秒后重新安装。上次安装中断，原来的系统已被清空"
                                                                                       : L" 秒后清空原来的 Windows 分区并开始安装")).c_str());
            return 0;
        }
        if (app.state == State::installed) {
            if (app.seconds <= 0) DestroyWindow(wnd);
            else SetWindowTextW(app.status, (L"安装完成，" + std::to_wstring(app.seconds) + L" 秒后重启进入新系统").c_str());
        }
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) != ID_ACTION) return 0;
        if (app.state == State::countdown) start(!app.wiped);
        else if (app.state == State::failed) start(false);
        else if (app.state != State::working) DestroyWindow(wnd);
        return 0;
    case WM_APP_LINE: {
        std::unique_ptr<std::wstring> line(reinterpret_cast<std::wstring*>(lp));
        append_log(*line);
        if (line->rfind(L"开始 ·", 0) == 0) SendMessageW(app.progress, PBM_SETPOS, 0, 0);
        const auto pct = line->find(L'%');
        if (pct != std::wstring::npos && line->find(L"进度") != std::wstring::npos) {
            size_t b = pct;
            while (b > 0 && iswdigit((*line)[b - 1])) --b;
            if (b < pct) SendMessageW(app.progress, PBM_SETPOS, std::stoi(line->substr(b, pct - b)), 0);
        }
        return 0;
    }
    case WM_APP_READY:
        app.wiped = static_cast<PeProgress>(wp) == PeProgress::interrupted;
        app.seconds = 10;
        if (static_cast<PeProgress>(wp) == PeProgress::finished) start(false);   // only cleans up
        else show(State::countdown, app.wiped ? L"10 秒后重新安装。上次安装中断，原来的系统已被清空" : L"10 秒后清空原来的 Windows 分区并开始安装",
                  app.wiped ? L"立即开始" : L"取消，返回原系统");
        return 0;
    case WM_APP_DONE:
        app.seconds = 30;
        switch (static_cast<Outcome>(wp) == Outcome::refused && app.wiped ? Outcome::failed : static_cast<Outcome>(wp)) {
        case Outcome::installed: show(State::installed, L"安装完成", L"立即重启"); break;
        case Outcome::failed: show(State::failed, L"安装没有完成，原来的系统已被清空。可以重试；直接重启也会回到这里", L"重试"); break;
        default: show(State::refused, L"没有安装，磁盘没有改动。重启后回到原来的系统", L"重启"); break;
        }
        return 0;
    case WM_CLOSE:
        if (app.state == State::countdown) start(!app.wiped);
        else if (app.state != State::working && app.state != State::probing) DestroyWindow(wnd);
        return 0;
    case WM_CTLCOLORSTATIC:
        // Opaque: the read-only log also asks here, and transparent text piles up on every repaint.
        SetBkColor(reinterpret_cast<HDC>(wp), GetSysColor(COLOR_WINDOW));
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(wnd, msg, wp, lp);
}

HFONT font(int points, int weight, int dpi) {
    return CreateFontW(-MulDiv(points, dpi, 72), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
}

}  // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int) {
    std::wstring what;
    try {
        if (!make_windows_system()->environment().winpe) {
            MessageBoxW(nullptr, L"这个程序只在安装环境（WinPE）里运行。", L"JY System Installer", MB_ICONWARNING);
            return 1;
        }
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const std::wstring dir = std::wstring(self).substr(0, std::wstring(self).find_last_of(L'\\') + 1);
        AddFontResourceExW((dir + L"msyh.ttc").c_str(), FR_PRIVATE, nullptr);   // see prepare_pe
        app.task_text = read_file(dir + L"task.jytask");
        app.ticket = parse_ticket(read_file(dir + L"ticket.txt"));
        const auto task = parse_task(app.task_text);
        what = L"安装 " + widen(task.boot_name.empty() ? task.target_label : task.boot_name) + L"（覆盖原来的 Windows）";
    } catch (const std::exception& e) {
        MessageBoxW(nullptr, (L"安装任务无效，磁盘没有改动：\n" + widen(e.what())).c_str(), L"JY System Installer", MB_ICONERROR);
        return 1;
    }
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    HDC dc = GetDC(nullptr);
    const int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(nullptr, dc);

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"JYInstallPe";
    // setup/jy-window.ico, may be missing. Two sizes: the taskbar takes the big one, the title bar the small one.
    const auto window_icon = [&](int width, int height) {
        return static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(2), IMAGE_ICON, GetSystemMetrics(width), GetSystemMetrics(height), LR_DEFAULTCOLOR));
    };
    wc.hIcon = window_icon(SM_CXICON, SM_CYICON);
    wc.hIconSm = window_icon(SM_CXSMICON, SM_CYSMICON);
    RegisterClassExW(&wc);
    const int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    app.wnd = CreateWindowExW(0, wc.lpszClassName, L"JY System Installer", WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, w, h, nullptr, nullptr, instance, nullptr);
    const int m = w / 12, inner = w - 2 * m, row = MulDiv(32, dpi, 96);
    auto make = [&](const wchar_t* cls, const std::wstring& text, DWORD style, int x, int y, int cw, int ch, int id, HFONT f) {
        HWND c = CreateWindowExW(0, cls, text.c_str(), WS_CHILD | WS_VISIBLE | style, x, y, cw, ch, app.wnd,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
        return c;
    };
    const HFONT normal = font(11, FW_NORMAL, dpi);
    const int button = MulDiv(180, dpi, 96), top = h / 12;
    app.title = make(L"STATIC", what, SS_ENDELLIPSIS, m, top, inner, 2 * row, 0, font(20, FW_SEMIBOLD, dpi));
    app.status = make(L"STATIC", L"正在检查磁盘……", SS_ENDELLIPSIS, m, top + 2 * row, inner - button - m / 2, row, 0, normal);
    app.action = make(L"BUTTON", L"", WS_TABSTOP | BS_DEFPUSHBUTTON, m + inner - button, top + 2 * row - row / 4, button, row + row / 4, ID_ACTION, normal);
    app.progress = make(PROGRESS_CLASSW, L"", PBS_SMOOTH, m, top + 3 * row + row / 2, inner, row / 2, 0, normal);
    const int log_top = top + 4 * row + row / 2;
    app.log = make(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_BORDER, m, log_top, inner, h - log_top - top, 0, font(10, FW_NORMAL, dpi));
    ShowWindow(app.action, SW_HIDE);
    SetForegroundWindow(app.wnd);
    std::thread(probe).detach();
    SetTimer(app.wnd, 1, 1000, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) 
        if (!IsDialogMessageW(app.wnd, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
