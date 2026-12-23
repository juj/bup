// The GNOME Shell extension that shows bup's icon on desktops where GNOME has
// no other tray host, such as Debian. Its source is in gtk/gnome-extension/
// and is built into bup_ui.
#pragma once

#include <string>

enum GnomeTrayState {
    GNOME_TRAY_NOT_GNOME,    // no GNOME Shell in this session
    GNOME_TRAY_UNSUPPORTED,  // the extension does not support this GNOME version
    GNOME_TRAY_AVAILABLE,    // can be installed (or enabled again)
    GNOME_TRAY_EXTENSIONS_OFF,  // installed, but the user turned all extensions off
    GNOME_TRAY_INSTALLED,    // installed and enabled; GNOME loads it at the next login
};

GnomeTrayState gnome_tray_state();

// True if the extension's files are in the user's extension directory.
bool gnome_tray_files_exist();

// Writes the extension to ~/.local/share/gnome-shell/extensions and enables it.
bool gnome_tray_install(std::string* err);
bool gnome_tray_uninstall(std::string* err);
