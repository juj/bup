#include "ui/win/form.h"
#include "common/os_win.h"
#include "ui/win/ui_win.h"

#include <windows.h>
#include <commctrl.h>
#include <uxtheme.h>

#include <algorithm>

static const wchar_t* FORM_CLASS = L"bup_ui_form";

int form_px(const Form* f, int v) { return MulDiv(v, f->dpi, 96); }

// ---- text ---------------------------------------------------------------------------

std::string ctl_text(HWND h)
{
    int n = GetWindowTextLengthW(h);
    std::wstring w((size_t)n + 1, 0);
    n = GetWindowTextW(h, &w[0], n + 1);
    w.resize((size_t)n);
    std::string s = os_utf8(w), out;
    for (char c : s)
        if (c != '\r') out += c;
    return out;
}

void ctl_set_text(HWND h, const std::string& text)
{
    if (ctl_text(h) == text) return;
    std::string crlf;
    for (char c : text) {
        if (c == '\n') crlf += '\r';
        crlf += c;
    }
    SetWindowTextW(h, os_wide(crlf).c_str());
}

bool ctl_checked(HWND h) { return SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED; }

static HFONT font_for(Form* f, HWND h) { return f->bold_set.count(h) ? f->bold : f->mono_set.count(h) ? f->mono : f->font; }

static SIZE measure(Form* f, HFONT font, const std::wstring& text, int width, UINT flags)
{
    RECT r = {0, 0, width, 0};
    HDC dc = GetDC(f->hwnd);
    HGDIOBJ old = SelectObject(dc, font);
    DrawTextW(dc, text.empty() ? L" " : text.c_str(), -1, &r, flags | DT_CALCRECT);
    SelectObject(dc, old);
    ReleaseDC(f->hwnd, dc);
    return {r.right, r.bottom};
}

static void update_fonts(Form* f)
{
    HFONT old[] = {f->font, f->bold, f->mono};
    NONCLIENTMETRICSW ncm = {};
    ncm.cbSize = sizeof ncm;
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, (UINT)f->dpi);
    f->font = CreateFontIndirectW(&ncm.lfMessageFont);
    ncm.lfMessageFont.lfWeight = FW_BOLD;
    f->bold = CreateFontIndirectW(&ncm.lfMessageFont);
    ncm.lfMessageFont.lfWeight = FW_NORMAL;
    ncm.lfMessageFont.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
    wcscpy_s(ncm.lfMessageFont.lfFaceName, L"Consolas");
    f->mono = CreateFontIndirectW(&ncm.lfMessageFont);
    for (const Row& r : f->rows)
        for (const Cell& c : r.cells) SendMessageW(c.hwnd, WM_SETFONT, (WPARAM)font_for(f, c.hwnd), TRUE);
    for (HFONT o : old)
        if (o) DeleteObject(o);
}

// ---- layout ---------------------------------------------------------------------------

static int silo_line_height(Form* f, const StatusLine& l, int width)
{
    int indent = l.color == CLR_INVALID ? 0 : form_px(f, 16);
    return measure(f, f->font, os_wide(l.text), std::max(width - indent, 1), DT_WORDBREAK | DT_NOPREFIX).cy + form_px(f, 3);
}

static int cell_height(Form* f, const Cell& c, int width)
{
    switch (c.kind) {
    case CELL_BUTTON: return form_px(f, 27);
    case CELL_CHECK: return form_px(f, 20);
    case CELL_FIELD: return form_px(f, 23);
    case CELL_SILOS: {
        int h = 0;
        for (const StatusLine& l : f->silo_lines) h += silo_line_height(f, l, width);
        return h;
    }
    case CELL_LABEL: break;
    }
    LONG style = GetWindowLongW(c.hwnd, GWL_STYLE);
    UINT flags = (style & SS_NOPREFIX) ? DT_NOPREFIX : 0;
    if (!(style & SS_ELLIPSISMASK)) flags |= DT_WORDBREAK;
    wchar_t text[4096];
    GetWindowTextW(c.hwnd, text, ARRAYSIZE(text));
    return measure(f, font_for(f, c.hwnd), text, width, flags).cy;
}

static std::vector<int> cell_widths(Form* f, const Row& r, int width)
{
    std::vector<int> w;
    int used = 0, fills = 0;
    for (size_t i = 0; i < r.cells.size(); i++) {
        const Cell& c = r.cells[i];
        if (i) used += form_px(f, c.gap);
        int cw = 0;
        if (c.width == WIDTH_FILL) fills++;
        else if (c.width > 0) cw = form_px(f, c.width);
        else {
            cw = measure(f, font_for(f, c.hwnd), os_wide(ctl_text(c.hwnd)), 0, DT_SINGLELINE).cx;
            if (c.kind == CELL_BUTTON) cw = std::max(cw + form_px(f, 24), form_px(f, 84));
            if (c.kind == CELL_CHECK) cw += form_px(f, 22);
            if (f->shield.count(c.hwnd)) cw += form_px(f, 20);
        }
        used += cw;
        w.push_back(cw);
    }
    for (size_t i = 0; i < r.cells.size(); i++)
        if (r.cells[i].width == WIDTH_FILL) w[i] = std::max((width - used) / fills, 1);
    return w;
}

