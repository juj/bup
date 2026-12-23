#include "ui/tray.h"
#include "common/log.h"

#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <cairo.h>
#include <gio/gio.h>

static const char* SNI_PATH = "/StatusNotifierItem";
static const char* MENU_PATH = "/MenuBar";

// Used with bup's own GNOME Shell extension (gnome-extension/extension.js):
// it finds the icon by the first name and owns the second one while enabled.
static const char* ITEM_NAME = "io.github.juj.bup.Tray";
static const char* EXTENSION_NAME = "io.github.juj.bup.TrayHost";

static const char* SNI_XML =
    "<node>"
    " <interface name='org.kde.StatusNotifierItem'>"
    "  <property name='Category' type='s' access='read'/>"
    "  <property name='Id' type='s' access='read'/>"
    "  <property name='Title' type='s' access='read'/>"
    "  <property name='Status' type='s' access='read'/>"
    "  <property name='WindowId' type='i' access='read'/>"
    "  <property name='IconName' type='s' access='read'/>"
    "  <property name='IconPixmap' type='a(iiay)' access='read'/>"
    "  <property name='OverlayIconName' type='s' access='read'/>"
    "  <property name='OverlayIconPixmap' type='a(iiay)' access='read'/>"
    "  <property name='AttentionIconName' type='s' access='read'/>"
    "  <property name='AttentionIconPixmap' type='a(iiay)' access='read'/>"
    "  <property name='AttentionMovieName' type='s' access='read'/>"
    "  <property name='IconThemePath' type='s' access='read'/>"
    "  <property name='ToolTip' type='(sa(iiay)ss)' access='read'/>"
    "  <property name='ItemIsMenu' type='b' access='read'/>"
    "  <property name='Menu' type='o' access='read'/>"
    "  <method name='ContextMenu'><arg name='x' type='i' direction='in'/><arg name='y' type='i' direction='in'/></method>"
    "  <method name='Activate'><arg name='x' type='i' direction='in'/><arg name='y' type='i' direction='in'/></method>"
    "  <method name='SecondaryActivate'><arg name='x' type='i' direction='in'/><arg name='y' type='i' direction='in'/></method>"
    "  <method name='Scroll'><arg name='delta' type='i' direction='in'/><arg name='orientation' type='s' direction='in'/></method>"
    "  <method name='ProvideXdgActivationToken'><arg name='token' type='s' direction='in'/></method>"
    "  <signal name='NewTitle'/>"
    "  <signal name='NewIcon'/>"
    "  <signal name='NewAttentionIcon'/>"
    "  <signal name='NewOverlayIcon'/>"
    "  <signal name='NewToolTip'/>"
    "  <signal name='NewStatus'><arg name='status' type='s'/></signal>"
    " </interface>"
    "</node>";

static const char* MENU_XML =
    "<node>"
    " <interface name='com.canonical.dbusmenu'>"
    "  <property name='Version' type='u' access='read'/>"
    "  <property name='TextDirection' type='s' access='read'/>"
    "  <property name='Status' type='s' access='read'/>"
    "  <property name='IconThemePath' type='as' access='read'/>"
    "  <method name='GetLayout'>"
    "   <arg type='i' name='parentId' direction='in'/><arg type='i' name='recursionDepth' direction='in'/>"
    "   <arg type='as' name='propertyNames' direction='in'/>"
    "   <arg type='u' name='revision' direction='out'/><arg type='(ia{sv}av)' name='layout' direction='out'/>"
    "  </method>"
    "  <method name='GetGroupProperties'>"
    "   <arg type='ai' name='ids' direction='in'/><arg type='as' name='propertyNames' direction='in'/>"
    "   <arg type='a(ia{sv})' name='properties' direction='out'/>"
    "  </method>"
    "  <method name='GetProperty'>"
    "   <arg type='i' name='id' direction='in'/><arg type='s' name='name' direction='in'/>"
    "   <arg type='v' name='value' direction='out'/>"
    "  </method>"
    "  <method name='Event'>"
    "   <arg type='i' name='id' direction='in'/><arg type='s' name='eventId' direction='in'/>"
    "   <arg type='v' name='data' direction='in'/><arg type='u' name='timestamp' direction='in'/>"
    "  </method>"
    "  <method name='EventGroup'>"
    "   <arg type='a(isvu)' name='events' direction='in'/><arg type='ai' name='idErrors' direction='out'/>"
    "  </method>"
    "  <method name='AboutToShow'>"
    "   <arg type='i' name='id' direction='in'/><arg type='b' name='needUpdate' direction='out'/>"
    "  </method>"
    "  <method name='AboutToShowGroup'>"
    "   <arg type='ai' name='ids' direction='in'/><arg type='ai' name='updatesNeeded' direction='out'/>"
    "   <arg type='ai' name='idErrors' direction='out'/>"
    "  </method>"
    "  <signal name='ItemsPropertiesUpdated'>"
    "   <arg type='a(ia{sv})' name='updatedProps'/><arg type='a(ias)' name='removedProps'/>"
    "  </signal>"
    "  <signal name='LayoutUpdated'><arg type='u' name='revision'/><arg type='i' name='parent'/></signal>"
    "  <signal name='ItemActivationRequested'><arg type='i' name='id'/><arg type='u' name='timestamp'/></signal>"
    " </interface>"
    "</node>";

