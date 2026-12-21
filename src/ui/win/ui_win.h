// Shared by the Windows parts of bup_ui.
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

struct Tray;

// Class of the hidden top-level window that receives tray events, posted
// functions and requests from other bup_ui processes. Its title identifies
// the user's home directory, so instances for different homes coexist.
#define UI_WINDOW_CLASS L"bup_ui_main"
enum : UINT {
    WM_UI_POST = WM_APP + 1,
    WM_UI_ACTIVATE,  // sent by a second bup_ui: open the window
    WM_UI_TRAY,      // notification area callback
};

HWND ui_message_window();
// The window whose keyboard navigation the main loop handles.
void ui_set_dialog_window(HWND hwnd);
// Handles events until *done (or the program quits).
void ui_run_until(const bool* done);
// Runs `work` on a thread and then `done` on the UI thread.
void run_async(std::function<void()> work, std::function<void()> done);

// Lets the tray see messages of the main window; true if handled.
bool tray_handle_message(Tray* t, UINT msg, WPARAM w, LPARAM l);

// 32-bit BGRA pixels, top row first.
bool save_png(const std::string& path, int width, int height, const std::vector<unsigned>& pixels);

// ---- Explorer overlays (desktop.cpp) ---------------------------------------------------

bool overlays_installed();
// Asks for administrator rights (UAC) and (un)registers bup_overlay.dll.
// Blocks until done.
bool overlays_change(bool install, std::string* err);
// The part that runs elevated. Returns a Win32 error code.
unsigned long overlays_apply(bool install);
extern const char* const OVERLAYS_RESTART_HINT;
