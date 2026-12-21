// Desktop integration on Linux: XDG autostart and application launcher entries.
#include "common/util.h"
#include "ui/app.h"

#include <errno.h>

static const char* APP_DESKTOP_ID = "io.github.juj.bup.desktop";

static std::string self_exe()
{
    std::string s = os_self_exe();
    return s.empty() ? "bup_ui" : s;
}

static std::string desktop_entry(bool autostart)
{
    std::string e = "[Desktop Entry]\n"
                     "Type=Application\n"
                     "Name=bup backup\n"
                     "Comment=Continuous backups to your bup silos\n"
                     "Exec=\"" + self_exe() + "\"" + (autostart ? " --background" : "") + "\n"
                     "Icon=drive-harddisk\n"
                     "Terminal=false\n"
                     "Categories=Utility;Archiving;\n"
                     "StartupNotify=" + (autostart ? "false" : "true") + "\n";
    if (autostart) e += "X-GNOME-Autostart-enabled=true\n";
    return e;
}

static std::string config_home()
{
    std::string x = os_env("XDG_CONFIG_HOME");
    return !x.empty() ? x : home_dir() + "/.config";
}

static std::string data_home()
{
    std::string x = os_env("XDG_DATA_HOME");
    return !x.empty() ? x : home_dir() + "/.local/share";
}

static std::string autostart_path() { return config_home() + "/autostart/" + APP_DESKTOP_ID; }

bool autostart_enabled() { return os_exists(autostart_path()); }

static bool write_or_remove(const std::string& path, bool on, const std::string& content, std::string* err)
{
    if (!on) {
        if (!os_unlink(path) && errno != ENOENT) {
            *err = "cannot remove " + path + ": " + errno_str();
            return false;
        }
        return true;
    }
    make_dirs(path_dirname(path), 0755);
    if (!write_file_atomic(path, content, 0644)) {
        *err = "cannot write " + path + ": " + errno_str();
        return false;
    }
    return true;
}

bool set_autostart(bool on, std::string* err) { return write_or_remove(autostart_path(), on, desktop_entry(true), err); }

bool set_launcher(bool on, std::string* err)
{
    return write_or_remove(data_home() + "/applications/" + APP_DESKTOP_ID, on, desktop_entry(false), err);
}
