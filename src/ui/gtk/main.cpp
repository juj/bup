// bup_ui: persistent backup daemon with a system tray icon and settings window.
#include "common/log.h"
#include "common/util.h"
#include "common/wire.h"
#include "ui/app.h"
#include "ui/gtk/gnome_shell.h"
#include "ui/panel.h"
#include "ui/platform.h"
#include "ui/tray.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include <glib-unix.h>
#include <gtk/gtk.h>

static const char* APP_ID = "io.github.juj.bup";
static GApplication* g_app;

// ---- ui/platform.h -----------------------------------------------------------------

void ui_post(std::function<void()> fn)
{
    g_idle_add(
        [](gpointer p) -> gboolean {
            auto* f = (std::function<void()>*)p;
            (*f)();
            delete f;
            return G_SOURCE_REMOVE;
        },
        new std::function<void()>(std::move(fn)));
}

void ui_pump_events()
{
    while (g_main_context_iteration(nullptr, FALSE)) {
    }
}

void ui_quit() { g_application_quit(g_app); }

// ---------------------------------------------------------------------------------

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
        "  --install        add bup to the applications menu and start it at login; on a\n"
        "                   GNOME desktop without tray icons, also install a GNOME Shell\n"
        "                   extension that shows bup's icon\n"
        "  --uninstall      remove all of these again\n"
        "  --verbose        write a debug log to ~/.bup/debug_bup_ui.log\n"
        "  --version        print version information\n");
}

static void write_menu_text(App* a, const std::string& path)
{
    std::string out;
    for (const TrayMenuItem& it : a->menu)
        out += it.separator ? std::string("----\n") : (it.enabled ? "" : "(disabled) ") + it.label + "\n";
    write_file_atomic(path, out);
}

static gboolean take_screenshots(gpointer data)
{
    App* a = (App*)data;
    const char* dir = (const char*)g_object_get_data(G_OBJECT(a->gtk), "screenshot-dir");
    app_open_panel(a, TAB_STATUS);
    bool ok = panel_save_screenshots(a->panel, dir);
    static const char* names[] = {"ok", "busy", "warn", "error", "neutral"};
    for (int s = 0; s < 5; s++)
        for (int size : {22, 64})
            ok &= tray_save_icon_png((TrayIconState)s, size,
                                     (std::string(dir) + "/icon_" + names[s] + "_" + std::to_string(size) + ".png").c_str());
    write_menu_text(a, std::string(dir) + "/menu.txt");
    printf("screenshots %s in %s\n", ok ? "saved" : "FAILED", dir);
    g_application_quit(G_APPLICATION(a->gtk));
    return G_SOURCE_REMOVE;
}

static gboolean on_tick(gpointer data)
{
    App* a = (App*)data;
    app_refresh(a);
    if (a->decision.run && !a->running) {
        LOGI("schedule: %s", a->decision.reason.c_str());
        app_start_backup(a, true);
    }
    return G_SOURCE_CONTINUE;
}

static bool bus_name_has_owner(const char* name)
{
    GDBusConnection* conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!conn) return false;
    GVariant* v = g_dbus_connection_call_sync(conn, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                              "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", name),
                                              G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    gboolean owned = FALSE;
    if (v) {
        g_variant_get(v, "(b)", &owned);
        g_variant_unref(v);
    }
    g_object_unref(conn);
    return owned;
}

// The part of --install that makes GNOME show the icon, if it needs one.
static bool install_gnome_tray(std::string* err)
{
    bool update = gnome_tray_files_exist();  // possibly from an older bup_ui
    if (!update && bus_name_has_owner("org.kde.StatusNotifierWatcher")) return true;
    GnomeTrayState state = gnome_tray_state();
    if (state == GNOME_TRAY_NOT_GNOME && !update) return true;
    if (state == GNOME_TRAY_UNSUPPORTED) {
        printf("bup has no tray icon support for this GNOME version. Install the AppIndicator extension\n"
               "(on Debian: gnome-shell-extension-appindicator) to see bup's icon.\n");
        return true;
    }
    if (!gnome_tray_install(err)) return false;
    printf("Installed the GNOME Shell extension that shows bup's icon. Log out and back in to load it.\n");
    if (gnome_tray_state() == GNOME_TRAY_EXTENSIONS_OFF)
        printf("GNOME extensions are turned off. Turn them on in the Extensions app to see the icon.\n");
    return true;
}

static gboolean on_unix_signal(gpointer data)
{
    app_quit((App*)data);
    return G_SOURCE_REMOVE;
}