struct Tray {
    std::string id, title;
    TrayCallbacks cb;
    std::string bus_name;
    guint owner_id = 0, item_owner_id = 0;
    guint watch_id = 0, extension_watch_id = 0;
    // Whether the StatusNotifierWatcher and the GNOME extension are running; -1: not known yet.
    int watcher_present = -1, extension_present = -1;
    GDBusConnection* conn = nullptr;
    GDBusNodeInfo* sni_info = nullptr;
    GDBusNodeInfo* menu_info = nullptr;
    guint sni_reg = 0, menu_reg = 0;
    bool registered = false;

    std::vector<TrayMenuItem> items;
    guint32 revision = 1;
    TrayIconState icon = TRAY_ICON_NEUTRAL;
    std::string tip_title, tip_text;
};

// ---- icon drawing ----------------------------------------------------------------

static void state_color(TrayIconState s, double* r, double* g, double* b)
{
    switch (s) {
    case TRAY_ICON_OK: *r = 0.18, *g = 0.56, *b = 0.24; break;
    case TRAY_ICON_BUSY: *r = 0.13, *g = 0.45, *b = 0.85; break;
    case TRAY_ICON_WARN: *r = 0.93, *g = 0.52, *b = 0.05; break;
    case TRAY_ICON_ERROR: *r = 0.80, *g = 0.17, *b = 0.17; break;
    default: *r = 0.50, *g = 0.50, *b = 0.52; break;
    }
}

// A filled disk in the state colour with a white glyph: a check mark when
// up to date, "!" on errors/overdue, an upward arrow otherwise.
static cairo_surface_t* draw_icon(TrayIconState s, int size)
{
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
    cairo_t* cr = cairo_create(surf);
    double r, g, b;
    state_color(s, &r, &g, &b);
    double c = size / 2.0, rad = size / 2.0 - size / 16.0;
    cairo_arc(cr, c, c, rad, 0, 2 * M_PI);
    cairo_set_source_rgb(cr, r, g, b);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.9);
    cairo_set_line_width(cr, size / 22.0 > 1 ? size / 22.0 : 1);
    cairo_stroke(cr);

    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    double u = size / 16.0;
    cairo_set_line_width(cr, 1.9 * u);
    if (s == TRAY_ICON_OK) {
        cairo_move_to(cr, 4.6 * u, 8.4 * u);
        cairo_line_to(cr, 7.0 * u, 10.8 * u);
        cairo_line_to(cr, 11.4 * u, 5.6 * u);
        cairo_stroke(cr);
    } else if (s == TRAY_ICON_ERROR || s == TRAY_ICON_WARN) {
        cairo_move_to(cr, c, 4.2 * u);
        cairo_line_to(cr, c, 9.0 * u);
        cairo_stroke(cr);
        cairo_arc(cr, c, 11.7 * u, 1.15 * u, 0, 2 * M_PI);
        cairo_fill(cr);
    } else {
        cairo_move_to(cr, c, 11.8 * u);
        cairo_line_to(cr, c, 4.6 * u);
        cairo_stroke(cr);
        cairo_move_to(cr, 5.2 * u, 7.6 * u);
        cairo_line_to(cr, c, 4.4 * u);
        cairo_line_to(cr, 10.8 * u, 7.6 * u);
        cairo_stroke(cr);
    }
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    return surf;
}

