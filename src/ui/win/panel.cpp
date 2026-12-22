// The settings window on Windows. Same tabs, dialogs and texts as gtk/panel.cpp.
#include "ui/panel.h"
#include "client/session.h"
#include "common/log.h"
#include "common/net.h"
#include "common/os_win.h"
#include "common/tls.h"
#include "common/util.h"
#include "common/wire.h"
#include "ui/platform.h"
#include "ui/win/form.h"
#include "ui/win/ui_win.h"

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>

#include <openssl/ssl.h>

#include <algorithm>
#include <memory>

static const COLORREF RED = RGB(0xC6, 0x28, 0x28), ORANGE = RGB(0xE6, 0x51, 0x00), GREEN = RGB(0x2E, 0x7D, 0x32);
static const int TABS = 4;
static const UINT_PTR SCHEDULE_TIMER = 1;
static const int MAX_LOG_LINES = 5000;

enum ControlId {
    ID_TABS = 1000,
    ID_BACKUP_NOW,
    ID_CANCEL_BACKUP,
    ID_LOG,
    ID_SILO_LIST,
    ID_SILO_ADD,
    ID_SILO_EDIT,
    ID_SILO_TEST,
    ID_SILO_REMOVE,
    ID_TREE_LIST,
    ID_TREE_ADD,
    ID_TREE_EDIT,
    ID_TREE_OPEN,
    ID_TREE_REMOVE,
    ID_GLOBAL_IGNORE,
    ID_OVERLAYS,
    ID_SCHED_ENABLED,
    ID_SCHED_INTERVAL,
    ID_SCHED_IDLE,
    ID_AUTOSTART,
    ID_RULES_HIDDEN,
};

struct Panel {
    App* app;
    Form win;
    Form pages[TABS];
    HWND tabs;

    HWND silos_view, summary, backup_btn, cancel_btn, log_view;
    HWND silo_list, silo_test_btn;
    std::vector<std::string> silo_rows;  // names, by list index
    HWND tree_list, global_ignore, overlays_label, overlays_btn;
    std::vector<std::string> tree_rows;
    HWND sched_enabled, sched_interval, sched_idle, sched_autostart, sched_info;
    bool sched_pending = false;  // typed numbers not saved yet
    bool updating = false;
};

// ---- helpers ----------------------------------------------------------------------

static std::string join_lines(const std::vector<std::string>& v, const char* sep = "\n")
{
    std::string out;
    for (const std::string& s : v) out += (out.empty() ? "" : sep) + s;
    return out;
}

static std::vector<std::string> split_lines(const std::string& text)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i <= text.size()) {
        size_t j = text.find('\n', i);
        if (j == std::string::npos) j = text.size();
        std::string line = text.substr(i, j - i);
        i = j + 1;
        size_t a = line.find_first_not_of(" \t\r"), b = line.find_last_not_of(" \t\r");
        if (a == std::string::npos) continue;
        line = line.substr(a, b - a + 1);
        if (line[0] == '#') continue;
        out.push_back(line);
    }
    return out;
}

// The window that a new dialog belongs to: the panel, or its open dialog.
static HWND active_window(Panel* p) { return GetLastActivePopup(p->win.hwnd); }

static void show_message(HWND owner, PCWSTR icon, const std::string& primary, const std::string& secondary = "")
{
    TaskDialog(owner, nullptr, L"bup backup", os_wide(primary).c_str(), os_wide(secondary).c_str(), TDCBF_CLOSE_BUTTON, icon,
               nullptr);
}

// With `check_text`, shows a check box and stores its state in *checked.
static bool confirm(HWND owner, const std::string& primary, const std::string& secondary, const char* ok_label,
                    const std::string& check_text = "", bool* checked = nullptr)
{
    std::wstring wp = os_wide(primary), ws = os_wide(secondary), wo = os_wide(ok_label), wc = os_wide(check_text);
    TASKDIALOG_BUTTON ok = {IDOK, wo.c_str()};
    TASKDIALOGCONFIG c = {};
    c.cbSize = sizeof c;
    c.hwndParent = owner;
    c.dwFlags = TDF_POSITION_RELATIVE_TO_WINDOW | TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = L"bup backup";
    c.pszMainInstruction = wp.c_str();
    c.pszContent = ws.c_str();
    c.cButtons = 1;
    c.pButtons = &ok;
    c.nDefaultButton = IDCANCEL;
    if (!check_text.empty()) c.pszVerificationText = wc.c_str();
    int button = 0;
    BOOL check = FALSE;
    if (TaskDialogIndirect(&c, &button, nullptr, &check) != S_OK) return false;
    if (checked) *checked = check != FALSE;
    return button == IDOK;
}

// A page's text changed: place its controls again.
static void set_label(Form* page, HWND label, const std::string& text)
{
    if (ctl_text(label) == text) return;
    ctl_set_text(label, text);
    form_layout(page);
}

static void enable(HWND h, bool on)
{
    if ((IsWindowEnabled(h) != FALSE) == on) return;
    // A disabled control would swallow the keyboard focus.
    if (!on && GetFocus() == h) SetFocus(GetNextDlgTabItem(GetAncestor(h, GA_ROOT), h, FALSE));
    EnableWindow(h, on);
}

static void add_column(HWND list, int index, const wchar_t* title)
{
    LVCOLUMNW c = {};
    c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
    c.pszText = (wchar_t*)title;
    c.cx = 60;
    c.iSubItem = index;
    ListView_InsertColumn(list, index, &c);
}

