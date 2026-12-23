#include "ui/panel.h"
#include "client/session.h"
#include "common/log.h"
#include "common/net.h"
#include "common/tls.h"
#include "common/util.h"
#include "common/wire.h"
#include "ui/gtk/gnome_shell.h"

#include <gtk/gtk.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <thread>

struct Panel {
    App* app;
    GtkWidget* window;
    GtkWidget* notebook;

    GtkWidget* tray_box;    // shown if the desktop cannot show the tray icon
    GtkWidget* tray_label;
    GtkWidget* tray_btn;
    GtkWidget* silos_label;
    GtkWidget* summary_label;
    GtkWidget* backup_btn;
    GtkWidget* cancel_btn;
    GtkTextBuffer* log_buf;
    GtkWidget* log_view;

    GtkListStore* silo_store;
    GtkWidget* silo_view;

    GtkListStore* tree_store;
    GtkWidget* tree_view;
    GtkWidget* global_ignore_label;

    GtkWidget* sched_enabled;
    GtkWidget* sched_interval;
    GtkWidget* sched_idle;
    GtkWidget* sched_autostart;
    GtkWidget* sched_info;
    bool updating = false;
};

enum { SILO_COL_ENABLED, SILO_COL_NAME, SILO_COL_ADDRESS, SILO_COL_ACCOUNT, SILO_COL_FINGERPRINT, SILO_NCOLS };
enum { TREE_COL_PATH, TREE_COL_INCLUDE, TREE_COL_IGNORE, TREE_COL_LAST, TREE_NCOLS };

// ---- helpers ----------------------------------------------------------------------

// Runs `work` on a thread and `done` back on the GTK main thread.
static void run_async(std::function<void()> work, std::function<void()> done)
{
    struct Job {
        std::function<void()> done;
    };
    Job* job = new Job{std::move(done)};
    std::thread([work, job]() {
        work();
        g_idle_add(
            [](gpointer p) -> gboolean {
                Job* j = (Job*)p;
                j->done();
                delete j;
                return G_SOURCE_REMOVE;
            },
            job);
    }).detach();
}

static void show_message(GtkWidget* parent, GtkMessageType type, const std::string& primary,
                         const std::string& secondary = "")
{
    GtkWidget* d = gtk_message_dialog_new(GTK_WINDOW(gtk_widget_get_toplevel(parent)), GTK_DIALOG_MODAL, type,
                                          GTK_BUTTONS_CLOSE, "%s", primary.c_str());
    if (!secondary.empty()) gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", secondary.c_str());
    gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
}

static bool confirm(GtkWidget* parent, const std::string& primary, const std::string& secondary,
                    const char* ok_label, GtkWidget* extra = nullptr)
{
    GtkWidget* d = gtk_message_dialog_new(GTK_WINDOW(gtk_widget_get_toplevel(parent)), GTK_DIALOG_MODAL,
                                          GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "%s", primary.c_str());
    if (!secondary.empty()) gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", secondary.c_str());
    gtk_dialog_add_buttons(GTK_DIALOG(d), "_Cancel", GTK_RESPONSE_CANCEL, ok_label, GTK_RESPONSE_OK, nullptr);
    if (extra) {
        GtkWidget* area = gtk_message_dialog_get_message_area(GTK_MESSAGE_DIALOG(d));
        gtk_box_pack_start(GTK_BOX(area), extra, FALSE, FALSE, 0);
        gtk_widget_show_all(extra);
    }
    bool ok = gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_OK;
    gtk_widget_destroy(d);
    return ok;
}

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

static std::string text_view_text(GtkWidget* tv)
{
    GtkTextBuffer* b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv));
    GtkTextIter s, e;
    gtk_text_buffer_get_bounds(b, &s, &e);
    gchar* t = gtk_text_buffer_get_text(b, &s, &e, FALSE);
    std::string out = t;
    g_free(t);
    return out;
}

static GtkWidget* pattern_editor(const std::vector<std::string>& lines)
{
    GtkWidget* tv = gtk_text_view_new();
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(tv), TRUE);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(tv), 4);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(tv), 4);
    std::string text = join_lines(lines);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv)), text.c_str(), -1);
    return tv;
}

static GtkWidget* scrolled(GtkWidget* child, int min_height)
{
    GtkWidget* sw = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(sw), GTK_SHADOW_IN);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(sw), min_height);
    gtk_container_add(GTK_CONTAINER(sw), child);
    return sw;
}

static GtkWidget* dim_label(const char* text)
{
    GtkWidget* l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(l), "dim-label");
    return l;
}

static GtkWidget* page_box()
{
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(box), 16);
    return box;
}

static GtkWidget* button_row()
{
    GtkWidget* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    return row;
}

static GtkWidget* add_button(GtkWidget* row, const char* label, GCallback cb, gpointer data)
{
    GtkWidget* b = gtk_button_new_with_mnemonic(label);
    g_signal_connect(b, "clicked", cb, data);
    gtk_box_pack_start(GTK_BOX(row), b, FALSE, FALSE, 0);
    return b;
}

// ---- status tab ---------------------------------------------------------------------

static void on_backup_now(GtkButton*, Panel* p) { app_start_backup(p->app, false); }
static void on_cancel(GtkButton*, Panel* p) { app_cancel_backup(p->app); }

static void on_add_tray_icon(GtkButton*, Panel* p)
{
    std::string err;
    if (!gnome_tray_install(&err)) show_message(p->window, GTK_MESSAGE_ERROR, "Cannot add the tray icon", err);
    panel_update_status(p);
}