// SNI pixmaps: ARGB32, network byte order, not premultiplied.
static GVariant* icon_pixmaps(TrayIconState s)
{
    GVariantBuilder arr;
    g_variant_builder_init(&arr, G_VARIANT_TYPE("a(iiay)"));
    for (int size : {16, 22, 24, 32, 48, 64}) {
        cairo_surface_t* surf = draw_icon(s, size);
        const unsigned char* data = cairo_image_surface_get_data(surf);
        int stride = cairo_image_surface_get_stride(surf);
        std::string bytes;
        bytes.reserve((size_t)size * size * 4);
        for (int y = 0; y < size; y++) {
            const uint32_t* row = (const uint32_t*)(data + y * stride);
            for (int x = 0; x < size; x++) {
                uint32_t p = row[x];
                unsigned a = p >> 24, rr = (p >> 16) & 255, gg = (p >> 8) & 255, bb = p & 255;
                if (a > 0 && a < 255) {
                    rr = rr * 255 / a;
                    gg = gg * 255 / a;
                    bb = bb * 255 / a;
                }
                bytes.push_back((char)a);
                bytes.push_back((char)rr);
                bytes.push_back((char)gg);
                bytes.push_back((char)bb);
            }
        }
        cairo_surface_destroy(surf);
        GVariant* ay = g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, bytes.data(), bytes.size(), 1);
        g_variant_builder_add(&arr, "(ii@ay)", size, size, ay);
    }
    return g_variant_builder_end(&arr);
}

bool tray_save_icon_png(TrayIconState state, int size, const char* path)
{
    cairo_surface_t* surf = draw_icon(state, size);
    bool ok = cairo_surface_write_to_png(surf, path) == CAIRO_STATUS_SUCCESS;
    cairo_surface_destroy(surf);
    return ok;
}

// ---- StatusNotifierItem ---------------------------------------------------------

static GVariant* empty_pixmaps() { return g_variant_new_array(G_VARIANT_TYPE("(iiay)"), nullptr, 0); }

static GVariant* sni_get_property(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* prop,
                                  GError**, gpointer data)
{
    Tray* t = (Tray*)data;
    std::string p = prop;
    if (p == "Category") return g_variant_new_string("ApplicationStatus");
    if (p == "Id") return g_variant_new_string(t->id.c_str());
    if (p == "Title") return g_variant_new_string(t->title.c_str());
    if (p == "Status") return g_variant_new_string(t->icon == TRAY_ICON_ERROR ? "NeedsAttention" : "Active");
    if (p == "WindowId") return g_variant_new_int32(0);
    if (p == "IconPixmap") return icon_pixmaps(t->icon);
    if (p == "AttentionIconPixmap") return icon_pixmaps(t->icon);
    if (p == "OverlayIconPixmap") return empty_pixmaps();
    if (p == "IconName" || p == "OverlayIconName" || p == "AttentionIconName" || p == "AttentionMovieName" ||
        p == "IconThemePath")
        return g_variant_new_string("");
    if (p == "ItemIsMenu") return g_variant_new_boolean(FALSE);
    if (p == "Menu") return g_variant_new_object_path(MENU_PATH);
    if (p == "ToolTip")
        return g_variant_new("(s@a(iiay)ss)", "", empty_pixmaps(), t->tip_title.c_str(), t->tip_text.c_str());
    return nullptr;
}

static void sni_method_call(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* method,
                            GVariant* params, GDBusMethodInvocation* inv, gpointer data)
{
    Tray* t = (Tray*)data;
    std::string m = method;
    LOGD("tray: %s", method);
    if (m == "Activate" || m == "SecondaryActivate") {
        g_dbus_method_invocation_return_value(inv, nullptr);
        if (t->cb.activate) t->cb.activate();
        return;
    }
    if (m == "ProvideXdgActivationToken") {
        const gchar* token = nullptr;
        g_variant_get(params, "(&s)", &token);
        if (t->cb.activation_token && token) t->cb.activation_token(token);
        g_dbus_method_invocation_return_value(inv, nullptr);
        return;
    }
    // ContextMenu: hosts show our exported menu themselves. Scroll: unused.
    g_dbus_method_invocation_return_value(inv, nullptr);
}

static const GDBusInterfaceVTable sni_vtable = {sni_method_call, sni_get_property, nullptr, {nullptr}};

static void emit_sni(Tray* t, const char* signal, GVariant* params = nullptr)
{
    if (!t->conn) return;
    g_dbus_connection_emit_signal(t->conn, nullptr, SNI_PATH, "org.kde.StatusNotifierItem", signal, params, nullptr);
}

// ---- dbusmenu -------------------------------------------------------------------