// Widths are 96-dpi; the one that is 0 gets what is left.
static void size_columns(Form* page, HWND list, const std::vector<int>& widths)
{
    RECT r;
    GetClientRect(list, &r);
    int rest = r.right;
    for (int w : widths) rest -= form_px(page, w);
    for (size_t i = 0; i < widths.size(); i++)
        ListView_SetColumnWidth(list, (int)i, widths[i] ? form_px(page, widths[i]) : std::max(rest, form_px(page, 100)));
}

static void set_cell(HWND list, int row, int col, const std::string& text)
{
    std::wstring w = os_wide(text);
    if (col == 0) {
        LVITEMW it = {};
        it.mask = LVIF_TEXT;
        it.iItem = row;
        it.pszText = &w[0];
        ListView_InsertItem(list, &it);
    } else {
        ListView_SetItemText(list, row, col, &w[0]);
    }
}

static const std::string* selected(HWND list, const std::vector<std::string>& rows)
{
    int i = ListView_GetNextItem(list, -1, LVNI_SELECTED);
    return i >= 0 && (size_t)i < rows.size() ? &rows[(size_t)i] : nullptr;
}

static void select_row(HWND list, int i)
{
    ListView_SetItemState(list, i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    ListView_EnsureVisible(list, i, FALSE);
}

// ---- status tab ---------------------------------------------------------------------

static void build_status_tab(Panel* p, Form* f)
{
    form_row(f);
    p->silos_view = form_silo_lines(f);
    form_row(f);
    p->summary = form_dim_label(f, "");
    form_row(f);
    p->backup_btn = form_button(f, "&Backup now", ID_BACKUP_NOW);
    p->cancel_btn = form_button(f, "&Cancel backup", ID_CANCEL_BACKUP);
    ShowWindow(p->cancel_btn, SW_HIDE);
    form_row(f, 14);
    HWND title = form_label(f, "Backup activity");
    f->bold_set.insert(title);
    SendMessageW(title, WM_SETFONT, (WPARAM)f->bold, FALSE);
    form_row(f, 6, 100, true);
    p->log_view = form_editor(f, "", ID_LOG, ES_READONLY);
}

void panel_update_status(Panel* p)
{
    App* a = p->app;
    std::vector<StatusLine> lines;
    if (!a->cfg_error.empty()) lines.push_back({RED, "Configuration error: " + a->cfg_error});
    if (a->statuses.empty()) lines.push_back({CLR_INVALID, "No silos configured yet. Add one on the Silos tab."});
    for (const SiloStatus& s : a->statuses)
        lines.push_back({(s.last_attempt && !s.last_attempt_ok) ? RED : s.never ? ORANGE : GREEN, silo_status_line(s)});
    Form* f = &p->pages[TAB_STATUS];
    bool same = lines.size() == f->silo_lines.size();
    std::string text;  // for screen readers
    for (size_t i = 0; i < lines.size(); i++) {
        same = same && lines[i].color == f->silo_lines[i].color && lines[i].text == f->silo_lines[i].text;
        text += (i ? "\n" : "") + lines[i].text;
    }
    if (!same) {
        f->silo_lines = lines;
        ctl_set_text(p->silos_view, text);
        form_layout(f);
    }

    set_label(f, p->summary,
              trees_line(a->trees.size()) + ". " + (a->running ? "A backup is in progress." : a->decision.reason + "."));
    // In this order, so that the keyboard focus can move between the two.
    if (a->running) ShowWindow(p->cancel_btn, SW_SHOWNA);
    enable(p->backup_btn, !a->running && !a->statuses.empty() && !a->trees.empty());
    if (!a->running) {
        if (GetFocus() == p->cancel_btn) SetFocus(p->backup_btn);
        ShowWindow(p->cancel_btn, SW_HIDE);
    }

    // Schedule tab info line.
    std::string info = a->decision.reason + ".";
    if (a->idle_seconds >= 0)
        info += "\nIdle detection (" + a->idle_source + "): idle for " + std::to_string(a->idle_seconds / 60) + " min.";
    else
        info += "\nThe desktop does not report idle time; due backups start right away.";
    set_label(&p->pages[TAB_SCHEDULE], p->sched_info, info);
}

void panel_append_log(Panel* p, const std::string& line)
{
    HWND h = p->log_view;
    // Keep the view bounded.
    if (SendMessageW(h, EM_GETLINECOUNT, 0, 0) > MAX_LOG_LINES) {
        SendMessageW(h, EM_SETSEL, 0, SendMessageW(h, EM_LINEINDEX, 1000, 0));
        SendMessageW(h, EM_REPLACESEL, FALSE, (LPARAM)L"");
    }
    int end = GetWindowTextLengthW(h);
    SendMessageW(h, EM_SETSEL, (WPARAM)end, end);
    SendMessageW(h, EM_REPLACESEL, FALSE, (LPARAM)os_wide(line + "\r\n").c_str());
    SendMessageW(h, WM_VSCROLL, SB_BOTTOM, 0);
}

void panel_clear_log(Panel* p) { SetWindowTextW(p->log_view, L""); }

// ---- silos tab ---------------------------------------------------------------------

struct SiloDialog {
    Panel* p;
    Form form;
    HWND name, host, port, account, password, enabled, status, ok, cancel;
    bool is_new;
    SiloEntry orig;
    bool busy = false;
    bool done = false;
};
typedef std::shared_ptr<SiloDialog> SiloDialogPtr;  // outlives the window if a login is still running

static void silo_dialog_set_busy(SiloDialog* d, bool busy, const std::string& status)
{
    d->busy = busy;
    for (HWND w : {d->name, d->host, d->port, d->account, d->password, d->enabled, d->ok, d->cancel}) EnableWindow(w, !busy);
    ctl_set_text(d->status, status);
    form_grow_to_fit(&d->form);
    if (!busy) SetFocus(d->ok);
}

static void silo_dialog_save(SiloDialog* d, const SiloEntry& e)
{
    std::string err;
    std::string orig_name = d->is_new ? "" : d->orig.name;
    bool ok = app_modify_config(
        d->p->app,
        [&](GlobalConfig& g) {
            bool replaced = false;
            for (SiloEntry& s : g.silos)
                if (!orig_name.empty() && s.name == orig_name) {
                    s = e;
                    replaced = true;
                }
            if (!replaced) g.silos.push_back(e);
        },
        &err);
    if (!ok) {
        silo_dialog_set_busy(d, false, err);
        return;
    }
    panel_reload_lists(d->p);
    d->done = true;
    PostMessageW(d->form.hwnd, WM_NULL, 0, 0);
}

// Logs in and out. *err is empty on success.
static void try_login(const SiloEntry& e, std::string* silo_name, std::string* err)
{
    SSL_CTX* ctx = tls_client_ctx(err);
    Conn c;
    if (ctx && silo_connect(e, ctx, &c, silo_name, err)) {
        silo_disconnect(&c);
        err->clear();
    } else if (err->empty()) {
        *err = "cannot connect";
    }
    if (ctx) SSL_CTX_free(ctx);
}

static void silo_dialog_login(SiloDialogPtr d, SiloEntry e)
{
    silo_dialog_set_busy(d.get(), true, "Logging in to " + e.host + "...");
    auto err = std::make_shared<std::string>();
    run_async(
        [e, err] {
            std::string name;
            try_login(e, &name, err.get());
        },
        [d, e, err] {
            if (d->done) return;
            if (err->empty()) silo_dialog_save(d.get(), e);
            else silo_dialog_set_busy(d.get(), false, "Login failed: " + *err);
        });
}

static void silo_dialog_ok(SiloDialogPtr d)
{
    SiloEntry e = d->orig;
    e.name = ctl_text(d->name);
    e.host = ctl_text(d->host);
    int port = atoi(ctl_text(d->port).c_str());
    e.account = ctl_text(d->account);
    std::string pw = ctl_text(d->password);
    if (!pw.empty() || d->is_new) e.password = pw;
    e.enabled = ctl_checked(d->enabled);

    std::string problem;
    if (e.name.empty()) problem = "Give the silo a name.";
    else if (e.host.empty()) problem = "Enter the silo's host name or IP address.";
    else if (port < 1 || port > 65535) problem = "The port is a number from 1 to 65535.";
    else if (!valid_account_name(e.account)) problem = "The account name may contain letters, digits, '_', '-' and '.'.";
    else if (e.password.empty()) problem = "Enter the account password.";
    for (const SiloEntry& s : d->p->app->cfg.silos)
        if (s.name == e.name && (d->is_new || s.name != d->orig.name)) problem = "A silo with this name already exists.";
    if (!problem.empty()) {
        ctl_set_text(d->status, problem);
        form_grow_to_fit(&d->form);
        return;
    }
    e.port = (uint16_t)port;

    if (!d->is_new && e.host == d->orig.host && e.port == d->orig.port && !e.fingerprint.empty()) {
        silo_dialog_login(d, e);
        return;
    }
    // New endpoint: fetch the certificate fingerprint and let the user confirm it.
    silo_dialog_set_busy(d.get(), true, "Connecting to " + e.host + "...");
    auto fp = std::make_shared<std::string>();
    auto err = std::make_shared<std::string>();
    run_async([e, fp, err] { silo_probe_fingerprint(e.host, e.port, fp.get(), err.get()); },
              [d, e, fp, err]() mutable {
                  if (d->done) return;
                  if (fp->empty()) {
                      silo_dialog_set_busy(d.get(), false, "Cannot reach the silo: " + *err);
                      return;
                  }
                  silo_dialog_set_busy(d.get(), true, "Waiting for confirmation...");
                  std::string msg = "The silo at " + e.host + ":" + std::to_string(e.port) +
                                    " identifies itself with the certificate fingerprint\n\n" + *fp +
                                    "\n\nTo make sure you are connecting to your own silo, compare it with the "
                                    "output of 'bups fingerprint' on the silo machine.";
                  bool trusted = confirm(d->form.hwnd, "Trust this silo?", msg, "&Trust");
                  if (d->done) return;
                  if (!trusted) {
                      silo_dialog_set_busy(d.get(), false, "Silo not trusted.");
                      return;
                  }
                  e.fingerprint = *fp;
                  silo_dialog_login(d, e);
              });
}

static void silo_dialog_open(Panel* p, const SiloEntry* existing)
{
    SiloDialogPtr d = std::make_shared<SiloDialog>();
    d->p = p;
    d->is_new = existing == nullptr;
    if (existing) d->orig = *existing;
    else {
        d->orig.port = BUP_DEFAULT_PORT;
        d->orig.account = p->app->cfg.machine_name;
        d->orig.enabled = true;
    }
    Form* f = &d->form;
    form_create(f, d->is_new ? "Add silo" : "Edit silo", active_window(p), false);
    f->default_id = IDOK;
    static const int LABEL_W = 70;
    auto field = [&](const char* label, const std::string& text, const wchar_t* cue, DWORD style = 0) {
        form_row(f, 8);
        form_label(f, label, LABEL_W);
        HWND h = form_edit(f, text, WIDTH_FILL, style);
        if (cue) SendMessageW(h, EM_SETCUEBANNER, TRUE, (LPARAM)cue);
        return h;
    };
    d->name = field("&Name", d->orig.name, L"e.g. home");
    d->host = field("&Host", d->orig.host, L"host name or IP address");
    form_row(f, 8);
    form_label(f, "&Port", LABEL_W);
    d->port = form_number(f, d->orig.port ? d->orig.port : BUP_DEFAULT_PORT, 1, 65535, 1);
    d->account = field("&Account", d->orig.account, nullptr);
    d->password = field("Pass&word", "", d->is_new ? nullptr : L"unchanged", ES_PASSWORD);
    form_row(f, 10);
    form_label(f, "", LABEL_W);
    d->enabled = form_check(f, "&Back up to this silo", 0, d->orig.enabled);
    form_row(f);
    form_dim_label(f, "The account is created on the silo with 'bups adduser NAME'. The silo accepts uploads only; it "
                      "never lets this computer delete backups.");
    form_row(f);
    d->status = form_label(f, "", WIDTH_FILL, SS_NOPREFIX);
    form_row(f, 14);
    form_label(f, "");
    d->ok = form_button(f, d->is_new ? "A&dd" : "&Save", IDOK);
    d->cancel = form_button(f, "Cancel", IDCANCEL);
    f->on_command = [d = d.get(), w = std::weak_ptr<SiloDialog>(d)](int id, int, HWND) {
        if (d->busy) return;
        if (id == IDOK) silo_dialog_ok(w.lock());
        if (id == IDCANCEL) d->done = true;
    };
    f->on_close = [d = d.get()] {
        if (!d->busy) d->done = true;
    };
    form_size_and_center(f, 420, 0);
    form_run_modal(f, &d->done);
    d->done = true;
    form_destroy(f);
}

static bool selected_silo(Panel* p, SiloEntry* out)
{
    const std::string* name = selected(p->silo_list, p->silo_rows);
    if (!name) return false;
    for (const SiloEntry& s : p->app->cfg.silos)
        if (s.name == *name) {
            *out = s;
            return true;
        }
    return false;
}

static void on_silo_edit(Panel* p)
{
    SiloEntry s;
    if (selected_silo(p, &s)) silo_dialog_open(p, &s);
}

static void on_silo_remove(Panel* p)
{
    SiloEntry s;
    if (!selected_silo(p, &s)) return;
    if (!confirm(active_window(p), "Remove silo '" + s.name + "'?",
                 "This computer stops backing up to it. Backups already stored on the silo are not deleted.", "&Remove"))
        return;
    std::string err;
    if (!app_modify_config(
            p->app,
            [&](GlobalConfig& g) {
                g.silos.erase(std::remove_if(g.silos.begin(), g.silos.end(),
                                             [&](const SiloEntry& x) { return x.name == s.name; }),
                              g.silos.end());
            },
            &err))
        show_message(active_window(p), TD_ERROR_ICON, "Could not save the configuration", err);
    panel_reload_lists(p);
}

static void on_silo_test(Panel* p)
{
    SiloEntry s;
    if (!selected_silo(p, &s)) return;
    enable(p->silo_test_btn, false);
    auto err = std::make_shared<std::string>();
    auto name = std::make_shared<std::string>();
    run_async([s, err, name] { try_login(s, name.get(), err.get()); },
              [p, s, err, name] {
                  enable(p->silo_test_btn, true);
                  if (err->empty())
                      show_message(active_window(p), TD_INFORMATION_ICON, "Connection to '" + s.name + "' works",
                                   "Logged in to silo '" + *name + "' as '" + s.account + "'.");
                  else show_message(active_window(p), TD_ERROR_ICON, "Cannot connect to '" + s.name + "'", *err);
              });
}

static void on_silo_toggled(Panel* p, int row, bool on)
{
    if (p->updating || row < 0 || (size_t)row >= p->silo_rows.size()) return;
    std::string n = p->silo_rows[(size_t)row], err;
    if (!app_modify_config(
            p->app,
            [&](GlobalConfig& g) {
                for (SiloEntry& s : g.silos)
                    if (s.name == n) s.enabled = on;
            },
            &err))
        show_message(active_window(p), TD_ERROR_ICON, "Could not save the configuration", err);
}

static void build_silos_tab(Panel* p, Form* f)
{
    form_row(f);
    form_dim_label(f, "Every enabled silo receives a full copy of your backups. Silos run 'bups' on another computer, at "
                      "home or elsewhere.");
    form_row(f, 10, 100, true);
    p->silo_list = form_list(f, ID_SILO_LIST, true);
    int i = 0;
    for (const wchar_t* title : {L"Enabled", L"Name", L"Address", L"Account", L"Certificate"})
        add_column(p->silo_list, i++, title);
    f->on_layout = [p, f] { size_columns(f, p->silo_list, {60, 110, 0, 110, 215}); };
    form_row(f);
    form_button(f, "&Add silo...", ID_SILO_ADD);
    form_button(f, "&Edit...", ID_SILO_EDIT);
    p->silo_test_btn = form_button(f, "&Test connection", ID_SILO_TEST);
    form_button(f, "&Remove", ID_SILO_REMOVE);
}

// ---- backup trees tab ------------------------------------------------------------

static const char* PATTERN_HELP =
    "One pattern per line, git style: '*.tmp' matches a name anywhere, 'docs/*.md' is relative to the folder, "
    "a trailing '/' matches folders only, '**' spans folders, and '!pattern' makes an exception.";

// Shows `f`, whose rows are filled in, with Save and Cancel buttons below.
// Returns true for Save. The caller destroys the form.
static bool run_save_dialog(Form* f, int width, int height)
{
    bool done = false, save = false;
    form_row(f, 14);
    form_label(f, "");
    form_button(f, "&Save", IDOK);
    form_button(f, "Cancel", IDCANCEL);
    f->on_command = [&](int id, int, HWND) {
        if (id != IDOK && id != IDCANCEL) return;
        save = id == IDOK;
        done = true;
    };
    f->on_close = [&] { done = true; };
    form_size_and_center(f, width, height);
    form_run_modal(f, &done);
    f->on_command = nullptr;
    f->on_close = nullptr;
    return save;
}

static void edit_rules(Panel* p, const std::string& dir)
{
    DirConfig dc;
    std::string err;
    if (!load_dir_config(dir, &dc, &err)) {
        show_message(active_window(p), TD_ERROR_ICON, "Cannot read the backup rules", err);
        return;
    }
    Form f;
    form_create(&f, "Backup rules", active_window(p), false);
    form_row(&f);
    HWND title = form_label(&f, native_path(dir), WIDTH_FILL, SS_NOPREFIX | SS_PATHELLIPSIS);
    f.bold_set.insert(title);
    SendMessageW(title, WM_SETFONT, (WPARAM)f.bold, FALSE);
    form_row(&f);
    form_dim_label(&f, PATTERN_HELP);
    form_row(&f);
    form_label(&f, "&Back up (include):");
    form_row(&f, 4, 90, true);
    HWND inc = form_editor(&f, join_lines(dc.include));
    form_row(&f);
    form_label(&f, "&Leave out (ignore):");
    form_row(&f, 4, 90, true);
    HWND ign = form_editor(&f, join_lines(dc.ignore));
    HWND hidden = nullptr;
    if (os_is_ntfs(dir)) {
        // Unless set here, the setting comes from an enclosing tree.
        RuleChain chain;
        std::string ignored;
        bool on = true;
        if (dc.back_up_hidden) on = *dc.back_up_hidden;
        else if (rules_build_chain(dir, {}, &chain, &ignored)) on = !rules_excludes_hidden(chain, path_join(dir, "x"));
        form_row(&f);
        hidden = form_check(&f, "Back up &hidden files", ID_RULES_HIDDEN, on);
    }
    if (run_save_dialog(&f, 560, 440)) {
        dc.include = split_lines(ctl_text(inc));
        dc.ignore = split_lines(ctl_text(ign));
        if (hidden) dc.back_up_hidden = ctl_checked(hidden);
        if (!save_dir_config(dc, &err)) show_message(f.hwnd, TD_ERROR_ICON, "Cannot save the backup rules", err);
        else if (dc.include.empty())
            show_message(f.hwnd, TD_WARNING_ICON, "Nothing is selected for backup",
                         "Without include patterns, nothing in this folder is backed up. Use '*' to back up everything.");
    }
    form_destroy(&f);
    app_refresh(p->app);
    panel_reload_lists(p);
}

static std::string choose_folder(HWND owner)
{
    std::string dir;
    IFileOpenDialog* fd = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd)))) return dir;
    FILEOPENDIALOGOPTIONS opts = 0;
    fd->GetOptions(&opts);
    fd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    fd->SetTitle(L"Choose a folder to back up");
    fd->SetOkButtonLabel(L"Back up this folder");
    IShellItem* item = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(os_wide_native(home_dir()).c_str(), nullptr, IID_PPV_ARGS(&item)))) {
        fd->SetDefaultFolder(item);
        item->Release();
    }
    if (fd->Show(owner) == S_OK && fd->GetResult(&item) == S_OK) {
        wchar_t* path = nullptr;
        if (item->GetDisplayName(SIGDN_FILESYSPATH, &path) == S_OK) dir = normalize_path(os_utf8(path));
        CoTaskMemFree(path);
        item->Release();
    }
    fd->Release();
    return dir;
}

