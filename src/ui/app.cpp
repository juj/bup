#include "ui/app.h"
#include "common/log.h"
#include "common/util.h"
#include "ui/idle.h"
#include "ui/panel.h"
#include "ui/platform.h"

#include <stdint.h>

#include <memory>

enum MenuId {
    MENU_OPEN = 1,
    MENU_SILOS,
    MENU_SCHEDULE,
    MENU_BACKUP_NOW,
    MENU_CANCEL,
    MENU_QUIT,
    MENU_SEP1,
    MENU_SEP2,
    MENU_STATUS_BASE = 100,
};

static const size_t MAX_LOG_LINES = 5000;

std::string format_minutes(int64_t t)
{
    std::string s = format_local_time(t);
    return s.substr(0, 16);
}

std::string trees_line(size_t n)
{
    if (n == 0) return "No directory trees selected for backup";
    return std::to_string(n) + " directory tree" + (n == 1 ? "" : "s") + " selected for backup";
}

std::string silo_status_line(const SiloStatus& s)
{
    std::string line = "Silo " + s.silo + ": ";
    if (s.last_attempt != 0 && !s.last_attempt_ok) {
        std::string err = s.last_error;
        size_t nl = err.find('\n');
        if (nl != std::string::npos) err = err.substr(0, nl);
        if (err.size() > 60) err = err.substr(0, 57) + "...";
        line += "Last backup failed " + format_minutes(s.last_attempt);
        if (!err.empty()) line += " (" + err + ")";
        return line;
    }
    if (s.never) return line + (s.last_attempt ? "Not every tree backed up yet" : "Not backed up yet");
    return line + "Last successful backup " + format_minutes(s.last_success);
}

// ---- tray menu and icon ----------------------------------------------------------

static void update_tray(App* a)
{
    std::vector<TrayMenuItem> m;
    int sid = MENU_STATUS_BASE;
    std::string tip;
    auto status = [&](const std::string& text) {
        TrayMenuItem it;
        it.id = sid++;
        it.label = text;
        it.enabled = false;
        m.push_back(it);
        tip += (tip.empty() ? "" : "\n") + text;
    };
    if (!a->cfg_error.empty()) status("Configuration error: " + a->cfg_error);
    if (a->statuses.empty()) status("No silos configured");
    for (const SiloStatus& s : a->statuses) status(silo_status_line(s));
    status(trees_line(a->trees.size()));
    if (a->running) status("Backup in progress...");
    else if (!a->statuses.empty() && !a->trees.empty()) status(a->decision.reason);
    TrayMenuItem sep;
    sep.separator = true;
    sep.id = MENU_SEP1;
    m.push_back(sep);
    auto action = [&](int id, const char* label, bool enabled) {
        TrayMenuItem it;
        it.id = id;
        it.label = label;
        it.enabled = enabled;
        m.push_back(it);
    };
    action(MENU_OPEN, "Open", true);
    action(MENU_SILOS, "Silos...", true);
    action(MENU_SCHEDULE, "Backup schedule...", true);
    if (a->running) action(MENU_CANCEL, "Cancel backup", true);
    else action(MENU_BACKUP_NOW, "Backup now", !a->statuses.empty() && !a->trees.empty());
    sep.id = MENU_SEP2;
    m.push_back(sep);
    action(MENU_QUIT, "Quit", true);
    a->menu = m;
    tray_set_menu(a->tray, m);
    tray_set_tooltip(a->tray, "bup backup", tip);

    TrayIconState icon = TRAY_ICON_OK;
    int64_t interval = (int64_t)(a->cfg.schedule.interval_hours * 3600);
    if (interval < 3600) interval = 3600;
    if (a->running) icon = TRAY_ICON_BUSY;
    else if (a->statuses.empty() || a->trees.empty()) icon = TRAY_ICON_NEUTRAL;
    else {
        for (const SiloStatus& s : a->statuses) {
            if (s.last_attempt != 0 && !s.last_attempt_ok) icon = TRAY_ICON_ERROR;
            else if (icon == TRAY_ICON_OK && (s.never || now_seconds() > s.last_success + 2 * interval))
                icon = TRAY_ICON_WARN;
        }
    }
    tray_set_icon(a->tray, icon);
}

void app_refresh(App* a)
{
    std::string text;
    read_whole_file(global_config_path(), &text);
    bool changed = text != a->cfg_text;
    a->cfg_text = text;
    GlobalConfig g;
    std::string err;
    if (load_global_config(&g, &err)) {
        a->cfg = g;
        a->cfg_error.clear();
    } else {
        a->cfg_error = err;
    }
    a->trees = registered_trees(a->cfg);
    a->statuses = silo_statuses(a->cfg, a->trees);
    a->idle_seconds = session_idle_seconds(&a->idle_source);

    ScheduleInput in;
    in.cfg = a->cfg.schedule;
    in.now = now_seconds();
    in.have_silos = !a->statuses.empty();
    in.have_trees = !a->trees.empty();
    in.idle_seconds = a->idle_seconds;
    in.last_success = INT64_MAX;
    for (const SiloStatus& s : a->statuses) {
        if (s.never) in.last_success = 0;
        else if (s.last_success < in.last_success) in.last_success = s.last_success;
        if (s.last_attempt > in.last_attempt) in.last_attempt = s.last_attempt;
        if (s.last_attempt && !s.last_attempt_ok) in.last_attempt_failed = true;
    }
    if (in.last_success == INT64_MAX) in.last_success = 0;
    if (a->last_attempt >= in.last_attempt) {
        in.last_attempt = a->last_attempt;
        in.last_attempt_failed = in.last_attempt_failed || a->last_attempt_failed;
    }
    a->decision = schedule_decide(in);

    update_tray(a);
    if (a->panel) {
        if (changed) panel_reload_lists(a->panel);
        panel_update_status(a->panel);
    }
}