static std::string mnemonic_escape(const std::string& s)
{
    std::string out;
    for (char c : s) {
        if (c == '_') out += '_';
        out += c;
    }
    return out;
}

static GVariant* item_props(const TrayMenuItem* it)
{
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    if (!it) {
        g_variant_builder_add(&b, "{sv}", "children-display", g_variant_new_string("submenu"));
    } else if (it->separator) {
        g_variant_builder_add(&b, "{sv}", "type", g_variant_new_string("separator"));
    } else {
        g_variant_builder_add(&b, "{sv}", "label", g_variant_new_string(mnemonic_escape(it->label).c_str()));
        g_variant_builder_add(&b, "{sv}", "enabled", g_variant_new_boolean(it->enabled));
    }
    g_variant_builder_add(&b, "{sv}", "visible", g_variant_new_boolean(TRUE));
    return g_variant_builder_end(&b);
}

static const TrayMenuItem* find_item(Tray* t, int id)
{
    for (const TrayMenuItem& it : t->items)
        if (it.id == id) return &it;
    return nullptr;
}

static GVariant* layout_node(Tray* t, int id, int depth)
{
    const TrayMenuItem* it = id == 0 ? nullptr : find_item(t, id);
    GVariantBuilder children;
    g_variant_builder_init(&children, G_VARIANT_TYPE("av"));
    if (id == 0 && depth != 0)
        for (const TrayMenuItem& c : t->items)
            g_variant_builder_add(&children, "v", layout_node(t, c.id, depth - 1));
    return g_variant_new("(i@a{sv}av)", id, item_props(it), &children);
}

static void handle_event(Tray* t, int id, const char* event)
{
    if (strcmp(event, "clicked") != 0) return;
    const TrayMenuItem* it = find_item(t, id);
    if (!it || it->separator || !it->enabled) return;
    LOGI("tray menu: '%s' clicked", it->label.c_str());
    // Run after the D-Bus reply so a slow handler never stalls the shell.
    struct Ev {
        Tray* t;
        int id;
    };
    Ev* ev = new Ev{t, id};
    g_idle_add(
        [](gpointer p) -> gboolean {
            Ev* e = (Ev*)p;
            if (e->t->cb.menu_clicked) e->t->cb.menu_clicked(e->id);
            delete e;
            return G_SOURCE_REMOVE;
        },
        ev);
}

static void menu_method_call(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* method,
                             GVariant* params, GDBusMethodInvocation* inv, gpointer data)
{
    Tray* t = (Tray*)data;
    std::string m = method;
    if (m == "GetLayout") {
        gint32 parent, depth;
        g_variant_get(params, "(ii@as)", &parent, &depth, nullptr);
        if (parent != 0 && !find_item(t, parent)) {
            g_dbus_method_invocation_return_dbus_error(inv, "com.canonical.dbusmenu.Error", "unknown item");
            return;
        }
        g_dbus_method_invocation_return_value(inv, g_variant_new("(u@(ia{sv}av))", t->revision,
                                                                 layout_node(t, parent, depth)));
    } else if (m == "GetGroupProperties") {
        GVariantIter* ids;
        g_variant_get(params, "(ai@as)", &ids, nullptr);
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a(ia{sv})"));
        gint32 id;
        while (g_variant_iter_next(ids, "i", &id)) {
            const TrayMenuItem* it = find_item(t, id);
            if (id == 0 || it) g_variant_builder_add(&b, "(i@a{sv})", id, item_props(it));
        }
        g_variant_iter_free(ids);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(@a(ia{sv}))", g_variant_builder_end(&b)));
    } else if (m == "GetProperty") {
        gint32 id;
        const gchar* name;
        g_variant_get(params, "(i&s)", &id, &name);
        GVariant* props = item_props(id == 0 ? nullptr : find_item(t, id));
        GVariant* v = g_variant_lookup_value(props, name, nullptr);
        g_variant_unref(g_variant_ref_sink(props));
        if (!v) {
            g_dbus_method_invocation_return_dbus_error(inv, "com.canonical.dbusmenu.Error", "unknown property");
            return;
        }
        g_dbus_method_invocation_return_value(inv, g_variant_new("(v)", v));
        g_variant_unref(v);
    } else if (m == "Event") {
        gint32 id;
        const gchar* ev;
        g_variant_get(params, "(i&svu)", &id, &ev, nullptr, nullptr);
        handle_event(t, id, ev);
        g_dbus_method_invocation_return_value(inv, nullptr);
    } else if (m == "EventGroup") {
        GVariantIter* it;
        g_variant_get(params, "(a(isvu))", &it);
        gint32 id;
        const gchar* ev;
        GVariant* d;
        guint32 ts;
        while (g_variant_iter_next(it, "(i&svu)", &id, &ev, &d, &ts)) {
            handle_event(t, id, ev);
            g_variant_unref(d);
        }
        g_variant_iter_free(it);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(@ai)", g_variant_new_array(G_VARIANT_TYPE_INT32,
                                                                                               nullptr, 0)));
    } else if (m == "AboutToShow" || m == "AboutToShowGroup") {
        guint32 before = t->revision;
        if (t->cb.menu_about_to_show) t->cb.menu_about_to_show();
        bool changed = t->revision != before;
        if (m == "AboutToShow") {
            g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", changed));
        } else {
            GVariantBuilder upd;
            g_variant_builder_init(&upd, G_VARIANT_TYPE("ai"));
            if (changed) g_variant_builder_add(&upd, "i", 0);
            g_dbus_method_invocation_return_value(
                inv, g_variant_new("(@ai@ai)", g_variant_builder_end(&upd),
                                   g_variant_new_array(G_VARIANT_TYPE_INT32, nullptr, 0)));
        }
    } else {
        g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", method);
    }
}