static void update_tray_notice(Panel* p)
{
    std::string text;
    bool can_install = false;
    if (tray_host_missing(p->app->tray)) {
        switch (gnome_tray_state()) {
        case GNOME_TRAY_AVAILABLE:
            text = "GNOME does not show tray icons by itself. bup can add its icon to the top bar with a small "
                   "GNOME Shell extension.";
            can_install = true;
            break;
        case GNOME_TRAY_INSTALLED:
            text = "bup's icon appears in the top bar after you log out and back in.";
            break;
        case GNOME_TRAY_EXTENSIONS_OFF:
            text = "bup's icon is not shown because GNOME extensions are turned off. Turn them on in the "
                   "Extensions app.";
            break;
        case GNOME_TRAY_UNSUPPORTED:
            text = "GNOME does not show tray icons by itself. Install the AppIndicator extension to see bup's icon.";
            break;
        case GNOME_TRAY_NOT_GNOME:
            text = "This desktop does not show tray icons. To open this window again, start bup again.";
            break;
        }
        text += " Backups run in the background either way.";
    }
    gtk_label_set_text(GTK_LABEL(p->tray_label), text.c_str());
    gtk_widget_set_visible(p->tray_box, !text.empty());
    gtk_widget_set_visible(p->tray_btn, can_install);
}

static GtkWidget* build_status_tab(Panel* p)
{
    GtkWidget* box = page_box();
    p->tray_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    p->tray_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(p->tray_label), 0);
    gtk_label_set_line_wrap(GTK_LABEL(p->tray_label), TRUE);
    gtk_box_pack_start(GTK_BOX(p->tray_box), p->tray_label, TRUE, TRUE, 0);
    p->tray_btn = add_button(p->tray_box, "_Add tray icon", G_CALLBACK(on_add_tray_icon), p);
    gtk_widget_set_valign(p->tray_btn, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(box), p->tray_box, FALSE, FALSE, 0);

    p->silos_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(p->silos_label), 0);
    gtk_label_set_selectable(GTK_LABEL(p->silos_label), TRUE);
    gtk_label_set_line_wrap(GTK_LABEL(p->silos_label), TRUE);
    gtk_box_pack_start(GTK_BOX(box), p->silos_label, FALSE, FALSE, 0);

    p->summary_label = dim_label("");
    gtk_box_pack_start(GTK_BOX(box), p->summary_label, FALSE, FALSE, 0);

    GtkWidget* row = button_row();
    p->backup_btn = add_button(row, "_Backup now", G_CALLBACK(on_backup_now), p);
    p->cancel_btn = add_button(row, "_Cancel backup", G_CALLBACK(on_cancel), p);
    gtk_style_context_add_class(gtk_widget_get_style_context(p->backup_btn), "suggested-action");
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);

    GtkWidget* l = gtk_label_new(nullptr);
    gtk_label_set_markup(GTK_LABEL(l), "<b>Backup activity</b>");
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_box_pack_start(GTK_BOX(box), l, FALSE, FALSE, 4);

    p->log_view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(p->log_view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(p->log_view), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(p->log_view), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(p->log_view), GTK_WRAP_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(p->log_view), 4);
    p->log_buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(p->log_view));
    gtk_box_pack_start(GTK_BOX(box), scrolled(p->log_view, 180), TRUE, TRUE, 0);
    return box;
}

void panel_update_status(Panel* p)
{
    App* a = p->app;
    update_tray_notice(p);
    std::string markup;
    if (!a->cfg_error.empty()) {
        gchar* e = g_markup_escape_text(a->cfg_error.c_str(), -1);
        markup += std::string("<span foreground='#c62828'>Configuration error: ") + e + "</span>\n";
        g_free(e);
    }
    if (a->statuses.empty()) markup += "No silos configured yet. Add one on the <b>Silos</b> tab.";
    for (const SiloStatus& s : a->statuses) {
        std::string line = silo_status_line(s);
        gchar* esc = g_markup_escape_text(line.c_str(), -1);
        const char* color = (s.last_attempt && !s.last_attempt_ok) ? "#c62828" : s.never ? "#e65100" : "#2e7d32";
        markup += std::string("<span foreground='") + color + "'>●</span>  " + esc + "\n";
        g_free(esc);
    }
    if (!markup.empty() && markup.back() == '\n') markup.pop_back();
    gtk_label_set_markup(GTK_LABEL(p->silos_label), markup.c_str());

    std::string summary;
    size_t n = a->trees.size();
    summary = trees_line(n) + ". ";
    if (a->running) summary += "A backup is in progress.";
    else summary += a->decision.reason + ".";
    gtk_label_set_text(GTK_LABEL(p->summary_label), summary.c_str());
    gtk_widget_set_sensitive(p->backup_btn, !a->running && !a->statuses.empty() && !a->trees.empty());
    gtk_widget_set_visible(p->cancel_btn, a->running);

    // Schedule tab info line.
    std::string info = a->decision.reason + ".";
    if (a->idle_seconds >= 0)
        info += "\nIdle detection (" + a->idle_source + "): idle for " + std::to_string(a->idle_seconds / 60) + " min.";
    else
        info += "\nThe desktop does not report idle time; due backups start right away.";
    gtk_label_set_text(GTK_LABEL(p->sched_info), info.c_str());
}

void panel_append_log(Panel* p, const std::string& line)
{
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(p->log_buf, &end);
    std::string l = line + "\n";
    gtk_text_buffer_insert(p->log_buf, &end, l.c_str(), -1);
    // Keep the view bounded and scrolled to the newest line.
    if (gtk_text_buffer_get_line_count(p->log_buf) > 5000) {
        GtkTextIter s, cut;
        gtk_text_buffer_get_start_iter(p->log_buf, &s);
        gtk_text_buffer_get_iter_at_line(p->log_buf, &cut, 1000);
        gtk_text_buffer_delete(p->log_buf, &s, &cut);
    }
    GtkTextMark* mark = gtk_text_buffer_get_insert(p->log_buf);
    gtk_text_buffer_get_end_iter(p->log_buf, &end);
    gtk_text_buffer_place_cursor(p->log_buf, &end);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(p->log_view), mark);
}