static int row_height(Form* f, const Row& r, const std::vector<int>& widths)
{
    int h = form_px(f, r.min_height);
    if (r.min_height == 0)
        for (size_t i = 0; i < r.cells.size(); i++) h = std::max(h, cell_height(f, r.cells[i], widths[i]));
    return h;
}

int form_needed_height(Form* f, int client_width)
{
    int m = form_px(f, f->margin), h = 2 * m;
    for (size_t i = 0; i < f->rows.size(); i++) {
        const Row& r = f->rows[i];
        h += (i ? form_px(f, r.above) : 0) + row_height(f, r, cell_widths(f, r, client_width - 2 * m));
    }
    return h;
}

void form_layout(Form* f)
{
    RECT rc;
    GetClientRect(f->hwnd, &rc);
    if (rc.right <= 0) return;
    int m = form_px(f, f->margin), width = rc.right - 2 * m, grows = 0;
    for (const Row& r : f->rows) grows += r.grow;
    int extra = grows ? std::max(0, (int)rc.bottom - form_needed_height(f, rc.right)) / grows : 0;
    int y = m;
    for (size_t i = 0; i < f->rows.size(); i++) {
        const Row& r = f->rows[i];
        std::vector<int> w = cell_widths(f, r, width);
        int h = row_height(f, r, w) + (r.grow ? extra : 0), x = m;
        if (i) y += form_px(f, r.above);
        for (size_t k = 0; k < r.cells.size(); k++) {
            const Cell& c = r.cells[k];
            if (k) x += form_px(f, c.gap);
            int ch = r.min_height ? h : std::min(h, cell_height(f, c, w[k]));
            SetWindowPos(c.hwnd, nullptr, x, y + (h - ch) / 2, w[k], ch, SWP_NOZORDER | SWP_NOACTIVATE);
            InvalidateRect(c.hwnd, nullptr, TRUE);
            x += w[k];
        }
        y += h;
    }
    if (f->on_layout) f->on_layout();
}

// ---- painting ---------------------------------------------------------------------------

static void draw_silo_lines(Form* f, const DRAWITEMSTRUCT* di)
{
    HDC dc = di->hDC;
    RECT r = di->rcItem;
    FillRect(dc, &r, GetSysColorBrush(COLOR_WINDOW));
    HGDIOBJ old_font = SelectObject(dc, f->font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
    int line = measure(f, f->font, L"X", 0, DT_SINGLELINE).cy, y = r.top;
    for (const StatusLine& l : f->silo_lines) {
        int h = silo_line_height(f, l, r.right - r.left), x = r.left;
        if (l.color != CLR_INVALID) {
            int d = form_px(f, 9), top = y + (line - d) / 2;
            HBRUSH b = CreateSolidBrush(l.color);
            HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, GetStockObject(NULL_PEN));
            Ellipse(dc, x, top, x + d + 1, top + d + 1);
            SelectObject(dc, ob);
            SelectObject(dc, op);
            DeleteObject(b);
            x += form_px(f, 16);
        }
        RECT tr = {x, y, r.right, y + h};
        DrawTextW(dc, os_wide(l.text).c_str(), -1, &tr, DT_WORDBREAK | DT_NOPREFIX);
        y += h;
    }
    SelectObject(dc, old_font);
}

// ---- window procedure ----------------------------------------------------------------------

