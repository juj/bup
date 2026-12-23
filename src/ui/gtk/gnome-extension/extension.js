// Shows bup_ui's tray icon in GNOME Shell's top bar.
//
// GNOME has no system tray of its own: only a shell extension can put an icon
// in the top bar. Ubuntu preinstalls one (AppIndicator), Debian does not. This
// one shows the icon of bup_ui and nothing else. It is built into bup_ui, which
// installs it (see gtk/gnome_shell.cpp), and uses the same D-Bus interfaces as
// other tray hosts (see gtk/tray.cpp): org.kde.StatusNotifierItem for the icon
// and com.canonical.dbusmenu for the menu.
//
// bup_ui owns the bus name ITEM_NAME while it runs. The extension owns
// HOST_NAME while it is enabled, which tells bup_ui that its icon is shown.
// If the desktop has a general tray host (WATCHER_NAME), that one shows the
// icon and this extension shows nothing.

import Atk from 'gi://Atk';
import Clutter from 'gi://Clutter';
import GdkPixbuf from 'gi://GdkPixbuf';
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import GObject from 'gi://GObject';
import St from 'gi://St';

import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as PanelMenu from 'resource:///org/gnome/shell/ui/panelMenu.js';
import * as PopupMenu from 'resource:///org/gnome/shell/ui/popupMenu.js';

const ITEM_NAME = 'io.github.juj.bup.Tray';
const HOST_NAME = 'io.github.juj.bup.TrayHost';
const WATCHER_NAME = 'org.kde.StatusNotifierWatcher';

const ITEM_PATH = '/StatusNotifierItem';
const ITEM_IFACE = 'org.kde.StatusNotifierItem';
const MENU_PATH = '/MenuBar';
const MENU_IFACE = 'com.canonical.dbusmenu';

const ICON_SIZE = 16;  // of .system-status-icon, in logical pixels