void panel_clear_log(Panel* p) { gtk_text_buffer_set_text(p->log_buf, "", -1); }

// ---- silos tab ---------------------------------------------------------------------

struct SiloDialog {
    Panel* p;
    GtkWidget* dlg;
    GtkWidget *name, *host, *port, *account, *password, *enabled, *status, *spinner;
    bool is_new;
    SiloEntry orig;
    bool busy = false;
};

static void silo_dialog_set_busy(SiloDialog* d, bool busy, const std::string& status)
{
    d->busy = busy;
    gtk_widget_set_sensitive(gtk_dialog_get_widget_for_response(GTK_DIALOG(d->dlg), GTK_RESPONSE_OK), !busy);
    for (GtkWidget* w : {d->name, d->host, d->port, d->account, d->password, d->enabled})
        gtk_widget_set_sensitive(w, !busy);
    gtk_label_set_text(GTK_LABEL(d->status), status.c_str());
    if (busy) gtk_spinner_start(GTK_SPINNER(d->spinner));
    else gtk_spinner_stop(GTK_SPINNER(d->spinner));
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
    gtk_widget_destroy(d->dlg);
    delete d;
}

static void silo_dialog_login(SiloDialog* d, SiloEntry e)
{
    silo_dialog_set_busy(d, true, "Logging in to " + e.host + "...");
    auto result = std::make_shared<std::string>();
    auto name = std::make_shared<std::string>();
    run_async(
        [e, result, name]() {
            std::string err;
            SSL_CTX* ctx = tls_client_ctx(&err);
            Conn c;
            if (ctx && silo_connect(e, ctx, &c, name.get(), &err)) silo_disconnect(&c);
            else *result = err.empty() ? "cannot connect" : err;
            if (ctx) SSL_CTX_free(ctx);
        },
        [d, e, result]() {
            if (!result->empty()) {
                silo_dialog_set_busy(d, false, "Login failed: " + *result);
                return;
            }
            silo_dialog_save(d, e);
        });
}

static void silo_dialog_response(GtkDialog*, gint resp, SiloDialog* d)
{
    if (d->busy) return;
    if (resp != GTK_RESPONSE_OK) {
        gtk_widget_destroy(d->dlg);
        delete d;
        return;
    }
    SiloEntry e = d->orig;
    e.name = gtk_entry_get_text(GTK_ENTRY(d->name));
    e.host = gtk_entry_get_text(GTK_ENTRY(d->host));
    e.port = (uint16_t)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(d->port));
    e.account = gtk_entry_get_text(GTK_ENTRY(d->account));
    std::string pw = gtk_entry_get_text(GTK_ENTRY(d->password));
    if (!pw.empty() || d->is_new) e.password = pw;
    e.enabled = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(d->enabled));

    std::string problem;
    if (e.name.empty()) problem = "Give the silo a name.";
    else if (e.host.empty()) problem = "Enter the silo's host name or IP address.";
    else if (!valid_account_name(e.account)) problem = "The account name may contain letters, digits, '_', '-' and '.'.";
    else if (e.password.empty()) problem = "Enter the account password.";
    for (const SiloEntry& s : d->p->app->cfg.silos)
        if (s.name == e.name && (d->is_new || s.name != d->orig.name)) problem = "A silo with this name already exists.";
    if (!problem.empty()) {
        gtk_label_set_text(GTK_LABEL(d->status), problem.c_str());
        return;
    }

    bool same_endpoint = !d->is_new && e.host == d->orig.host && e.port == d->orig.port && !e.fingerprint.empty();
    if (same_endpoint) {
        silo_dialog_login(d, e);
        return;
    }
    // New endpoint: fetch the certificate fingerprint and let the user confirm it.
    silo_dialog_set_busy(d, true, "Connecting to " + e.host + "...");
    auto fp = std::make_shared<std::string>();
    auto err = std::make_shared<std::string>();
    run_async([e, fp, err]() { silo_probe_fingerprint(e.host, e.port, fp.get(), err.get()); },
              [d, e, fp, err]() mutable {
                  if (fp->empty()) {
                      silo_dialog_set_busy(d, false, "Cannot reach the silo: " + *err);
                      return;
                  }
                  silo_dialog_set_busy(d, true, "Waiting for confirmation...");
                  std::string msg = "The silo at " + e.host + ":" + std::to_string(e.port) +
                                    " identifies itself with the certificate fingerprint\n\n" + *fp +
                                    "\n\nTo make sure you are connecting to your own silo, compare it with the "
                                    "output of 'bups fingerprint' on the silo machine.";
                  if (!confirm(d->dlg, "Trust this silo?", msg, "_Trust")) {
                      silo_dialog_set_busy(d, false, "Silo not trusted.");
                      return;
                  }
                  e.fingerprint = *fp;
                  silo_dialog_login(d, e);
              });
}

static gboolean silo_dialog_delete(GtkWidget*, GdkEvent*, SiloDialog* d) { return d->busy; }