static LRESULT CALLBACK form_proc(HWND hwnd, UINT msg, WPARAM w, LPARAM l)
{
    Form* f = (Form*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!f) return DefWindowProcW(hwnd, msg, w, l);
    bool page = (GetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD) != 0;
    switch (msg) {
    case WM_SIZE:
        if (w != SIZE_MINIMIZED) form_layout(f);
        return 0;
    case WM_GETMINMAXINFO:
        if (f->min_width) {
            RECT r = {0, 0, form_px(f, f->min_width), form_px(f, f->min_height)};
            AdjustWindowRectExForDpi(&r, (DWORD)GetWindowLongW(hwnd, GWL_STYLE), FALSE, 0, (UINT)f->dpi);
            ((MINMAXINFO*)l)->ptMinTrackSize = {r.right - r.left, r.bottom - r.top};
        }
        return 0;
    case WM_DPICHANGED: {
        f->dpi = HIWORD(w);
        update_fonts(f);
        const RECT* r = (const RECT*)l;
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        form_layout(f);
        return 0;
    }
    case WM_DPICHANGED_AFTERPARENT:
        f->dpi = (int)GetDpiForWindow(hwnd);
        update_fonts(f);
        form_layout(f);
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE) {
            HWND focus = GetFocus();
            if (focus && IsChild(hwnd, focus)) f->last_focus = focus;
            ui_set_dialog_window(nullptr);
        } else {
            ui_set_dialog_window(hwnd);
        }
        break;
    case WM_SETFOCUS:
        if (page) break;
        if (f->last_focus && IsWindowVisible(f->last_focus) && IsWindowEnabled(f->last_focus)) SetFocus(f->last_focus);
        else if (HWND first = GetNextDlgTabItem(hwnd, nullptr, FALSE)) SetFocus(first);
        return 0;
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)w;
        SetBkColor(dc, GetSysColor(COLOR_WINDOW));
        SetTextColor(dc, f->dim.count((HWND)l) ? RGB(96, 96, 96) : GetSysColor(COLOR_WINDOWTEXT));
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    }
    case WM_CTLCOLORBTN: return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_DRAWITEM: draw_silo_lines(f, (const DRAWITEMSTRUCT*)l); return TRUE;
    case WM_COMMAND:
        if (page) return SendMessageW(GetAncestor(hwnd, GA_ROOT), msg, w, l);
        if (f->on_command) f->on_command(LOWORD(w), HIWORD(w), (HWND)l);
        return 0;
    case WM_NOTIFY:
        if (page) return SendMessageW(GetAncestor(hwnd, GA_ROOT), msg, w, l);
        return f->on_notify ? f->on_notify((NMHDR*)l) : 0;
    case WM_TIMER:
        if (f->on_timer) f->on_timer((UINT_PTR)w);
        return 0;
    case DM_GETDEFID: return f->default_id ? MAKELONG(f->default_id, DC_HASDEFID) : 0;
    case WM_CLOSE:
        if (f->on_close) f->on_close();
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
    }
    return DefWindowProcW(hwnd, msg, w, l);
}

void form_create(Form* f, const std::string& title, HWND parent, bool page)
{
    static ATOM cls;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!cls) {
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = form_proc;
        wc.hInstance = inst;
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                       GetSystemMetrics(SM_CYSMICON), 0);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = FORM_CLASS;
        cls = RegisterClassExW(&wc);
    }
    DWORD style = page ? WS_CHILD | WS_CLIPCHILDREN
                       : WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    if (!page && parent) style &= ~(DWORD)(WS_MINIMIZEBOX | WS_MAXIMIZEBOX);  // a dialog
    f->hwnd = CreateWindowExW(WS_EX_CONTROLPARENT, FORM_CLASS, os_wide(title).c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT,
                              0, 0, parent, nullptr, inst, nullptr);
    f->dpi = (int)GetDpiForWindow(f->hwnd);
    update_fonts(f);
    SetWindowLongPtrW(f->hwnd, GWLP_USERDATA, (LONG_PTR)f);
}

void form_destroy(Form* f)
{
    HWND owner = GetWindow(f->hwnd, GW_OWNER);
    if (owner) {
        // Before destroying: Windows would otherwise pick any window to activate next.
        EnableWindow(owner, TRUE);
        if (GetActiveWindow() == f->hwnd) SetActiveWindow(owner);
    }
    DestroyWindow(f->hwnd);
    f->hwnd = nullptr;
    for (HFONT h : {f->font, f->bold, f->mono}) DeleteObject(h);
    f->font = f->bold = f->mono = nullptr;
}

