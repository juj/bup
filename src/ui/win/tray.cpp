#include "ui/tray.h"
#include "common/log.h"
#include "common/os_win.h"
#include "ui/win/ui_win.h"

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>

#include <math.h>

#include <algorithm>

static const UINT ICON_ID = 1;
static const UINT_PTR RETRY_TIMER = 100;

struct Tray {
    HWND hwnd;
    UINT taskbar_created;
    TrayCallbacks cb;
    std::vector<TrayMenuItem> items;
    TrayIconState state = TRAY_ICON_NEUTRAL;
    HICON icon = nullptr;
    std::string tip;
    bool registered = false;
    bool menu_open = false;
};

// ---- icon drawing ----------------------------------------------------------------

struct Pt { double x, y; };

static double segment_distance(double px, double py, Pt a, Pt b)
{
    double dx = b.x - a.x, dy = b.y - a.y;
    double t = ((px - a.x) * dx + (py - a.y) * dy) / (dx * dx + dy * dy);
    t = std::max(0.0, std::min(1.0, t));
    return hypot(px - a.x - t * dx, py - a.y - t * dy);
}

// A filled disk in the state colour with a white glyph: a check mark when
// up to date, "!" on errors/overdue, an upward arrow otherwise. Coordinates
// are on a 16x16 grid. Pixels are BGRA with straight alpha.
static std::vector<unsigned> draw_icon(TrayIconState s, int size)
{
    static const int SS = 5;  // supersampling per axis
    unsigned color;
    switch (s) {
    case TRAY_ICON_OK: color = 0x2E8F3D; break;
    case TRAY_ICON_BUSY: color = 0x2173D9; break;
    case TRAY_ICON_WARN: color = 0xED850D; break;
    case TRAY_ICON_ERROR: color = 0xCC2B2B; break;
    default: color = 0x808085; break;
    }
    auto glyph = [&](double x, double y) {
        double d;
        if (s == TRAY_ICON_OK) {
            d = std::min(segment_distance(x, y, {4.6, 8.4}, {7.0, 10.8}), segment_distance(x, y, {7.0, 10.8}, {11.4, 5.6}));
        } else if (s == TRAY_ICON_ERROR || s == TRAY_ICON_WARN) {
            if (hypot(x - 8, y - 11.7) < 1.15) return true;
            d = segment_distance(x, y, {8, 4.2}, {8, 9});
        } else {
            d = segment_distance(x, y, {8, 11.8}, {8, 4.6});
            d = std::min(d, segment_distance(x, y, {5.2, 7.6}, {8, 4.4}));
            d = std::min(d, segment_distance(x, y, {8, 4.4}, {10.8, 7.6}));
        }
        return d < 0.95;
    };
    std::vector<unsigned> px((size_t)size * size);
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int i = 0; i < SS * SS; i++) {
                double u = (x + (i % SS + 0.5) / SS) * 16 / size, v = (y + (i / SS + 0.5) / SS) * 16 / size;
                double d = hypot(u - 8, v - 8);
                if (d > 7.5) continue;
                unsigned c = d > 7.0 || glyph(u, v) ? 0xFFFFFF : color;
                r += c >> 16, g += (c >> 8) & 255, b += c & 255, n++;
            }
            if (n) px[(size_t)y * size + x] = (n * 255 / (SS * SS)) << 24 | (r / n) << 16 | (g / n) << 8 | (b / n);
        }
    return px;
}

static HICON create_icon(TrayIconState s, int size)
{
    std::vector<unsigned> px = draw_icon(s, size);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    ICONINFO ii = {TRUE, 0, 0, nullptr, nullptr};
    ii.hbmColor = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (bits) memcpy(bits, px.data(), px.size() * 4);
    ii.hbmMask = CreateBitmap(size, size, 1, 1, nullptr);
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(ii.hbmColor);
    DeleteObject(ii.hbmMask);
    return icon;
}

bool tray_save_icon_png(TrayIconState state, int size, const char* path)
{
    return save_png(path, size, size, draw_icon(state, size));
}

// ---- notification area -------------------------------------------------------------

static void fill_text(wchar_t* dst, size_t cap, const std::string& text)
{
    std::wstring w = os_wide(text);
    if (w.size() >= cap) {
        w.resize(cap - 2);
        if (IS_HIGH_SURROGATE(w.back())) w.pop_back();
        w += L'\x2026';
    }
    wcscpy_s(dst, cap, w.c_str());
}