static GVariant* menu_get_property(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* prop,
                                   GError**, gpointer)
{
    std::string p = prop;
    if (p == "Version") return g_variant_new_uint32(3);
    if (p == "TextDirection") return g_variant_new_string("ltr");
    if (p == "Status") return g_variant_new_string("normal");
    if (p == "IconThemePath") return g_variant_new_strv(nullptr, 0);
    return nullptr;
}

static const GDBusInterfaceVTable menu_vtable = {menu_method_call, menu_get_property, nullptr, {nullptr}};

// ---- registration -----------------------------------------------------------------

static void register_with_watcher(Tray* t)
{
    g_dbus_connection_call(
        t->conn, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
        "RegisterStatusNotifierItem", g_variant_new("(s)", t->bus_name.c_str()), nullptr, G_DBUS_CALL_FLAGS_NONE, 5000,
        nullptr,
        [](GObject* src, GAsyncResult* res, gpointer data) {
            Tray* t = (Tray*)data;
            GError* err = nullptr;
            GVariant* v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
            if (v) {
                g_variant_unref(v);
                t->registered = true;
                LOGI("tray: registered %s with the StatusNotifierWatcher", t->bus_name.c_str());
            } else {
                LOGW("tray: registration failed: %s", err ? err->message : "?");
                g_clear_error(&err);
            }
        },
        t);
}

static void set_present(Tray* t, int* present, bool value)
{
    if (*present == (int)value) return;
    *present = value;
    if (t->cb.host_changed) t->cb.host_changed();
}

static void watcher_appeared(GDBusConnection*, const gchar*, const gchar*, gpointer data)
{
    Tray* t = (Tray*)data;
    register_with_watcher(t);
    set_present(t, &t->watcher_present, true);
}

static void watcher_vanished(GDBusConnection*, const gchar*, gpointer data)
{
    Tray* t = (Tray*)data;
    if (t->registered) LOGW("tray: StatusNotifierWatcher went away; waiting for it to return");
    t->registered = false;
    set_present(t, &t->watcher_present, false);
}

static void extension_appeared(GDBusConnection*, const gchar*, const gchar*, gpointer data)
{
    Tray* t = (Tray*)data;
    LOGI("tray: bup's GNOME extension is running");
    set_present(t, &t->extension_present, true);
}

static void extension_vanished(GDBusConnection*, const gchar*, gpointer data)
{
    Tray* t = (Tray*)data;
    set_present(t, &t->extension_present, false);
}

static void on_bus_acquired(GDBusConnection* conn, const gchar*, gpointer data)
{
    Tray* t = (Tray*)data;
    t->conn = conn;
    GError* err = nullptr;
    t->sni_reg = g_dbus_connection_register_object(conn, SNI_PATH, t->sni_info->interfaces[0], &sni_vtable, t,
                                                   nullptr, &err);
    if (!t->sni_reg) {
        LOGE("tray: cannot export %s: %s", SNI_PATH, err->message);
        g_clear_error(&err);
    }
    t->menu_reg = g_dbus_connection_register_object(conn, MENU_PATH, t->menu_info->interfaces[0], &menu_vtable, t,
                                                    nullptr, &err);
    if (!t->menu_reg) {
        LOGE("tray: cannot export %s: %s", MENU_PATH, err->message);
        g_clear_error(&err);
    }
}