static void silo_dialog_open(Panel* p, const SiloEntry* existing)
{
    SiloDialog* d = new SiloDialog();
    d->p = p;
    d->is_new = existing == nullptr;
    if (existing) d->orig = *existing;
    else {
        d->orig.port = BUP_DEFAULT_PORT;
        d->orig.account = p->app->cfg.machine_name;
        d->orig.enabled = true;
    }
    d->dlg = gtk_dialog_new_with_buttons(d->is_new ? "Add silo" : "Edit silo", GTK_WINDOW(p->window),
                                         (GtkDialogFlags)(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                                         "_Cancel", GTK_RESPONSE_CANCEL, d->is_new ? "_Add" : "_Save",
                                         GTK_RESPONSE_OK, nullptr);
    gtk_dialog_set_default_response(GTK_DIALOG(d->dlg), GTK_RESPONSE_OK);
    GtkWidget* grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_container_set_border_width(GTK_CONTAINER(grid), 16);
    int row = 0;
    auto add_row = [&](const char* label, GtkWidget* w) {
        GtkWidget* l = gtk_label_new_with_mnemonic(label);
        gtk_label_set_xalign(GTK_LABEL(l), 1);
        gtk_label_set_mnemonic_widget(GTK_LABEL(l), w);
        gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
        gtk_widget_set_hexpand(w, TRUE);
        gtk_grid_attach(GTK_GRID(grid), w, 1, row, 1, 1);
        row++;
    };
    d->name = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(d->name), d->orig.name.c_str());
    gtk_entry_set_placeholder_text(GTK_ENTRY(d->name), "e.g. home");
    add_row("_Name", d->name);
    d->host = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(d->host), d->orig.host.c_str());
    gtk_entry_set_placeholder_text(GTK_ENTRY(d->host), "host name or IP address");
    add_row("_Host", d->host);
    d->port = gtk_spin_button_new_with_range(1, 65535, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(d->port), d->orig.port ? d->orig.port : BUP_DEFAULT_PORT);
    add_row("_Port", d->port);
    d->account = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(d->account), d->orig.account.c_str());
    add_row("_Account", d->account);
    d->password = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(d->password), FALSE);
    gtk_entry_set_input_purpose(GTK_ENTRY(d->password), GTK_INPUT_PURPOSE_PASSWORD);
    if (!d->is_new) gtk_entry_set_placeholder_text(GTK_ENTRY(d->password), "unchanged");
    gtk_entry_set_activates_default(GTK_ENTRY(d->password), TRUE);
    add_row("Pass_word", d->password);
    d->enabled = gtk_check_button_new_with_mnemonic("Back up to this silo");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(d->enabled), d->orig.enabled);
    gtk_grid_attach(GTK_GRID(grid), d->enabled, 1, row++, 1, 1);
    GtkWidget* hint = dim_label("The account is created on the silo with 'bups adduser NAME'. "
                                "The silo accepts uploads only; it never lets this computer delete backups.");
    gtk_label_set_max_width_chars(GTK_LABEL(hint), 50);
    gtk_grid_attach(GTK_GRID(grid), hint, 0, row++, 2, 1);
    GtkWidget* srow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    d->spinner = gtk_spinner_new();
    d->status = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(d->status), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(d->status), 50);
    gtk_label_set_xalign(GTK_LABEL(d->status), 0);
    gtk_box_pack_start(GTK_BOX(srow), d->spinner, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(srow), d->status, TRUE, TRUE, 0);
    gtk_grid_attach(GTK_GRID(grid), srow, 0, row++, 2, 1);
    gtk_box_pack_start(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(d->dlg))), grid, TRUE, TRUE, 0);
    g_signal_connect(d->dlg, "response", G_CALLBACK(silo_dialog_response), d);
    g_signal_connect(d->dlg, "delete-event", G_CALLBACK(silo_dialog_delete), d);
    gtk_widget_show_all(d->dlg);
}

static bool selected_silo(Panel* p, SiloEntry* out)
{
    GtkTreeModel* model;
    GtkTreeIter it;
    if (!gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(p->silo_view)), &model, &it))
        return false;
    gchar* name;
    gtk_tree_model_get(model, &it, SILO_COL_NAME, &name, -1);
    std::string n = name;
    g_free(name);
    for (const SiloEntry& s : p->app->cfg.silos)
        if (s.name == n) {
            *out = s;
            return true;
        }
    return false;
}

static void on_silo_add(GtkButton*, Panel* p) { silo_dialog_open(p, nullptr); }

static void on_silo_edit(GtkButton*, Panel* p)
{
    SiloEntry s;
    if (selected_silo(p, &s)) silo_dialog_open(p, &s);
}

static void on_silo_row_activated(GtkTreeView*, GtkTreePath*, GtkTreeViewColumn*, Panel* p) { on_silo_edit(nullptr, p); }

static void on_silo_remove(GtkButton*, Panel* p)
{
    SiloEntry s;
    if (!selected_silo(p, &s)) return;
    if (!confirm(p->window, "Remove silo '" + s.name + "'?",
                 "This computer stops backing up to it. Backups already stored on the silo are not deleted.",
                 "_Remove"))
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
        show_message(p->window, GTK_MESSAGE_ERROR, "Could not save the configuration", err);
    panel_reload_lists(p);
}

static void on_silo_test(GtkButton* btn, Panel* p)
{
    SiloEntry s;
    if (!selected_silo(p, &s)) return;
    gtk_widget_set_sensitive(GTK_WIDGET(btn), FALSE);
    auto err = std::make_shared<std::string>();
    auto name = std::make_shared<std::string>();
    run_async(
        [s, err, name]() {
            SSL_CTX* ctx = tls_client_ctx(err.get());
            Conn c;
            if (ctx && silo_connect(s, ctx, &c, name.get(), err.get())) {
                silo_disconnect(&c);
                err->clear();
            } else if (err->empty()) {
                *err = "cannot connect";
            }
            if (ctx) SSL_CTX_free(ctx);
        },
        [p, s, err, name, btn]() {
            gtk_widget_set_sensitive(GTK_WIDGET(btn), TRUE);
            if (err->empty())
                show_message(p->window, GTK_MESSAGE_INFO, "Connection to '" + s.name + "' works",
                             "Logged in to silo '" + *name + "' as '" + s.account + "'.");
            else
                show_message(p->window, GTK_MESSAGE_ERROR, "Cannot connect to '" + s.name + "'", *err);
        });
}