const BupIndicator = GObject.registerClass(
class BupIndicator extends PanelMenu.Button {
    _init(busName) {
        super._init(0.5, 'bup backup');
        this.accessible_role = Atk.Role.PUSH_BUTTON;
        this.busName = busName;  // the unique name, so it stays the same process
        this._cancellable = new Gio.Cancellable();
        this._items = [];         // [{id, type, item}] as shown in the menu
        this._pixmaps = [];

        this._icon = new St.Icon({style_class: 'system-status-icon'});
        this._icon.connect('resource-scale-changed', () => this._updateIcon());
        this.add_child(this._icon);

        this._signals = [
            this._subscribe(ITEM_PATH, ITEM_IFACE, 'NewIcon', () => this._loadIcon()),
            this._subscribe(MENU_PATH, MENU_IFACE, 'LayoutUpdated', () => this._loadMenu()),
        ];
        this.menu.connect('open-state-changed', (_menu, open) => {
            // bup_ui refreshes the status lines, and signals LayoutUpdated if they changed.
            if (open)
                this._call(MENU_PATH, MENU_IFACE, 'AboutToShow', new GLib.Variant('(i)', [0]));
        });
        this.connect('destroy', () => {
            this._cancellable.cancel();
            this._signals.forEach(id => Gio.DBus.session.signal_unsubscribe(id));
            this._signals = [];
        });
        this._loadIcon();
        this._loadMenu();
    }

    // ---- D-Bus ----------------------------------------------------------------

    _subscribe(path, iface, signal, handler) {
        return Gio.DBus.session.signal_subscribe(this.busName, iface, signal, path, null,
            Gio.DBusSignalFlags.NONE, handler);
    }

    // Resolves to the reply, or to null if the call failed or the icon is gone.
    _call(path, iface, method, params = null) {
        return new Promise(resolve => {
            Gio.DBus.session.call(this.busName, path, iface, method, params, null,
                Gio.DBusCallFlags.NO_AUTO_START, 5000, this._cancellable, (conn, res) => {
                    try {
                        resolve(conn.call_finish(res));
                    } catch (e) {
                        if (!this._cancellable.is_cancelled())
                            console.warn(`bup: ${method} failed: ${e.message}`);
                        resolve(null);
                    }
                });
        });
    }

    // Lets the window that bup_ui opens next take the focus.
    _sendActivationToken() {
        const context = global.create_app_launch_context(global.get_current_time(), -1);
        const app = Gio.AppInfo.create_from_commandline('bup_ui', 'bup backup',
            Gio.AppInfoCreateFlags.SUPPORTS_STARTUP_NOTIFICATION);
        const token = context.get_startup_notify_id(app, []);
        if (token) {
            this._call(ITEM_PATH, ITEM_IFACE, 'ProvideXdgActivationToken',
                new GLib.Variant('(s)', [token]));
        }
    }

    // ---- icon -------------------------------------------------------------------

    async _loadIcon() {
        const reply = await this._call(ITEM_PATH, 'org.freedesktop.DBus.Properties', 'Get',
            new GLib.Variant('(ss)', [ITEM_IFACE, 'IconPixmap']));
        if (!reply)
            return;
        const pixmaps = reply.get_child_value(0).get_variant();
        this._pixmaps = [];
        for (let i = 0; i < pixmaps.n_children(); i++) {
            const pixmap = pixmaps.get_child_value(i);
            this._pixmaps.push({
                width: pixmap.get_child_value(0).get_int32(),
                height: pixmap.get_child_value(1).get_int32(),
                data: pixmap.get_child_value(2),
            });
        }
        this._pixmaps.sort((a, b) => a.width - b.width);
        this._updateIcon();
    }

    _updateIcon() {
        if (this._pixmaps.length === 0)
            return;
        const scale = St.ThemeContext.get_for_stage(global.stage).scale_factor *
            this._icon.get_resource_scale();
        const {width, height, data} = this._pixmaps.find(p => p.width >= ICON_SIZE * scale) ??
            this._pixmaps.at(-1);
        // ARGB in network byte order to RGBA.
        const pixels = Uint8Array.from(data.get_data_as_bytes().toArray());
        if (pixels.length !== width * height * 4)
            return;
        for (let i = 0; i < pixels.length; i += 4) {
            const alpha = pixels[i];
            pixels.copyWithin(i, i + 1, i + 4);
            pixels[i + 3] = alpha;
        }
        this._icon.gicon = GdkPixbuf.Pixbuf.new_from_bytes(new GLib.Bytes(pixels),
            GdkPixbuf.Colorspace.RGB, true, 8, width, height, width * 4);
    }

    // ---- menu -------------------------------------------------------------------

    async _loadMenu() {
        const reply = await this._call(MENU_PATH, MENU_IFACE, 'GetLayout',
            new GLib.Variant('(iias)', [0, -1, []]));
        if (!reply)
            return;
        const [, [, , children]] = reply.recursiveUnpack();
        const layout = children.map(([id, props]) => ({
            id,
            type: props.type ?? 'standard',
            // "_x" marks a keyboard mnemonic, "__" is an underscore.
            label: (props.label ?? '').replace(/_(.)/g, '$1'),
            enabled: props.enabled ?? true,
        }));

        // An open menu keeps its keyboard focus if only texts changed.
        const same = layout.length === this._items.length &&
            layout.every((l, i) => l.id === this._items[i].id && l.type === this._items[i].type);
        if (!same) {
            this.menu.removeAll();
            this._items = layout.map(({id, type}) => {
                const item = type === 'separator'
                    ? new PopupMenu.PopupSeparatorMenuItem()
                    : new PopupMenu.PopupMenuItem('');
                item.connect('activate', () => this._menuItemClicked(id));
                this.menu.addMenuItem(item);
                return {id, type, item};
            });
        }
        layout.forEach(({type, label, enabled}, i) => {
            if (type === 'separator')
                return;
            this._items[i].item.label.text = label;
            this._items[i].item.setSensitive(enabled);
        });
    }

    _menuItemClicked(id) {
        this._sendActivationToken();
        this._call(MENU_PATH, MENU_IFACE, 'Event',
            new GLib.Variant('(isvu)', [id, 'clicked', new GLib.Variant('s', ''),
                global.get_current_time()]));
    }

    // ---- input ------------------------------------------------------------------

    // Left click: the window. Right click, touch, or Enter/Space: the menu.
    vfunc_event(event) {
        switch (event.type()) {
        case Clutter.EventType.BUTTON_PRESS:
            if (event.get_button() === Clutter.BUTTON_PRIMARY) {
                this.menu.close();
                this._sendActivationToken();
                this._call(ITEM_PATH, ITEM_IFACE, 'Activate', new GLib.Variant('(ii)', [0, 0]));
                return Clutter.EVENT_STOP;
            }
            if (event.get_button() === Clutter.BUTTON_SECONDARY) {
                this.menu.toggle();
                return Clutter.EVENT_STOP;
            }
            break;
        case Clutter.EventType.TOUCH_BEGIN:
            this.menu.toggle();
            return Clutter.EVENT_STOP;
        case Clutter.EventType.KEY_PRESS:
            if ([Clutter.KEY_Return, Clutter.KEY_KP_Enter, Clutter.KEY_space]
                .includes(event.get_key_symbol())) {
                this.menu.toggle();
                return Clutter.EVENT_STOP;
            }
            break;
        }
        return Clutter.EVENT_PROPAGATE;
    }
});

export default class BupExtension extends Extension {
    enable() {
        this._itemOwner = null;
        this._otherHost = false;
        this._hostName = Gio.bus_own_name_on_connection(Gio.DBus.session, HOST_NAME,
            Gio.BusNameOwnerFlags.NONE, null, null);
        this._watches = [
            this._watch(WATCHER_NAME, owner => {
                this._otherHost = owner !== null;
            }),
            this._watch(ITEM_NAME, owner => {
                this._itemOwner = owner;
            }),
        ];
    }

    disable() {
        this._watches.forEach(id => Gio.bus_unwatch_name(id));
        this._watches = [];
        Gio.bus_unown_name(this._hostName);
        this._indicator?.destroy();
        this._indicator = null;
        this._itemOwner = null;
    }

    _watch(name, changed) {
        const update = owner => {
            changed(owner);
            this._update();
        };
        return Gio.bus_watch_name_on_connection(Gio.DBus.session, name,
            Gio.BusNameWatcherFlags.NONE,
            (_conn, _name, owner) => update(owner),
            () => update(null));
    }

    _update() {
        const owner = this._otherHost ? null : this._itemOwner;
        if (owner === (this._indicator?.busName ?? null))
            return;
        this._indicator?.destroy();
        this._indicator = null;
        if (owner) {
            this._indicator = new BupIndicator(owner);
            Main.panel.addToStatusArea(this.uuid, this._indicator);
        }
    }
}