static void on_name_acquired(GDBusConnection* conn, const gchar* name, gpointer data)
{
    Tray* t = (Tray*)data;
    LOGI("tray: owns bus name %s", name);
    t->watch_id = g_bus_watch_name_on_connection(conn, "org.kde.StatusNotifierWatcher", G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                 watcher_appeared, watcher_vanished, t, nullptr);
    // The icon and the menu are exported by now, so the extension can read them right away.
    t->item_owner_id = g_bus_own_name_on_connection(conn, ITEM_NAME, G_BUS_NAME_OWNER_FLAGS_NONE, nullptr, nullptr,
                                                    nullptr, nullptr);
    t->extension_watch_id = g_bus_watch_name_on_connection(conn, EXTENSION_NAME, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                           extension_appeared, extension_vanished, t, nullptr);
}

static void on_name_lost(GDBusConnection*, const gchar* name, gpointer)
{
    LOGE("tray: could not own bus name %s (no session bus?)", name);
}

Tray* tray_create(const char* id, const char* title, const TrayCallbacks& cb)
{
    Tray* t = new Tray();
    t->id = id;
    t->title = title;
    t->tip_title = title;
    t->cb = cb;
    t->sni_info = g_dbus_node_info_new_for_xml(SNI_XML, nullptr);
    t->menu_info = g_dbus_node_info_new_for_xml(MENU_XML, nullptr);
    t->bus_name = "org.kde.StatusNotifierItem-" + std::to_string(getpid()) + "-1";
    t->owner_id = g_bus_own_name(G_BUS_TYPE_SESSION, t->bus_name.c_str(), G_BUS_NAME_OWNER_FLAGS_NONE, on_bus_acquired,
                                 on_name_acquired, on_name_lost, t, nullptr);
    return t;
}

void tray_destroy(Tray* t)
{
    if (!t) return;
    if (t->watch_id) g_bus_unwatch_name(t->watch_id);
    if (t->extension_watch_id) g_bus_unwatch_name(t->extension_watch_id);
    if (t->item_owner_id) g_bus_unown_name(t->item_owner_id);
    if (t->conn && t->sni_reg) g_dbus_connection_unregister_object(t->conn, t->sni_reg);
    if (t->conn && t->menu_reg) g_dbus_connection_unregister_object(t->conn, t->menu_reg);
    if (t->owner_id) g_bus_unown_name(t->owner_id);
    if (t->conn) g_dbus_connection_flush_sync(t->conn, nullptr, nullptr);
    g_dbus_node_info_unref(t->sni_info);
    g_dbus_node_info_unref(t->menu_info);
    delete t;
}

static bool same_items(const std::vector<TrayMenuItem>& a, const std::vector<TrayMenuItem>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].id != b[i].id || a[i].label != b[i].label || a[i].enabled != b[i].enabled ||
            a[i].separator != b[i].separator)
            return false;
    return true;
}

void tray_set_menu(Tray* t, const std::vector<TrayMenuItem>& items)
{
    if (same_items(t->items, items)) return;
    t->items = items;
    t->revision++;
    if (t->conn)
        g_dbus_connection_emit_signal(t->conn, nullptr, MENU_PATH, "com.canonical.dbusmenu", "LayoutUpdated",
                                      g_variant_new("(ui)", t->revision, 0), nullptr);
}

void tray_set_icon(Tray* t, TrayIconState state)
{
    if (t->icon == state) return;
    bool status_changed = (t->icon == TRAY_ICON_ERROR) != (state == TRAY_ICON_ERROR);
    t->icon = state;
    emit_sni(t, "NewIcon");
    emit_sni(t, "NewAttentionIcon");
    if (status_changed)
        emit_sni(t, "NewStatus", g_variant_new("(s)", state == TRAY_ICON_ERROR ? "NeedsAttention" : "Active"));
}

void tray_set_tooltip(Tray* t, const std::string& title, const std::string& text)
{
    if (t->tip_title == title && t->tip_text == text) return;
    t->tip_title = title;
    t->tip_text = text;
    emit_sni(t, "NewToolTip");
}

bool tray_is_registered(Tray* t) { return t->registered; }

bool tray_host_missing(Tray* t) { return t->watcher_present == 0 && t->extension_present == 0; }
