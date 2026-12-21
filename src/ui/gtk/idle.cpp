#include "ui/idle.h"

#include <gio/gio.h>

static GVariant* call(GDBusConnection* bus, const char* dest, const char* path, const char* iface, const char* method)
{
    return g_dbus_connection_call_sync(bus, dest, path, iface, method, nullptr, nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                       500, nullptr, nullptr);
}

int64_t session_idle_seconds(std::string* source)
{
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus) return -1;
    int64_t result = -1;
    GVariant* v = call(bus, "org.gnome.Mutter.IdleMonitor", "/org/gnome/Mutter/IdleMonitor/Core",
                       "org.gnome.Mutter.IdleMonitor", "GetIdletime");
    if (v) {
        guint64 ms = 0;
        g_variant_get(v, "(t)", &ms);
        g_variant_unref(v);
        result = (int64_t)(ms / 1000);
        if (source) *source = "GNOME";
    } else {
        v = call(bus, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver",
                 "GetSessionIdleTime");
        if (v) {
            guint32 s = 0;
            g_variant_get(v, "(u)", &s);
            g_variant_unref(v);
            result = s;
            if (source) *source = "screensaver";
        } else if (source) {
            *source = "";
        }
    }
    g_object_unref(bus);
    return result;
}