static void on_silo_toggled(GtkCellRendererToggle*, gchar* path, Panel* p)
{
    GtkTreeIter it;
    if (!gtk_tree_model_get_iter_from_string(GTK_TREE_MODEL(p->silo_store), &it, path)) return;
    gchar* name;
    gboolean on;
    gtk_tree_model_get(GTK_TREE_MODEL(p->silo_store), &it, SILO_COL_NAME, &name, SILO_COL_ENABLED, &on, -1);
    std::string n = name;
    g_free(name);
    std::string err;
    app_modify_config(
        p->app,
        [&](GlobalConfig& g) {
            for (SiloEntry& s : g.silos)
                if (s.name == n) s.enabled = !on;
        },
        &err);
    panel_reload_lists(p);
}

static GtkTreeViewColumn* text_column(GtkWidget* view, const char* title, int col, bool expand)
{
    GtkCellRenderer* r = gtk_cell_renderer_text_new();
    g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, nullptr);
    GtkTreeViewColumn* c = gtk_tree_view_column_new_with_attributes(title, r, "text", col, nullptr);
    gtk_tree_view_column_set_expand(c, expand);
    gtk_tree_view_column_set_resizable(c, TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(view), c);
    return c;
}

static GtkWidget* build_silos_tab(Panel* p)
{
    GtkWidget* box = page_box();
    gtk_box_pack_start(GTK_BOX(box),
                       dim_label("Every enabled silo receives a full copy of your backups. Silos run 'bups' on "
                                 "another computer, at home or elsewhere."),
                       FALSE, FALSE, 0);
    p->silo_store = gtk_list_store_new(SILO_NCOLS, G_TYPE_BOOLEAN, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                       G_TYPE_STRING);
    p->silo_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(p->silo_store));
    GtkCellRenderer* tog = gtk_cell_renderer_toggle_new();
    g_signal_connect(tog, "toggled", G_CALLBACK(on_silo_toggled), p);
    gtk_tree_view_append_column(GTK_TREE_VIEW(p->silo_view),
                                gtk_tree_view_column_new_with_attributes("Enabled", tog, "active", SILO_COL_ENABLED,
                                                                         nullptr));
    text_column(p->silo_view, "Name", SILO_COL_NAME, false);
    text_column(p->silo_view, "Address", SILO_COL_ADDRESS, true);
    text_column(p->silo_view, "Account", SILO_COL_ACCOUNT, false);
    gtk_tree_view_column_set_min_width(text_column(p->silo_view, "Certificate", SILO_COL_FINGERPRINT, false), 200);
    g_signal_connect(p->silo_view, "row-activated", G_CALLBACK(on_silo_row_activated), p);
    gtk_box_pack_start(GTK_BOX(box), scrolled(p->silo_view, 160), TRUE, TRUE, 0);
    GtkWidget* row = button_row();
    add_button(row, "_Add silo...", G_CALLBACK(on_silo_add), p);
    add_button(row, "_Edit...", G_CALLBACK(on_silo_edit), p);
    add_button(row, "_Test connection", G_CALLBACK(on_silo_test), p);
    add_button(row, "_Remove", G_CALLBACK(on_silo_remove), p);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    return box;
}

// ---- backup trees tab ------------------------------------------------------------

static bool selected_tree(Panel* p, std::string* out)
{
    GtkTreeModel* model;
    GtkTreeIter it;
    if (!gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(p->tree_view)), &model, &it))
        return false;
    gchar* path;
    gtk_tree_model_get(model, &it, TREE_COL_PATH, &path, -1);
    *out = path;
    g_free(path);
    return true;
}

static const char* PATTERN_HELP =
    "One pattern per line, git style: '*.tmp' matches a name anywhere, 'docs/*.md' is relative to the folder, "
    "a trailing '/' matches folders only, '**' spans folders, and '!pattern' makes an exception.";

static void edit_rules(Panel* p, const std::string& dir)
{
    DirConfig dc;
    std::string err;
    if (!load_dir_config(dir, &dc, &err)) {
        show_message(p->window, GTK_MESSAGE_ERROR, "Cannot read the backup rules", err);
        return;
    }
    GtkWidget* d = gtk_dialog_new_with_buttons("Backup rules", GTK_WINDOW(p->window),
                                               (GtkDialogFlags)(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                                               "_Cancel", GTK_RESPONSE_CANCEL, "_Save", GTK_RESPONSE_OK, nullptr);
    gtk_window_set_default_size(GTK_WINDOW(d), 560, 440);
    GtkWidget* box = page_box();
    GtkWidget* title = gtk_label_new(nullptr);
    gchar* esc = g_markup_escape_text(dir.c_str(), -1);
    gtk_label_set_markup(GTK_LABEL(title), (std::string("<b>") + esc + "</b>").c_str());
    g_free(esc);
    gtk_label_set_xalign(GTK_LABEL(title), 0);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_pack_start(GTK_BOX(box), title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), dim_label(PATTERN_HELP), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), gtk_label_new_with_mnemonic("_Back up (include):"), FALSE, FALSE, 0);
    GtkWidget* inc = pattern_editor(dc.include);
    gtk_box_pack_start(GTK_BOX(box), scrolled(inc, 90), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), gtk_label_new_with_mnemonic("_Leave out (ignore):"), FALSE, FALSE, 0);
    GtkWidget* ign = pattern_editor(dc.ignore);
    gtk_box_pack_start(GTK_BOX(box), scrolled(ign, 90), TRUE, TRUE, 0);
    for (GList* l = gtk_container_get_children(GTK_CONTAINER(box)); l; l = l->next)
        if (GTK_IS_LABEL(l->data)) gtk_label_set_xalign(GTK_LABEL(l->data), 0);
    gtk_box_pack_start(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(d))), box, TRUE, TRUE, 0);
    gtk_widget_show_all(d);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_OK) {
        dc.include = split_lines(text_view_text(inc));
        dc.ignore = split_lines(text_view_text(ign));
        if (!save_dir_config(dc, &err)) show_message(p->window, GTK_MESSAGE_ERROR, "Cannot save the backup rules", err);
        else if (dc.include.empty())
            show_message(p->window, GTK_MESSAGE_WARNING, "Nothing is selected for backup",
                         "Without include patterns, nothing in this folder is backed up. Use '*' to back up "
                         "everything.");
    }
    gtk_widget_destroy(d);
    app_refresh(p->app);
    panel_reload_lists(p);
}