static void on_tree_add(Panel* p)
{
    std::string dir = choose_folder(active_window(p));
    if (dir.empty()) return;
    DirConfig dc;
    std::string err;
    bool ok = load_dir_config(dir, &dc, &err);
    if (ok && dc.include.empty()) {
        dc.include.push_back("*");
        ok = save_dir_config(dc, &err);
    }
    if (ok)
        ok = app_modify_config(
            p->app,
            [&](GlobalConfig& g) {
                for (const std::string& r : g.roots)
                    if (path_equal(r, dir)) return;
                g.roots.push_back(dir);
            },
            &err);
    if (!ok) show_message(active_window(p), TD_ERROR_ICON, "Cannot add the folder", err);
    panel_reload_lists(p);
}

static void on_tree_edit(Panel* p)
{
    if (const std::string* sel = selected(p->tree_list, p->tree_rows)) edit_rules(p, std::string(*sel));
}

static void on_tree_open(Panel* p)
{
    if (const std::string* dir = selected(p->tree_list, p->tree_rows))
        ShellExecuteW(p->win.hwnd, L"open", os_wide_native(*dir).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static void on_tree_remove(Panel* p)
{
    const std::string* sel = selected(p->tree_list, p->tree_rows);
    if (!sel) return;
    std::string dir = *sel;
    bool delete_rules = false;
    if (!confirm(active_window(p), "Stop backing up this folder?",
                 native_path(dir) + "\n\nFiles already backed up stay on the silos.", "&Stop backing up",
                 "Also delete the backup rules in " + native_path(path_join(dir, ".bup")), &delete_rules))
        return;
    std::string err;
    if (!app_modify_config(
            p->app,
            [&](GlobalConfig& g) { g.roots.erase(std::remove(g.roots.begin(), g.roots.end(), dir), g.roots.end()); }, &err))
        show_message(active_window(p), TD_ERROR_ICON, "Could not save the configuration", err);
    else if (delete_rules) {
        // Keep bup.log (history); drop the rules so the folder is no longer a backup tree.
        std::string bupdir = path_join(dir, ".bup");
        os_unlink(path_join(bupdir, "config.json"));
        os_rmdir(bupdir);  // only succeeds when empty
    }
    app_refresh(p->app);
    panel_reload_lists(p);
}

static void on_global_ignore(Panel* p)
{
    Form f;
    form_create(&f, "Global ignore patterns", active_window(p), false);
    form_row(&f);
    form_dim_label(&f, "Left out of every backup tree, unless a tree's own rules make an exception with '!pattern'.");
    form_row(&f);
    form_dim_label(&f, PATTERN_HELP);
    form_row(&f, 10, 160, true);
    HWND ed = form_editor(&f, join_lines(p->app->cfg.global_ignore));
    if (run_save_dialog(&f, 520, 360)) {
        std::vector<std::string> pats = split_lines(ctl_text(ed));
        std::string err;
        if (!app_modify_config(p->app, [&](GlobalConfig& g) { g.global_ignore = pats; }, &err))
            show_message(f.hwnd, TD_ERROR_ICON, "Could not save the configuration", err);
    }
    form_destroy(&f);
    panel_reload_lists(p);
}

static void update_overlays_row(Panel* p)
{
    bool on = overlays_installed();
    ctl_set_text(p->overlays_label, on ? "Explorer shows the backup state on file icons (green: backed up, orange: changed)."
                                       : "Explorer can show the backup state on file icons.");
    ctl_set_text(p->overlays_btn, on ? "&Hide in Explorer..." : "&Show in Explorer...");
    SendMessageW(p->overlays_btn, BCM_SETSHIELD, 0, TRUE);
    form_layout(&p->pages[TAB_TREES]);
}

static void on_overlays(Panel* p)
{
    bool install = !overlays_installed();
    enable(p->overlays_btn, false);
    auto err = std::make_shared<std::string>();
    run_async([install, err] { overlays_change(install, err.get()); },
              [p, install, err] {
                  enable(p->overlays_btn, true);
                  update_overlays_row(p);
                  if (!err->empty())
                      show_message(active_window(p), TD_ERROR_ICON, "Could not change the Explorer icons", *err);
                  else
                      show_message(active_window(p), TD_INFORMATION_ICON,
                                   install ? "Explorer icon overlays installed" : "Explorer icon overlays removed",
                                   OVERLAYS_RESTART_HINT);
              });
}

static void build_trees_tab(Panel* p, Form* f)
{
    form_row(f);
    form_dim_label(f, "Folders backed up to your silos. Each keeps its rules in a .bup folder inside it; folders nested "
                      "inside another tree are covered by that tree.");
    form_row(f, 10, 100, true);
    p->tree_list = form_list(f, ID_TREE_LIST, false);
    int i = 0;
    for (const wchar_t* title : {L"Folder", L"Backed up", L"Left out", L"Last backup"}) add_column(p->tree_list, i++, title);
    f->on_layout = [p, f] { size_columns(f, p->tree_list, {0, 100, 120, 210}); };
    form_row(f);
    form_button(f, "&Add folder...", ID_TREE_ADD);
    form_button(f, "&Edit rules...", ID_TREE_EDIT);
    form_button(f, "&Open folder", ID_TREE_OPEN);
    form_button(f, "S&top backing up...", ID_TREE_REMOVE);
    form_row(f, 14);
    p->global_ignore = form_label(f, "", WIDTH_FILL, SS_NOPREFIX | SS_ENDELLIPSIS);
    form_button(f, "&Global ignore patterns...", ID_GLOBAL_IGNORE);
    form_row(f, 8);
    p->overlays_label = form_label(f, "", WIDTH_FILL, SS_NOPREFIX);
    p->overlays_btn = form_button(f, "", ID_OVERLAYS);
    f->shield.insert(p->overlays_btn);
}

// ---- schedule tab ---------------------------------------------------------------------

static int number_in(HWND edit, int lo, int hi) { return std::max(lo, std::min(hi, atoi(ctl_text(edit).c_str()))); }

static void save_schedule(Panel* p)
{
    KillTimer(p->win.hwnd, SCHEDULE_TIMER);
    p->sched_pending = false;
    bool enabled = ctl_checked(p->sched_enabled);
    int hours = number_in(p->sched_interval, 1, 168), idle = number_in(p->sched_idle, 0, 240);
    std::string err;
    if (!app_modify_config(
            p->app,
            [&](GlobalConfig& g) {
                g.schedule.enabled = enabled;
                g.schedule.interval_hours = hours;
                g.schedule.idle_minutes = idle;
            },
            &err))
        show_message(active_window(p), TD_ERROR_ICON, "Could not save the schedule", err);
    panel_reload_lists(p);  // shows out-of-range numbers corrected
}

static void on_autostart(Panel* p)
{
    std::string err;
    if (!set_autostart(ctl_checked(p->sched_autostart), &err))
        show_message(active_window(p), TD_ERROR_ICON, "Could not change the login setting", err);
}

static void build_schedule_tab(Panel* p, Form* f)
{
    static const int LABEL_W = 260;
    form_row(f);
    p->sched_enabled = form_check(f, "Back up &automatically", ID_SCHED_ENABLED, false);
    form_row(f, 12);
    form_label(f, "Back up &every", LABEL_W);
    p->sched_interval = form_number(f, 24, 1, 168, 1, ID_SCHED_INTERVAL);
    form_label(f, "hours");
    form_row(f, 12);
    form_label(f, "Wait until the computer has been &idle for", LABEL_W);
    p->sched_idle = form_number(f, 30, 0, 240, 5, ID_SCHED_IDLE);
    form_label(f, "minutes");
    form_row(f, 14);
    form_dim_label(f, "A due backup waits for you to step away from the computer, so it does not slow down your work. If "
                      "you never do, it runs anyway once it is a full interval late. After a failed backup, bup tries "
                      "again within an hour.");
    form_row(f, 16);
    p->sched_info = form_label(f, "", WIDTH_FILL, SS_NOPREFIX);
    form_row(f, 16);
    p->sched_autostart = form_check(f, "&Start bup when I log in", ID_AUTOSTART, false);
}

// ---- lists ------------------------------------------------------------------------

void panel_reload_lists(Panel* p)
{
    App* a = p->app;
    p->updating = true;

    std::string keep_silo, keep_tree;
    if (const std::string* s = selected(p->silo_list, p->silo_rows)) keep_silo = *s;
    if (const std::string* s = selected(p->tree_list, p->tree_rows)) keep_tree = *s;

    SendMessageW(p->silo_list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(p->silo_list);
    p->silo_rows.clear();
    for (const SiloEntry& s : a->cfg.silos) {
        int i = (int)p->silo_rows.size();
        p->silo_rows.push_back(s.name);
        set_cell(p->silo_list, i, 0, "");
        ListView_SetCheckState(p->silo_list, i, s.enabled);
        set_cell(p->silo_list, i, 1, s.name);
        set_cell(p->silo_list, i, 2, s.host + ":" + std::to_string(s.port));
        set_cell(p->silo_list, i, 3, s.account);
        set_cell(p->silo_list, i, 4, s.fingerprint.size() > 26 ? s.fingerprint.substr(0, 26) + "..." : s.fingerprint);
        if (s.name == keep_silo) select_row(p->silo_list, i);
    }
    SendMessageW(p->silo_list, WM_SETREDRAW, TRUE, 0);

    SendMessageW(p->tree_list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(p->tree_list);
    p->tree_rows = a->cfg.roots;
    std::sort(p->tree_rows.begin(), p->tree_rows.end());
    for (size_t i = 0; i < p->tree_rows.size(); i++) {
        const std::string& r = p->tree_rows[i];
        DirConfig dc;
        std::string err, last = "folder missing";
        if (has_bup_dir(r)) {
            load_dir_config(r, &dc, &err);
            last.clear();
            for (const SiloStatus& s : silo_statuses(a->cfg, {r}))
                last += (last.empty() ? "" : ",  ") + s.silo + ": " + (s.never ? "never" : format_minutes(s.last_success));
        }
        set_cell(p->tree_list, (int)i, 0, native_path(r));
        set_cell(p->tree_list, (int)i, 1, join_lines(dc.include, " "));
        set_cell(p->tree_list, (int)i, 2, join_lines(dc.ignore, " "));
        set_cell(p->tree_list, (int)i, 3, last);
        if (r == keep_tree) select_row(p->tree_list, (int)i);
    }
    SendMessageW(p->tree_list, WM_SETREDRAW, TRUE, 0);
    ctl_set_text(p->global_ignore, "Left out everywhere: " + (a->cfg.global_ignore.empty()
                                                                 ? std::string("(nothing)")
                                                                 : join_lines(a->cfg.global_ignore, "  ")));
    update_overlays_row(p);

    const ScheduleConfig& sc = a->cfg.schedule;
    if (!p->sched_pending) {
        SendMessageW(p->sched_enabled, BM_SETCHECK, sc.enabled ? BST_CHECKED : BST_UNCHECKED, 0);
        ctl_set_text(p->sched_interval, std::to_string(std::max(1, std::min(168, (int)(sc.interval_hours + 0.5)))));
        ctl_set_text(p->sched_idle, std::to_string(sc.idle_minutes));
    }
    enable(p->sched_interval, sc.enabled);
    enable(p->sched_idle, sc.enabled);
    SendMessageW(p->sched_autostart, BM_SETCHECK, autostart_enabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    p->updating = false;
}

// ---- window -------------------------------------------------------------------------

static void show_tab(Panel* p, int tab)
{
    TabCtrl_SetCurSel(p->tabs, tab);
    for (int i = 0; i < TABS; i++) ShowWindow(p->pages[i].hwnd, i == tab ? SW_SHOWNA : SW_HIDE);
}

static void place_pages(Panel* p)
{
    RECT r;
    GetClientRect(p->tabs, &r);
    TabCtrl_AdjustRect(p->tabs, FALSE, &r);
    MapWindowPoints(p->tabs, p->win.hwnd, (POINT*)&r, 2);
    for (Form& f : p->pages)
        SetWindowPos(f.hwnd, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE);
}

static void on_command(Panel* p, int id, int code, HWND ctl)
{
    if (id == IDOK) {  // Enter
        id = GetDlgCtrlID(GetFocus());
        if (id == ID_SILO_LIST) on_silo_edit(p);
        if (id == ID_TREE_LIST) on_tree_edit(p);
        if (p->sched_pending) save_schedule(p);
        return;
    }
    if (id == ID_SCHED_INTERVAL || id == ID_SCHED_IDLE) {
        if (p->updating) return;
        if (code == EN_CHANGE) {
            // Save when the typing or clicking pauses.
            p->sched_pending = true;
            SetTimer(p->win.hwnd, SCHEDULE_TIMER, 1000, nullptr);
        } else if (code == EN_KILLFOCUS && p->sched_pending) {
            save_schedule(p);
        }
        return;
    }
    if (code != BN_CLICKED) return;
    switch (id) {
    case IDCANCEL: SendMessageW(p->win.hwnd, WM_CLOSE, 0, 0); break;  // Esc
    case ID_BACKUP_NOW: app_start_backup(p->app, false); break;
    case ID_CANCEL_BACKUP: app_cancel_backup(p->app); break;
    case ID_SILO_ADD: silo_dialog_open(p, nullptr); break;
    case ID_SILO_EDIT: on_silo_edit(p); break;
    case ID_SILO_TEST: on_silo_test(p); break;
    case ID_SILO_REMOVE: on_silo_remove(p); break;
    case ID_TREE_ADD: on_tree_add(p); break;
    case ID_TREE_EDIT: on_tree_edit(p); break;
    case ID_TREE_OPEN: on_tree_open(p); break;
    case ID_TREE_REMOVE: on_tree_remove(p); break;
    case ID_GLOBAL_IGNORE: on_global_ignore(p); break;
    case ID_OVERLAYS: on_overlays(p); break;
    case ID_SCHED_ENABLED: save_schedule(p); break;
    case ID_AUTOSTART: on_autostart(p); break;
    }
}

static LRESULT on_notify(Panel* p, NMHDR* h)
{
    if (h->hwndFrom == p->tabs && h->code == TCN_SELCHANGE) show_tab(p, TabCtrl_GetCurSel(p->tabs));
    if (h->idFrom == ID_SILO_LIST && h->code == LVN_ITEMCHANGED) {
        const NMLISTVIEW* n = (const NMLISTVIEW*)h;
        UINT was = n->uOldState & LVIS_STATEIMAGEMASK, is = n->uNewState & LVIS_STATEIMAGEMASK;
        if (!p->updating && (n->uChanged & LVIF_STATE) && was && is && was != is) {
            // The config change reloads the list; let the list view finish first.
            int row = n->iItem;
            bool on = is == INDEXTOSTATEIMAGEMASK(2);
            ui_post([p, row, on] { on_silo_toggled(p, row, on); });
        }
    }
    if (h->code == NM_DBLCLK && (h->idFrom == ID_SILO_LIST || h->idFrom == ID_TREE_LIST)) {
        const NMITEMACTIVATE* n = (const NMITEMACTIVATE*)h;
        if (n->iItem < 0) return 0;
        LVHITTESTINFO ht = {};
        ht.pt = n->ptAction;
        ListView_SubItemHitTest(h->hwndFrom, &ht);
        if (h->idFrom == ID_TREE_LIST) on_tree_edit(p);
        else if (ht.iSubItem > 0) on_silo_edit(p);  // not on the check box
    }
    return 0;
}

Panel* panel_create(App* a)
{
    Panel* p = new Panel();
    p->app = a;
    Form* w = &p->win;
    form_create(w, "bup backup", nullptr, false);
    w->margin = 8;
    w->min_width = 640;
    w->min_height = 420;
    form_row(w, 0, 300, true);
    p->tabs = CreateWindowExW(0, WC_TABCONTROLW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_CLIPSIBLINGS, 0, 0, 0, 0,
                              w->hwnd, (HMENU)(INT_PTR)ID_TABS, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(p->tabs, WM_SETFONT, (WPARAM)w->font, FALSE);
    w->rows.back().cells.push_back(Cell{p->tabs, CELL_FIELD, WIDTH_FILL, 0});
    int i = 0;
    for (const wchar_t* title : {L"Status", L"Silos", L"Backup trees", L"Schedule"}) {
        TCITEMW it = {};
        it.mask = TCIF_TEXT;
        it.pszText = (wchar_t*)title;
        TabCtrl_InsertItem(p->tabs, i, &it);
        form_create(&p->pages[i], "", w->hwnd, true);
        i++;
    }
    build_status_tab(p, &p->pages[TAB_STATUS]);
    build_silos_tab(p, &p->pages[TAB_SILOS]);
    build_trees_tab(p, &p->pages[TAB_TREES]);
    build_schedule_tab(p, &p->pages[TAB_SCHEDULE]);
    w->on_layout = [p] { place_pages(p); };
    w->on_command = [p](int id, int code, HWND ctl) { on_command(p, id, code, ctl); };
    w->on_notify = [p](NMHDR* h) { return on_notify(p, h); };
    w->on_timer = [p](UINT_PTR id) {
        if (id == SCHEDULE_TIMER && p->sched_pending) save_schedule(p);
    };
    // Closing the window keeps bup running in the tray.
    w->on_close = [p] {
        if (p->sched_pending) save_schedule(p);
        ShowWindow(p->win.hwnd, SW_HIDE);
    };
    form_size_and_center(w, 780, 540);
    show_tab(p, TAB_STATUS);
    return p;
}

void panel_present(Panel* p, PanelTab tab, const std::string&)
{
    HWND h = p->win.hwnd;
    if (IsWindowEnabled(h)) show_tab(p, (int)tab);
    ShowWindow(h, IsIconic(h) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(active_window(p));  // the open dialog, if any
}

bool panel_save_screenshots(Panel* p, const std::string& dir)
{
    static const char* names[] = {"status", "silos", "trees", "schedule"};
    HWND h = p->win.hwnd;
    RECT r;
    GetClientRect(h, &r);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = r.right;
    bi.bmiHeader.biHeight = -r.bottom;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr), dc = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    HGDIOBJ old = SelectObject(dc, bmp);
    bool ok = bits != nullptr;
    for (int i = 0; i < TABS && ok; i++) {
        show_tab(p, i);
        RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        ui_pump_events();
        ok = PrintWindow(h, dc, PW_CLIENTONLY) != FALSE;
        GdiFlush();
        std::vector<unsigned> px((unsigned*)bits, (unsigned*)bits + (size_t)r.right * r.bottom);
        for (unsigned& c : px) c |= 0xFF000000u;
        ok = ok && save_png(dir + "/panel_" + names[i] + ".png", r.right, r.bottom, px);
    }
    SelectObject(dc, old);
    DeleteObject(bmp);
    DeleteDC(dc);
    return ok;
}
