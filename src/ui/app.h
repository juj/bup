// bup_ui: the backup daemon state shared by the tray icon and the panel.
#pragma once

#include "client/backup_run.h"
#include "client/config.h"
#include "ui/schedule.h"
#include "ui/tray.h"

#include <stdint.h>

#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

typedef struct _GtkApplication GtkApplication;  // Linux only
struct Panel;

enum PanelTab { TAB_STATUS = 0, TAB_SILOS = 1, TAB_TREES = 2, TAB_SCHEDULE = 3 };

struct App {
    GtkApplication* gtk = nullptr;
    Tray* tray = nullptr;
    Panel* panel = nullptr;
    bool background = false;      // started at login: no window on first start
    bool first_activation = true;
    int tick_ms = 30000;           // how often the schedule is evaluated

    // Refreshed by app_refresh().
    GlobalConfig cfg;
    std::string cfg_error;
    std::string cfg_text;          // raw ~/.bup/config.json, to notice outside edits
    std::vector<std::string> trees;
    std::vector<SiloStatus> statuses;
    ScheduleDecision decision;
    int64_t idle_seconds = -1;
    std::string idle_source;
    std::vector<TrayMenuItem> menu;

    // Backup worker.
    std::thread worker;
    std::atomic<bool> running{false};
    std::atomic<bool> cancel{false};
    bool scheduled_run = false;
    int64_t run_started = 0;
    std::mutex queue_mu;
    std::vector<std::string> queued_lines;
    bool flush_queued = false;
    std::string activity;          // latest progress line
    std::deque<std::string> log;   // output of the current/last run (bounded)

    // Outcome of this daemon's own most recent run (complements bup.log).
    int64_t last_attempt = 0;
    bool last_attempt_failed = false;
    std::string last_error;

    std::string activation_token;  // from the tray host, for focusing the panel on Wayland
};

// Re-reads configuration and logs, re-evaluates the schedule, and updates
// the tray icon, its menu and the panel.
void app_refresh(App* a);

void app_start_backup(App* a, bool scheduled);
void app_cancel_backup(App* a);
void app_open_panel(App* a, PanelTab tab);
void app_quit(App* a);
void app_menu_clicked(App* a, int id);

// Loads the current config, applies `change`, saves it and refreshes.
bool app_modify_config(App* a, const std::function<void(GlobalConfig&)>& change, std::string* err);

// "Silo A: Last successful backup 2026-12-21 12:00" style summary.
std::string silo_status_line(const SiloStatus& s);
std::string format_minutes(int64_t unix_seconds);  // "2026-12-21 12:00"
// "2 directory trees selected for backup"
std::string trees_line(size_t n);

// Login autostart and app launcher. Linux: ~/.config/autostart and
// ~/.local/share/applications. Windows: the Startup and Programs folders of
// the Start menu. macOS: ~/Library/LaunchAgents and an app in ~/Applications.
bool autostart_enabled();
bool set_autostart(bool on, std::string* err);
bool set_launcher(bool on, std::string* err);