void form_size_and_center(Form* f, int width, int height)
{
    DWORD style = (DWORD)GetWindowLongW(f->hwnd, GWL_STYLE);
    int cw = form_px(f, width);
    RECT r = {0, 0, cw, std::max(form_px(f, height), form_needed_height(f, cw))};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, (UINT)f->dpi);
    HWND owner = GetWindow(f->hwnd, GW_OWNER);
    MONITORINFO mi = {};
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromWindow(owner ? owner : f->hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    RECT o = mi.rcWork;
    if (owner && IsWindowVisible(owner) && !IsIconic(owner)) GetWindowRect(owner, &o);
    int w = std::min(r.right - r.left, mi.rcWork.right - mi.rcWork.left);
    int h = std::min(r.bottom - r.top, mi.rcWork.bottom - mi.rcWork.top);
    int x = std::max(mi.rcWork.left, std::min((o.left + o.right - w) / 2, mi.rcWork.right - w));
    int y = std::max(mi.rcWork.top, std::min((o.top + o.bottom - h) / 2, mi.rcWork.bottom - h));
    SetWindowPos(f->hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

void form_grow_to_fit(Form* f)
{
    RECT c, r;
    GetClientRect(f->hwnd, &c);
    GetWindowRect(f->hwnd, &r);
    int missing = form_needed_height(f, c.right) - c.bottom;
    if (missing > 0)
        SetWindowPos(f->hwnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top + missing,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    else form_layout(f);
}

void form_run_modal(Form* f, const bool* done)
{
    if (HWND owner = GetWindow(f->hwnd, GW_OWNER)) EnableWindow(owner, FALSE);
    ShowWindow(f->hwnd, SW_SHOW);
    ui_run_until(done);
}

// ---- controls -----------------------------------------------------------------------------

Row* form_row(Form* f, int above, int min_height, bool grow)
{
    f->rows.push_back(Row{{}, above, min_height, grow});
    return &f->rows.back();
}

static HWND add_control(Form* f, const wchar_t* cls, const std::string& text, DWORD style, DWORD ex, int id, CellKind kind,
                        int width, int gap = 8)
{
    HWND h = CreateWindowExW(ex, cls, L"", WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, f->hwnd, (HMENU)(INT_PTR)id,
                             GetModuleHandleW(nullptr), nullptr);
    SendMessageW(h, WM_SETFONT, (WPARAM)f->font, FALSE);
    ctl_set_text(h, text);
    f->rows.back().cells.push_back(Cell{h, kind, width, gap});
    return h;
}

static void set_font(Form* f, HWND h) { SendMessageW(h, WM_SETFONT, (WPARAM)font_for(f, h), FALSE); }

HWND form_label(Form* f, const std::string& text, int width, DWORD style, int gap)
{
    return add_control(f, L"STATIC", text, style, 0, 0, CELL_LABEL, width, gap);
}

HWND form_dim_label(Form* f, const std::string& text)
{
    HWND h = form_label(f, text, WIDTH_FILL, SS_NOPREFIX);
    f->dim.insert(h);
    return h;
}

HWND form_button(Form* f, const std::string& text, int id)
{
    return add_control(f, L"BUTTON", text, WS_TABSTOP | (id == f->default_id ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON), 0, id,
                       CELL_BUTTON, WIDTH_AUTO);
}

HWND form_check(Form* f, const std::string& text, int id, bool checked)
{
    HWND h = add_control(f, L"BUTTON", text, WS_TABSTOP | BS_AUTOCHECKBOX, 0, id, CELL_CHECK, WIDTH_FILL);
    SendMessageW(h, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
    return h;
}

HWND form_edit(Form* f, const std::string& text, int width, DWORD style, int id)
{
    return add_control(f, L"EDIT", text, WS_TABSTOP | ES_AUTOHSCROLL | style, WS_EX_CLIENTEDGE, id, CELL_FIELD, width);
}

HWND form_editor(Form* f, const std::string& text, int id, DWORD style)
{
    HWND h = add_control(f, L"EDIT", "", WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL | style, WS_EX_CLIENTEDGE,
                         id, CELL_FIELD, WIDTH_FILL);
    f->mono_set.insert(h);
    set_font(f, h);
    SendMessageW(h, EM_SETLIMITTEXT, 0, 0);
    ctl_set_text(h, text);
    return h;
}

HWND form_number(Form* f, int value, int lo, int hi, int step, int id)
{
    HWND edit = form_edit(f, "", 56, ES_NUMBER | ES_RIGHT, id);
    SendMessageW(edit, EM_SETLIMITTEXT, 5, 0);
    HWND ud = add_control(f, UPDOWN_CLASSW, "", UDS_SETBUDDYINT | UDS_ARROWKEYS | UDS_NOTHOUSANDS, 0, 0, CELL_FIELD, 18, 0);
    SendMessageW(ud, UDM_SETBUDDY, (WPARAM)edit, 0);
    SendMessageW(ud, UDM_SETRANGE32, (WPARAM)lo, hi);
    UDACCEL accel = {0, (UINT)step};
    SendMessageW(ud, UDM_SETACCEL, 1, (LPARAM)&accel);
    SendMessageW(ud, UDM_SETPOS32, 0, value);
    return edit;
}

HWND form_list(Form* f, int id, bool checkboxes)
{
    HWND h = add_control(f, WC_LISTVIEWW, "", WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER,
                         WS_EX_CLIENTEDGE, id, CELL_FIELD, WIDTH_FILL);
    SetWindowTheme(h, L"Explorer", nullptr);
    ListView_SetExtendedListViewStyle(h, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP | LVS_EX_INFOTIP |
                                             (checkboxes ? LVS_EX_CHECKBOXES : 0));
    return h;
}

HWND form_silo_lines(Form* f)
{
    return add_control(f, L"STATIC", "", SS_OWNERDRAW, 0, 0, CELL_SILOS, WIDTH_FILL);
}
