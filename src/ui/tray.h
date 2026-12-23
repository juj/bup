// System tray icon with a menu.
//
// Linux (gtk/tray.cpp): the StatusNotifierItem D-Bus protocol, with the menu
// exported over com.canonical.dbusmenu. This is what GNOME (Ubuntu's
// AppIndicator extension), KDE and most other Linux desktops display. On
// GNOME a click opens the menu and a double-click calls Activate; on KDE a
// left click calls Activate and a right click opens the menu. Where GNOME has
// no such tray host (Debian), bup's own GNOME Shell extension shows the icon;
// see gtk/gnome_shell.h.
//
// Windows (win/tray.cpp): a notification area icon. A left click activates,
// a right click opens the menu.
//
// macOS (mac/tray.mm): a menu bar item. Clicks work as on Windows; a click
// with the Control key held counts as a right click.
#pragma once

#include <functional>
#include <string>
#include <vector>

enum TrayIconState {
    TRAY_ICON_OK,      // everything backed up recently
    TRAY_ICON_BUSY,    // backup running
    TRAY_ICON_WARN,    // backup overdue or never done
    TRAY_ICON_ERROR,   // last backup failed
    TRAY_ICON_NEUTRAL, // nothing configured yet
};

struct TrayMenuItem {
    int id = 0;  // > 0, unique
    std::string label;
    bool enabled = true;
    bool separator = false;
};

struct TrayCallbacks {
    std::function<void()> activate;                       // double-click / primary activation
    std::function<void(int id)> menu_clicked;
    std::function<void()> menu_about_to_show;             // refresh status lines
    std::function<void(const std::string&)> activation_token;  // xdg-activation token for the next window
    std::function<void()> host_changed;                   // Linux only: see tray_host_missing()
};

struct Tray;

Tray* tray_create(const char* id, const char* title, const TrayCallbacks& cb);
void tray_destroy(Tray* t);

// Replaces the menu (emits LayoutUpdated only when it actually changed).
void tray_set_menu(Tray* t, const std::vector<TrayMenuItem>& items);
void tray_set_icon(Tray* t, TrayIconState state);
void tray_set_tooltip(Tray* t, const std::string& title, const std::string& text);

// True once the tray host accepted the icon.
bool tray_is_registered(Tray* t);

// Linux only: true if nothing on this desktop can show the icon. False until
// that is known.
bool tray_host_missing(Tray* t);

// Renders the icon for `state` at `size` pixels to a PNG (for screenshots).
bool tray_save_icon_png(TrayIconState state, int size, const char* path);
