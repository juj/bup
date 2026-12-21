// bup_ui for Windows: persistent backup daemon with a notification area icon
// and settings window.
#include "common/log.h"
#include "common/os_win.h"
#include "common/sha256.h"
#include "common/util.h"
#include "common/wire.h"
#include "ui/app.h"
#include "ui/panel.h"
#include "ui/platform.h"
#include "ui/tray.h"
#include "ui/win/ui_win.h"

#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <stdio.h>
#include <stdlib.h>

#include <algorithm>
#include <deque>
#include <mutex>
#include <thread>

namespace Gdiplus {  // its headers expect the min/max macros that NOMINMAX removes
using std::max;
using std::min;
}
#include <gdiplus.h>

static const UINT_PTR TICK_TIMER = 1, FIRST_TICK_TIMER = 2;

static App* g_app;
static HWND g_window;
static HWND g_dialog;
static std::mutex g_post_mu;
static std::deque<std::function<void()>> g_posted;

static void usage()
{
    printf(
        "usage: bup_ui [options]\n"
        "\n"
        "Runs bup in the background: a tray icon shows the backup state, backups run\n"
        "automatically on the configured schedule, and the window manages silos,\n"
        "backup trees and the schedule. Only one bup_ui runs per user; starting it\n"
        "again opens the window of the running one.\n"
        "\n"
        "options:\n"
        "  --background     start without opening the window (used at login)\n"
        "  --install        add bup to the Start menu and start it at login\n"
        "  --uninstall      remove both again\n"
        "  --install-overlays, --uninstall-overlays\n"
        "                   show the backup state on file icons in Explorer (asks for\n"
        "                   administrator rights)\n"
        "  --verbose        write a debug log to ~/.bup/debug_bup_ui.log\n"
        "  --version        print version information\n");
}

// ---- ui/platform.h, ui_win.h --------------------------------------------------------

HWND ui_message_window() { return g_window; }
void ui_set_dialog_window(HWND hwnd) { g_dialog = hwnd; }

void ui_post(std::function<void()> fn)
{
    {
        std::lock_guard<std::mutex> lk(g_post_mu);
        g_posted.push_back(std::move(fn));
    }
    PostMessageW(g_window, WM_UI_POST, 0, 0);
}

static void run_posted()
{
    // One at a time: a function may open a modal dialog, whose message loop
    // then runs the ones after it.
    for (;;) {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lk(g_post_mu);
            if (g_posted.empty()) return;
            fn = std::move(g_posted.front());
            g_posted.pop_front();
        }
        fn();
    }
}

void run_async(std::function<void()> work, std::function<void()> done)
{
    std::thread([work, done] {
        work();
        ui_post(done);
    }).detach();
}

static void dispatch(MSG* m)
{
    if (g_dialog && IsDialogMessageW(g_dialog, m)) return;
    TranslateMessage(m);
    DispatchMessageW(m);
}

void ui_pump_events()
{
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        if (m.message == WM_QUIT) {
            PostQuitMessage((int)m.wParam);
            return;
        }
        dispatch(&m);
    }
}

void ui_run_until(const bool* done)
{
    MSG m;
    while (!*done) {
        if (GetMessageW(&m, nullptr, 0, 0) <= 0) {
            PostQuitMessage((int)m.wParam);  // for the outer loops
            return;
        }
        dispatch(&m);
    }
}

void ui_quit() { PostQuitMessage(0); }