static void on_tree_add(GtkButton*, Panel* p)
{
    GtkWidget* fc = gtk_file_chooser_dialog_new("Choose a folder to back up", GTK_WINDOW(p->window),
                                                GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, "_Cancel", GTK_RESPONSE_CANCEL,
                                                "_Back up this folder", GTK_RESPONSE_ACCEPT, nullptr);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(fc), home_dir().c_str());
    std::string dir;
    if (gtk_dialog_run(GTK_DIALOG(fc)) == GTK_RESPONSE_ACCEPT) {
        gchar* f = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(fc));
        if (f) dir = normalize_path(f);
        g_free(f);
    }
    gtk_widget_destroy(fc);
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
                if (std::find(g.roots.begin(), g.roots.end(), dir) == g.roots.end()) g.roots.push_back(dir);
            },
            &err);
    if (!ok) show_message(p->window, GTK_MESSAGE_ERROR, "Cannot add the folder", err);
    panel_reload_lists(p);
}

static void on_tree_edit(GtkButton*, Panel* p)
{
    std::string dir;
    if (selected_tree(p, &dir)) edit_rules(p, dir);
}

static void on_tree_row_activated(GtkTreeView*, GtkTreePath*, GtkTreeViewColumn*, Panel* p) { on_tree_edit(nullptr, p); }

static void on_tree_open(GtkButton*, Panel* p)
{
    std::string dir;
    if (!selected_tree(p, &dir)) return;
    gchar* uri = g_filename_to_uri(dir.c_str(), nullptr, nullptr);
    if (uri) gtk_show_uri_on_window(GTK_WINDOW(p->window), uri, GDK_CURRENT_TIME, nullptr);
    g_free(uri);
}

static void on_tree_remove(GtkButton*, Panel* p)
{
    std::string dir;
    if (!selected_tree(p, &dir)) return;
    GtkWidget* del = gtk_check_button_new_with_label(("Also delete the backup rules in " + dir + "/.bup").c_str());
    if (!confirm(p->window, "Stop backing up this folder?",
                 dir + "\n\nFiles already backed up stay on the silos.", "_Stop backing up", del))
        return;
    bool delete_rules = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(del));
    std::string err;
    app_modify_config(
        p->app, [&](GlobalConfig& g) { g.roots.erase(std::remove(g.roots.begin(), g.roots.end(), dir), g.roots.end()); },
        &err);
    if (delete_rules) {
        // Keep bup.log (history); drop the rules so the folder is no longer a backup tree.
        std::string bupdir = path_join(dir, ".bup");
        os_unlink(path_join(bupdir, "config.json"));
        os_rmdir(bupdir);  // only succeeds when empty
    }
    app_refresh(p->app);
    panel_reload_lists(p);
}

static void on_global_ignore(GtkButton*, Panel* p)
{
    GtkWidget* d = gtk_dialog_new_with_buttons("Global ignore patterns", GTK_WINDOW(p->window),
                                               (GtkDialogFlags)(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                                               "_Cancel", GTK_RESPONSE_CANCEL, "_Save", GTK_RESPONSE_OK, nullptr);
    gtk_window_set_default_size(GTK_WINDOW(d), 520, 360);
    GtkWidget* box = page_box();
    gtk_box_pack_start(GTK_BOX(box),
                       dim_label("Left out of every backup tree, unless a tree's own rules make an exception "
                                 "with '!pattern'."),
                       FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), dim_label(PATTERN_HELP), FALSE, FALSE, 0);
    GtkWidget* tv = pattern_editor(p->app->cfg.global_ignore);
    gtk_box_pack_start(GTK_BOX(box), scrolled(tv, 160), TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(d))), box, TRUE, TRUE, 0);
    gtk_widget_show_all(d);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_OK) {
        std::vector<std::string> pats = split_lines(text_view_text(tv));
        std::string err;
        if (!app_modify_config(p->app, [&](GlobalConfig& g) { g.global_ignore = pats; }, &err))
            show_message(p->window, GTK_MESSAGE_ERROR, "Could not save the configuration", err);
    }
    gtk_widget_destroy(d);
    panel_reload_lists(p);
}