bool app_modify_config(App* a, const std::function<void(GlobalConfig&)>& change, std::string* err)
{
    GlobalConfig g;
    if (!load_global_config(&g, err)) return false;
    change(g);
    if (!save_global_config(g, err)) return false;
    app_refresh(a);
    return true;
}

// ---- backup worker ----------------------------------------------------------------

static void append_log(App* a, const std::string& line)
{
    a->log.push_back(line);
    while (a->log.size() > MAX_LOG_LINES) a->log.pop_front();
    if (a->panel) panel_append_log(a->panel, line);
}

static void flush_lines(App* a)
{
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> lk(a->queue_mu);
        lines.swap(a->queued_lines);
        a->flush_queued = false;
    }
    for (const std::string& l : lines) append_log(a, l);
    if (!lines.empty()) a->activity = lines.back();
}

static void backup_done(App* a, const BackupRunResult& r)
{
    flush_lines(a);
    if (a->worker.joinable()) a->worker.join();
    a->running = false;
    if (r.lock_busy) {
        // A `bup backup` from the command line holds the lock; not a failure.
        append_log(a, "Another backup is already running; will try again later.");
    } else {
        a->last_attempt = now_seconds();
        a->last_attempt_failed = !r.ok;
        a->last_error = r.error;
        if (a->last_error.empty())
            for (const TreeRunResult& t : r.trees) {
                if (!t.error.empty() && a->last_error.empty()) a->last_error = t.error;
                for (const SiloRunResult& s : t.silos)
                    if (!s.stats.ok && a->last_error.empty()) a->last_error = s.silo + ": " + s.stats.error;
            }
        if (!r.error.empty()) append_log(a, "Backup failed: " + r.error);
        append_log(a, std::string("Backup ") + (r.ok ? "finished successfully" : "finished with errors") + " at " +
                          format_local_time(now_seconds()));
    }
    LOGI("backup run finished: ok=%d busy=%d %s", r.ok, r.lock_busy, a->last_error.c_str());
    a->activity.clear();
    app_refresh(a);
}

void app_start_backup(App* a, bool scheduled)
{
    if (a->running) return;
    if (a->worker.joinable()) a->worker.join();
    GlobalConfig g;
    std::string err;
    if (!load_global_config(&g, &err)) {
        append_log(a, "Cannot start backup: " + err);
        return;
    }
    std::vector<std::string> trees = registered_trees(g);
    a->running = true;
    a->cancel = false;
    a->scheduled_run = scheduled;
    a->run_started = now_seconds();
    a->log.clear();
    if (a->panel) panel_clear_log(a->panel);
    append_log(a, std::string(scheduled ? "Scheduled" : "Manual") + " backup started at " +
                      format_local_time(a->run_started));
    LOGI("starting %s backup of %zu trees", scheduled ? "scheduled" : "manual", trees.size());

    a->worker = std::thread([a, g, trees]() {
        Printer printer;
        printer.sink = [a](const std::string& line, bool) {
            std::lock_guard<std::mutex> lk(a->queue_mu);
            a->queued_lines.push_back(line);
            if (!a->flush_queued) {
                a->flush_queued = true;
                ui_post([a] { flush_lines(a); });
            }
        };
        BackupRunOptions opt;
        opt.cancel = &a->cancel;
        opt.wait_for_lock = false;
        auto res = std::make_shared<BackupRunResult>();
        run_backups(g, trees, opt, &printer, res.get());
        ui_post([a, res] { backup_done(a, *res); });
    });
    app_refresh(a);
}

void app_cancel_backup(App* a)
{
    if (!a->running) return;
    a->cancel = true;
    append_log(a, "Cancelling...");
}

void app_open_panel(App* a, PanelTab tab)
{
    if (!a->panel) {
        a->panel = panel_create(a);
        panel_reload_lists(a->panel);
        for (const std::string& l : a->log) panel_append_log(a->panel, l);
    }
    panel_update_status(a->panel);
    panel_present(a->panel, tab, a->activation_token);
    a->activation_token.clear();
    LOGI("panel opened (tab %d)", (int)tab);
}

void app_quit(App* a)
{
    if (a->running) {
        a->cancel = true;
        LOGI("quit: cancelling running backup");
        for (int i = 0; i < 100 && a->running; i++) {
            ui_pump_events();
            if (a->running) os_sleep_ms(50);
        }
        if (a->running && a->worker.joinable()) a->worker.detach();  // stuck in I/O; process exit ends it
    }
    LOGI("quit");
    ui_quit();
}

void app_menu_clicked(App* a, int id)
{
    switch (id) {
    case MENU_OPEN: app_open_panel(a, TAB_STATUS); break;
    case MENU_SILOS: app_open_panel(a, TAB_SILOS); break;
    case MENU_SCHEDULE: app_open_panel(a, TAB_SCHEDULE); break;
    case MENU_BACKUP_NOW: app_start_backup(a, false); break;
    case MENU_CANCEL: app_cancel_backup(a); break;
    case MENU_QUIT: app_quit(a); break;
    }
}