static bool notify(Tray* t, DWORD message)
{
    NOTIFYICONDATAW nd = {};
    nd.cbSize = sizeof nd;
    nd.hWnd = t->hwnd;
    nd.uID = ICON_ID;
    nd.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nd.uCallbackMessage = WM_UI_TRAY;
    nd.hIcon = t->icon;
    fill_text(nd.szTip, ARRAYSIZE(nd.szTip), t->tip);
    if (message == NIM_SETVERSION) nd.uVersion = NOTIFYICON_VERSION_4;
    return Shell_NotifyIconW(message, &nd) != FALSE;
}

// The taskbar may not exist yet at login, and is recreated when Explorer restarts.
static void add_icon(Tray* t)
{
    notify(t, NIM_DELETE);
    t->registered = notify(t, NIM_ADD);
    if (t->registered) {
        notify(t, NIM_SETVERSION);
        KillTimer(t->hwnd, RETRY_TIMER);
        LOGI("tray: icon added to the notification area");
    } else {
        SetTimer(t->hwnd, RETRY_TIMER, 2000, nullptr);
    }
}

static void update_icon(Tray* t)
{
    if (t->registered && !notify(t, NIM_MODIFY)) add_icon(t);
}

Tray* tray_create(const char*, const char* title, const TrayCallbacks& cb)
{
    Tray* t = new Tray();
    t->hwnd = ui_message_window();
    t->cb = cb;
    t->tip = title;
    t->taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    t->icon = create_icon(t->state, GetSystemMetrics(SM_CXSMICON));
    add_icon(t);
    return t;
}

void tray_destroy(Tray* t)
{
    if (!t) return;
    notify(t, NIM_DELETE);
    KillTimer(t->hwnd, RETRY_TIMER);
    DestroyIcon(t->icon);
    delete t;
}

void tray_set_menu(Tray* t, const std::vector<TrayMenuItem>& items) { t->items = items; }

void tray_set_icon(Tray* t, TrayIconState state)
{
    if (t->state == state) return;
    t->state = state;
    HICON old = t->icon;
    t->icon = create_icon(state, GetSystemMetrics(SM_CXSMICON));
    update_icon(t);
    DestroyIcon(old);
}

void tray_set_tooltip(Tray* t, const std::string& title, const std::string& text)
{
    std::string tip = title + "\n" + text;
    if (t->tip == tip) return;
    t->tip = tip;
    update_icon(t);
}

bool tray_is_registered(Tray* t) { return t->registered; }

// ---- menu ------------------------------------------------------------------------

static void show_menu(Tray* t, int x, int y)
{
    if (t->menu_open) return;
    t->menu_open = true;
    if (t->cb.menu_about_to_show) t->cb.menu_about_to_show();
    HMENU menu = CreatePopupMenu();
    for (const TrayMenuItem& it : t->items) {
        if (it.separator) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            continue;
        }
        std::wstring label;
        for (wchar_t c : os_wide(it.label)) label += c == L'&' ? std::wstring(L"&&") : std::wstring(1, c);
        AppendMenuW(menu, MF_STRING | (it.enabled ? 0 : MF_GRAYED), (UINT_PTR)it.id, label.c_str());
    }
    // Without a foreground window the menu would not close on a click elsewhere.
    SetForegroundWindow(t->hwnd);
    int id = TrackPopupMenuEx(menu,
                              TPM_RETURNCMD | TPM_RIGHTBUTTON |
                                  (GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN),
                              x, y, t->hwnd, nullptr);
    PostMessageW(t->hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
    t->menu_open = false;
    if (id) {
        LOGI("tray menu: item %d clicked", id);
        if (t->cb.menu_clicked) t->cb.menu_clicked(id);
    }
}

bool tray_handle_message(Tray* t, UINT msg, WPARAM w, LPARAM l)
{
    if (msg == t->taskbar_created) {
        LOGI("tray: taskbar was (re)created");
        add_icon(t);
        return true;
    }
    if (msg == WM_TIMER && w == RETRY_TIMER) {
        add_icon(t);
        return true;
    }
    if (msg != WM_UI_TRAY) return false;
    switch (LOWORD(l)) {
    case NIN_SELECT:
    case NIN_KEYSELECT:
        if (t->cb.activate) t->cb.activate();
        break;
    case WM_CONTEXTMENU: show_menu(t, GET_X_LPARAM(w), GET_Y_LPARAM(w)); break;
    }
    return true;
}