bool save_png(const std::string& path, int width, int height, const std::vector<unsigned>& pixels)
{
    static const CLSID PNG_ENCODER = {0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
    ULONG_PTR token;
    Gdiplus::GdiplusStartupInput in;
    if (Gdiplus::GdiplusStartup(&token, &in, nullptr) != Gdiplus::Ok) return false;
    bool ok;
    {
        Gdiplus::Bitmap bmp(width, height, width * 4, PixelFormat32bppARGB, (BYTE*)pixels.data());
        ok = bmp.Save(os_wide_native(normalize_path(path)).c_str(), &PNG_ENCODER) == Gdiplus::Ok;
    }
    Gdiplus::GdiplusShutdown(token);
    return ok;
}

// ---- main window (hidden) --------------------------------------------------------------

static void on_tick()
{
    app_refresh(g_app);
    if (g_app->decision.run && !g_app->running) {
        LOGI("schedule: %s", g_app->decision.reason.c_str());
        app_start_backup(g_app, true);
    }
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM w, LPARAM l)
{
    App* a = g_app;
    if (a && a->tray && tray_handle_message(a->tray, msg, w, l)) return 0;
    switch (msg) {
    case WM_UI_POST: run_posted(); return 0;
    case WM_UI_ACTIVATE:
        if (a) app_open_panel(a, TAB_STATUS);
        return 0;
    case WM_TIMER:
        if (w == FIRST_TICK_TIMER) KillTimer(hwnd, w);
        if (a && (w == TICK_TIMER || w == FIRST_TICK_TIMER)) on_tick();
        return 0;
    case WM_CLOSE:
        if (a) app_quit(a);
        return 0;
    case WM_ENDSESSION:
        // Logging off or shutting down. The silo discards an unfinished
        // upload, and the next backup continues from there.
        if (w && a) {
            a->cancel = true;
            LOGI("session is ending");
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, w, l);
}

static bool take_screenshots(App* a, const std::string& dir)
{
    make_dirs(dir);
    app_open_panel(a, TAB_STATUS);
    bool ok = panel_save_screenshots(a->panel, dir);
    static const char* names[] = {"ok", "busy", "warn", "error", "neutral"};
    for (int s = 0; s < 5; s++)
        for (int size : {16, 32, 64})
            ok &= tray_save_icon_png((TrayIconState)s, size,
                                     (dir + "/icon_" + names[s] + "_" + std::to_string(size) + ".png").c_str());
    std::string menu;
    for (const TrayMenuItem& it : a->menu)
        menu += it.separator ? std::string("----\n") : (it.enabled ? "" : "(disabled) ") + it.label + "\n";
    ok &= write_file_atomic(dir + "/menu.txt", menu);
    printf("screenshots %s in %s\n", ok ? "saved" : "FAILED", native_path(dir).c_str());
    return ok;
}

// bup_ui is a GUI program, so it has no console of its own; print to the one
// it was started from.
static void attach_console()
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) return;  // redirected
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
    freopen("CONOUT$", "w", stdout);
    freopen("CONOUT$", "w", stderr);
}