static GtkWidget* build_trees_tab(Panel* p)
{
    GtkWidget* box = page_box();
    gtk_box_pack_start(GTK_BOX(box),
                       dim_label("Folders backed up to your silos. Each keeps its rules in a .bup folder inside it; "
                                 "folders nested inside another tree are covered by that tree."),
                       FALSE, FALSE, 0);
    p->tree_store = gtk_list_store_new(TREE_NCOLS, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    p->tree_view = gtk_tree_view_new_with_model(GTK_TREE_MODEL(p->tree_store));
    text_column(p->tree_view, "Folder", TREE_COL_PATH, true);
    gtk_tree_view_column_set_min_width(text_column(p->tree_view, "Backed up", TREE_COL_INCLUDE, false), 90);
    gtk_tree_view_column_set_min_width(text_column(p->tree_view, "Left out", TREE_COL_IGNORE, false), 90);
    text_column(p->tree_view, "Last backup", TREE_COL_LAST, false);
    g_signal_connect(p->tree_view, "row-activated", G_CALLBACK(on_tree_row_activated), p);
    gtk_box_pack_start(GTK_BOX(box), scrolled(p->tree_view, 160), TRUE, TRUE, 0);
    GtkWidget* row = button_row();
    add_button(row, "_Add folder...", G_CALLBACK(on_tree_add), p);
    add_button(row, "_Edit rules...", G_CALLBACK(on_tree_edit), p);
    add_button(row, "_Open folder", G_CALLBACK(on_tree_open), p);
    add_button(row, "_Stop backing up...", G_CALLBACK(on_tree_remove), p);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);

    GtkWidget* grow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    p->global_ignore_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(p->global_ignore_label), 0);
    gtk_label_set_ellipsize(GTK_LABEL(p->global_ignore_label), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(grow), p->global_ignore_label, TRUE, TRUE, 0);
    add_button(grow, "_Global ignore patterns...", G_CALLBACK(on_global_ignore), p);
    gtk_box_pack_start(GTK_BOX(box), grow, FALSE, FALSE, 6);
    return box;
}

// ---- schedule tab ---------------------------------------------------------------------

static void on_schedule_changed(GtkWidget*, Panel* p)
{
    if (p->updating) return;
    bool enabled = gtk_switch_get_active(GTK_SWITCH(p->sched_enabled));
    int hours = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(p->sched_interval));
    int idle = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(p->sched_idle));
    std::string err;
    if (!app_modify_config(
            p->app,
            [&](GlobalConfig& g) {
                g.schedule.enabled = enabled;
                g.schedule.interval_hours = hours;
                g.schedule.idle_minutes = idle;
            },
            &err))
        show_message(p->window, GTK_MESSAGE_ERROR, "Could not save the schedule", err);
    gtk_widget_set_sensitive(p->sched_interval, enabled);
    gtk_widget_set_sensitive(p->sched_idle, enabled);
}

static gboolean on_schedule_switch(GtkSwitch*, gboolean, Panel* p)
{
    // Let the switch update its state first, then save.
    g_idle_add(
        [](gpointer d) -> gboolean {
            on_schedule_changed(nullptr, (Panel*)d);
            return G_SOURCE_REMOVE;
        },
        p);
    return FALSE;
}

static void on_autostart_toggled(GtkToggleButton* b, Panel* p)
{
    if (p->updating) return;
    std::string err;
    if (!set_autostart(gtk_toggle_button_get_active(b), &err))
        show_message(p->window, GTK_MESSAGE_ERROR, "Could not change the login setting", err);
}

static GtkWidget* build_schedule_tab(Panel* p)
{
    GtkWidget* box = page_box();
    GtkWidget* grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 12);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    int row = 0;
    auto label = [&](const char* text, GtkWidget* w, const char* suffix) {
        GtkWidget* l = gtk_label_new_with_mnemonic(text);
        gtk_label_set_xalign(GTK_LABEL(l), 0);
        gtk_label_set_mnemonic_widget(GTK_LABEL(l), w);
        gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
        GtkWidget* h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_box_pack_start(GTK_BOX(h), w, FALSE, FALSE, 0);
        if (suffix) gtk_box_pack_start(GTK_BOX(h), gtk_label_new(suffix), FALSE, FALSE, 0);
        gtk_grid_attach(GTK_GRID(grid), h, 1, row, 1, 1);
        row++;
    };
    p->sched_enabled = gtk_switch_new();
    g_signal_connect(p->sched_enabled, "state-set", G_CALLBACK(on_schedule_switch), p);
    label("Back up _automatically", p->sched_enabled, nullptr);
    p->sched_interval = gtk_spin_button_new_with_range(1, 168, 1);
    g_signal_connect(p->sched_interval, "value-changed", G_CALLBACK(on_schedule_changed), p);
    label("Back up _every", p->sched_interval, "hours");
    p->sched_idle = gtk_spin_button_new_with_range(0, 240, 5);
    g_signal_connect(p->sched_idle, "value-changed", G_CALLBACK(on_schedule_changed), p);
    label("Wait until the computer has been _idle for", p->sched_idle, "minutes");
    gtk_box_pack_start(GTK_BOX(box), grid, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box),
                       dim_label("A due backup waits for you to step away from the computer, so it does not slow "
                                 "down your work. If you never do, it runs anyway once it is a full interval late. "
                                 "After a failed backup, bup tries again within an hour."),
                       FALSE, FALSE, 0);
    p->sched_info = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(p->sched_info), 0);
    gtk_label_set_line_wrap(GTK_LABEL(p->sched_info), TRUE);
    gtk_box_pack_start(GTK_BOX(box), p->sched_info, FALSE, FALSE, 6);
    p->sched_autostart = gtk_check_button_new_with_mnemonic("_Start bup when I log in");
    g_signal_connect(p->sched_autostart, "toggled", G_CALLBACK(on_autostart_toggled), p);
    gtk_box_pack_start(GTK_BOX(box), p->sched_autostart, FALSE, FALSE, 6);
    return box;
}

// ---- lists ------------------------------------------------------------------------