static void on_startup(GApplication*, App* a)
{
    TrayCallbacks cb;
    cb.activate = [a]() { app_open_panel(a, TAB_STATUS); };
    cb.menu_clicked = [a](int id) { app_menu_clicked(a, id); };
    cb.menu_about_to_show = [a]() { app_refresh(a); };
    cb.activation_token = [a](const std::string& t) { a->activation_token = t; };
    cb.host_changed = [a]() {
        if (tray_host_missing(a->tray)) LOGW("tray: nothing on this desktop shows tray icons");
        if (a->panel) panel_update_status(a->panel);
    };
    a->tray = tray_create("bup", "bup backup", cb);
    g_application_hold(G_APPLICATION(a->gtk));  // keep running without windows
    app_refresh(a);
    if (a->tick_ms > 0) {  // 0: screenshot mode, no automatic backups
        g_timeout_add(a->tick_ms, on_tick, a);
        // Evaluate the schedule soon after start too (e.g. a backup overdue since boot).
        g_timeout_add(std::min(a->tick_ms, 5000), [](gpointer d) -> gboolean {
            on_tick(d);
            return G_SOURCE_REMOVE;
        }, a);
    }
    g_unix_signal_add(SIGTERM, on_unix_signal, a);
    g_unix_signal_add(SIGINT, on_unix_signal, a);
    LOGI("bup_ui started (tick %d ms)", a->tick_ms);
}

static void on_activate(GApplication*, App* a)
{
    bool first = a->first_activation;
    a->first_activation = false;
    if (first && a->background) return;
    app_open_panel(a, TAB_STATUS);
}

int main(int argc, char** argv)
{
    bool verbose = false, background = false, install = false, uninstall = false;
    std::string screenshot_dir;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--verbose" || arg == "-v") verbose = true;
        else if (arg == "--background") background = true;
        else if (arg == "--install") install = true;
        else if (arg == "--uninstall") uninstall = true;
        else if (arg == "--screenshot" && i + 1 < argc) screenshot_dir = argv[++i];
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
    signal(SIGPIPE, SIG_IGN);

    if (install || uninstall) {
        std::string err;
        if (!set_launcher(install, &err) || !set_autostart(install, &err) ||
            !(install ? install_gnome_tray(&err) : gnome_tray_uninstall(&err))) {
            fprintf(stderr, "bup_ui: %s\n", err.c_str());
            return 1;
        }
        printf(install ? "bup added to the applications menu and set to start at login.\n"
                       : "bup removed from the applications menu and from login startup.\n");
        return 0;
    }

    App* a = new App();
    a->background = background || !screenshot_dir.empty();
    if (const char* t = getenv("BUP_UI_TICK_MS")) a->tick_ms = atoi(t) > 0 ? atoi(t) : a->tick_ms;

    GApplicationFlags flags = screenshot_dir.empty() ? G_APPLICATION_DEFAULT_FLAGS : G_APPLICATION_NON_UNIQUE;
    a->gtk = gtk_application_new(APP_ID, flags);
    g_app = G_APPLICATION(a->gtk);
    g_signal_connect(a->gtk, "startup", G_CALLBACK(on_startup), a);
    g_signal_connect(a->gtk, "activate", G_CALLBACK(on_activate), a);

    GError* err = nullptr;
    if (!g_application_register(G_APPLICATION(a->gtk), nullptr, &err)) {
        fprintf(stderr, "bup_ui: %s\n", err ? err->message : "cannot start");
        return 1;
    }
    if (g_application_get_is_remote(G_APPLICATION(a->gtk))) {
        // Another bup_ui is running. Without --background, ask it to show its window.
        LOGI("another instance is running; %s", background ? "exiting" : "activating it");
        if (background) return 0;
        // g_application_run() forwards the activation and waits until it was delivered.
        char* rargs[] = {argv[0], nullptr};
        return g_application_run(G_APPLICATION(a->gtk), 1, rargs);
    }
    if (!screenshot_dir.empty()) {
        a->tick_ms = 0;
        make_dirs(screenshot_dir);
        g_object_set_data_full(G_OBJECT(a->gtk), "screenshot-dir", g_strdup(screenshot_dir.c_str()), g_free);
        g_timeout_add(300, take_screenshots, a);
    }
    char* args[] = {argv[0], nullptr};
    int rc = g_application_run(G_APPLICATION(a->gtk), 1, args);
    if (a->worker.joinable()) {
        if (a->running) a->worker.detach();
        else a->worker.join();
    }
    tray_destroy(a->tray);
    g_object_unref(a->gtk);
    log_close();
    return rc;
}