// Asks the running instance to open its window.
static bool activate_running(const std::wstring& title)
{
    for (int i = 0; i < 50; i++) {
        // It may still be starting up, between taking the mutex and creating the window.
        if (HWND h = FindWindowW(UI_WINDOW_CLASS, title.c_str())) {
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            AllowSetForegroundWindow(pid);
            DWORD_PTR res;
            return SendMessageTimeoutW(h, WM_UI_ACTIVATE, 0, 0, SMTO_NORMAL, 10000, &res) != 0;
        }
        Sleep(100);
    }
    return false;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    attach_console();
    os_init_process();
    bool verbose = false, background = false, install = false, uninstall = false;
    int overlays = -1;
    std::string screenshot_dir;
    std::vector<std::string> args = os_args(0, nullptr);
    for (size_t i = 0; i < args.size(); i++) {
        const std::string& arg = args[i];
        if (arg == "--verbose" || arg == "-v") verbose = true;
        else if (arg == "--background") background = true;
        else if (arg == "--install") install = true;
        else if (arg == "--uninstall") uninstall = true;
        else if (arg == "--install-overlays") overlays = 1;
        else if (arg == "--uninstall-overlays") overlays = 0;
        else if (arg == "--overlays-elevated" && i + 1 < args.size()) return (int)overlays_apply(args[i + 1] == "install");
        else if (arg == "--screenshot" && i + 1 < args.size()) screenshot_dir = normalize_path(args[++i]);
        else if (arg == "--help" || arg == "-h") {
            usage();
            return 0;
        } else if (arg == "--version") {
            printf("bup_ui %s (protocol %u)\n", BUP_VERSION_STRING, BUP_PROTOCOL_VERSION);
            return 0;
        } else {
            fprintf(stderr, "bup_ui: unknown option '%s'\n\n", arg.c_str());
            usage();
            return 2;
        }
    }
    log_init("bup_ui", verbose);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    std::string err;
    if (overlays >= 0) {
        if (!overlays_change(overlays == 1, &err)) {
            fprintf(stderr, "bup_ui: %s\n", err.c_str());
            return 1;
        }
        printf("Explorer icon overlays %s.\n%s\n", overlays ? "installed" : "removed", OVERLAYS_RESTART_HINT);
        return 0;
    }
    if (install || uninstall) {
        if (!set_launcher(install, &err) || !set_autostart(install, &err)) {
            fprintf(stderr, "bup_ui: %s\n", err.c_str());
            return 1;
        }
        printf(install ? "bup added to the Start menu and set to start at login.\n"
                       : "bup removed from the Start menu and from login startup.\n");
        return 0;
    }

    std::string home = os_fold_case(home_dir());
    std::wstring title = os_wide("bup_ui " + sha256_bytes(home.data(), home.size()).hex().substr(0, 16));
    if (screenshot_dir.empty()) {
        CreateMutexW(nullptr, FALSE, (L"Local\\" + title).c_str());  // held until the process ends
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            // Without --background, ask the other instance to show its window.
            LOGI("another instance is running; %s", background ? "exiting" : "activating it");
            return background || activate_running(title) ? 0 : 1;
        }
    }

    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_WIN95_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = inst;
    wc.lpszClassName = UI_WINDOW_CLASS;
    RegisterClassExW(&wc);
    // A real top-level window, not a message-only one: those miss the
    // "TaskbarCreated" broadcast and cannot open menus properly.
    g_window = CreateWindowExW(WS_EX_TOOLWINDOW, UI_WINDOW_CLASS, title.c_str(), WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                               inst, nullptr);
    if (!g_window) {
        fprintf(stderr, "bup_ui: cannot create a window: %s\n", os_win_error_str(GetLastError()).c_str());
        return 1;
    }

    App* a = new App();
    a->background = background;
    int tick = atoi(os_env("BUP_UI_TICK_MS").c_str());
    if (tick > 0) a->tick_ms = tick;
    TrayCallbacks cb;
    cb.activate = [a]() { app_open_panel(a, TAB_STATUS); };
    cb.menu_clicked = [a](int id) { app_menu_clicked(a, id); };
    cb.menu_about_to_show = [a]() { app_refresh(a); };
    a->tray = tray_create("bup", "bup backup", cb);
    g_app = a;
    app_refresh(a);
    if (!screenshot_dir.empty()) {
        bool ok = take_screenshots(a, screenshot_dir);
        tray_destroy(a->tray);
        return ok ? 0 : 1;
    }
    SetTimer(g_window, TICK_TIMER, (UINT)a->tick_ms, nullptr);
    // Evaluate the schedule soon after start too (e.g. a backup overdue since boot).
    SetTimer(g_window, FIRST_TICK_TIMER, (UINT)std::min(a->tick_ms, 5000), nullptr);
    LOGI("bup_ui started (tick %d ms)", a->tick_ms);
    if (!background) app_open_panel(a, TAB_STATUS);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) dispatch(&m);

    if (a->worker.joinable()) {
        if (a->running) a->worker.detach();
        else a->worker.join();
    }
    Tray* t = a->tray;
    a->tray = nullptr;
    tray_destroy(t);
    log_close();
    fflush(stdout);
    // Skip static destructors: a detached worker may still be using them.
    TerminateProcess(GetCurrentProcess(), (UINT)m.wParam);
    return 0;
}