void panel_reload_lists(Panel* p)
{
    App* a = p->app;
    p->updating = true;

    std::string keep_silo, keep_tree;
    SiloEntry sel;
    if (selected_silo(p, &sel)) keep_silo = sel.name;
    selected_tree(p, &keep_tree);

    gtk_list_store_clear(p->silo_store);
    for (const SiloEntry& s : a->cfg.silos) {
        GtkTreeIter it;
        gtk_list_store_append(p->silo_store, &it);
        std::string addr = s.host + ":" + std::to_string(s.port);
        std::string fp = s.fingerprint.size() > 26 ? s.fingerprint.substr(0, 26) + "..." : s.fingerprint;
        gtk_list_store_set(p->silo_store, &it, SILO_COL_ENABLED, s.enabled, SILO_COL_NAME, s.name.c_str(),
                           SILO_COL_ADDRESS, addr.c_str(), SILO_COL_ACCOUNT, s.account.c_str(), SILO_COL_FINGERPRINT,
                           fp.c_str(), -1);
        if (s.name == keep_silo)
            gtk_tree_selection_select_iter(gtk_tree_view_get_selection(GTK_TREE_VIEW(p->silo_view)), &it);
    }

    gtk_list_store_clear(p->tree_store);
    std::vector<std::string> roots = a->cfg.roots;
    std::sort(roots.begin(), roots.end());
    for (const std::string& r : roots) {
        DirConfig dc;
        std::string err;
        bool exists = has_bup_dir(r);
        if (exists) load_dir_config(r, &dc, &err);
        std::string last = "folder missing";
        if (exists) {
            last.clear();
            for (const SiloStatus& s : silo_statuses(a->cfg, {r}))
                last += (last.empty() ? "" : ",  ") + s.silo + ": " + (s.never ? "never" : format_minutes(s.last_success));
        }
        GtkTreeIter it;
        gtk_list_store_append(p->tree_store, &it);
        gtk_list_store_set(p->tree_store, &it, TREE_COL_PATH, r.c_str(), TREE_COL_INCLUDE,
                           join_lines(dc.include, " ").c_str(), TREE_COL_IGNORE, join_lines(dc.ignore, " ").c_str(),
                           TREE_COL_LAST, last.c_str(), -1);
        if (r == keep_tree)
            gtk_tree_selection_select_iter(gtk_tree_view_get_selection(GTK_TREE_VIEW(p->tree_view)), &it);
    }
    std::string gi = "Left out everywhere: " +
                     (a->cfg.global_ignore.empty() ? std::string("(nothing)") : join_lines(a->cfg.global_ignore, "  "));
    gtk_label_set_text(GTK_LABEL(p->global_ignore_label), gi.c_str());

    const ScheduleConfig& sc = a->cfg.schedule;
    gtk_switch_set_active(GTK_SWITCH(p->sched_enabled), sc.enabled);
    gtk_switch_set_state(GTK_SWITCH(p->sched_enabled), sc.enabled);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(p->sched_interval), sc.interval_hours);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(p->sched_idle), sc.idle_minutes);
    gtk_widget_set_sensitive(p->sched_interval, sc.enabled);
    gtk_widget_set_sensitive(p->sched_idle, sc.enabled);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(p->sched_autostart), autostart_enabled());
    p->updating = false;
}

// ---- window -------------------------------------------------------------------------

static gboolean on_window_delete(GtkWidget* w, GdkEvent*, Panel*)
{
    // Closing the window keeps bup running in the tray.
    gtk_widget_hide(w);
    return TRUE;
}

Panel* panel_create(App* a)
{
    Panel* p = new Panel();
    p->app = a;
    p->window = gtk_application_window_new(a->gtk);
    gtk_window_set_title(GTK_WINDOW(p->window), "bup backup");
    gtk_window_set_icon_name(GTK_WINDOW(p->window), "drive-harddisk");
    gtk_window_set_default_size(GTK_WINDOW(p->window), 780, 540);
    g_signal_connect(p->window, "delete-event", G_CALLBACK(on_window_delete), p);

    p->notebook = gtk_notebook_new();
    gtk_notebook_append_page(GTK_NOTEBOOK(p->notebook), build_status_tab(p), gtk_label_new_with_mnemonic("_Status"));
    gtk_notebook_append_page(GTK_NOTEBOOK(p->notebook), build_silos_tab(p), gtk_label_new_with_mnemonic("S_ilos"));
    gtk_notebook_append_page(GTK_NOTEBOOK(p->notebook), build_trees_tab(p),
                             gtk_label_new_with_mnemonic("Backup _trees"));
    gtk_notebook_append_page(GTK_NOTEBOOK(p->notebook), build_schedule_tab(p),
                             gtk_label_new_with_mnemonic("Sche_dule"));
    gtk_container_add(GTK_CONTAINER(p->window), p->notebook);
    gtk_widget_show_all(p->notebook);
    gtk_widget_set_visible(p->cancel_btn, FALSE);
    return p;
}

void panel_present(Panel* p, PanelTab tab, const std::string& token)
{
    gtk_notebook_set_current_page(GTK_NOTEBOOK(p->notebook), (int)tab);
    if (!token.empty()) gtk_window_set_startup_id(GTK_WINDOW(p->window), token.c_str());
    gtk_window_present(GTK_WINDOW(p->window));
}

bool panel_save_screenshots(Panel* p, const std::string& dir)
{
    static const char* names[] = {"status", "silos", "trees", "schedule"};
    bool ok = true;
    for (int i = 0; i < 4; i++) {
        gtk_notebook_set_current_page(GTK_NOTEBOOK(p->notebook), i);
        for (int k = 0; k < 20; k++) {
            while (gtk_events_pending()) gtk_main_iteration();
            g_usleep(10000);
        }
        GtkAllocation al;
        gtk_widget_get_allocation(p->window, &al);
        cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, al.width, al.height);
        cairo_t* cr = cairo_create(surf);
        gtk_widget_draw(p->window, cr);
        cairo_destroy(cr);
        std::string path = dir + "/panel_" + names[i] + ".png";
        ok &= cairo_surface_write_to_png(surf, path.c_str()) == CAIRO_STATUS_SUCCESS;
        cairo_surface_destroy(surf);
    }
    return ok;
}
