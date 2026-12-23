#!/usr/bin/env python3
"""End-to-end tests for bup_ui, the tray daemon.

Runs bup_ui against a private D-Bus session bus and an X server (Xvfb unless
DISPLAY is already headless-safe to use), with a fake StatusNotifierWatcher
standing in for the desktop's tray host. Drives the tray menu over D-Bus the
same way GNOME's AppIndicator extension or KDE's system tray do, and checks
the effects on a real bups silo.

usage: ui_test.py --ui build/bup_ui --bup build/bup --silo build/bups [-v]
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

try:
    import gi
    gi.require_version("Gio", "2.0")
    from gi.repository import Gio, GLib
except (ImportError, ValueError) as e:  # pragma: no cover
    print("skipping bup_ui tests: python3-gi not available (%s)" % e)
    sys.exit(0)

import integration_test as it

UI = None

WATCHER_XML = """
<node>
 <interface name='org.kde.StatusNotifierWatcher'>
  <method name='RegisterStatusNotifierItem'><arg name='service' type='s' direction='in'/></method>
  <method name='RegisterStatusNotifierHost'><arg name='service' type='s' direction='in'/></method>
  <property name='RegisteredStatusNotifierItems' type='as' access='read'/>
  <property name='IsStatusNotifierHostRegistered' type='b' access='read'/>
  <property name='ProtocolVersion' type='i' access='read'/>
  <signal name='StatusNotifierItemRegistered'><arg type='s'/></signal>
 </interface>
</node>
"""


class Environment:
    """A private session bus + X display shared by all tests."""

    def __init__(self, base):
        self.procs = []
        self.bus_address = self._start_bus(base)
        self.display = self._start_x()

    def _start_bus(self, base):
        conf = os.path.join(base, "bus.conf")
        with open(conf, "w") as f:
            f.write("""<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig><type>session</type><listen>unix:dir=%s</listen>
<policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/>
<allow own="*"/></policy></busconfig>""" % base)
        p = subprocess.Popen(["dbus-daemon", "--config-file=" + conf, "--nofork", "--print-address=1"],
                             stdout=subprocess.PIPE, text=True)
        self.procs.append(p)
        address = p.stdout.readline().strip()
        p.stdout.close()
        return address

    def _start_x(self):
        r, w = os.pipe()
        p = subprocess.Popen(["Xvfb", "-displayfd", str(w), "-screen", "0", "1280x900x24", "-nolisten", "tcp"],
                             pass_fds=(w,), stderr=subprocess.DEVNULL)
        os.close(w)
        self.procs.append(p)
        with os.fdopen(r) as f:
            num = f.readline().strip()
        if not num:
            raise RuntimeError("Xvfb did not start")
        return ":" + num

    def close(self):
        for p in reversed(self.procs):
            p.terminate()
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()


ENV = None


class FakeWatcher:
    """Plays the desktop's tray host: accepts registrations, reads the item."""

    def __init__(self, conn):
        self.conn = conn
        self.items = []
        info = Gio.DBusNodeInfo.new_for_xml(WATCHER_XML)
        self.reg = conn.register_object("/StatusNotifierWatcher", info.interfaces[0], self._call, self._prop, None)
        self.owner = Gio.bus_own_name_on_connection(conn, "org.kde.StatusNotifierWatcher",
                                                    Gio.BusNameOwnerFlags.NONE, None, None)

    def _call(self, conn, sender, path, iface, method, params, inv):
        if method == "RegisterStatusNotifierItem":
            service = params.unpack()[0]
            self.items.append((sender, service))
        inv.return_value(None)

    def _prop(self, conn, sender, path, iface, prop):
        if prop == "RegisteredStatusNotifierItems":
            return GLib.Variant("as", [s for _, s in self.items])
        if prop == "IsStatusNotifierHostRegistered":
            return GLib.Variant("b", True)
        return GLib.Variant("i", 0)

    def close(self):
        Gio.bus_unown_name(self.owner)
        self.conn.unregister_object(self.reg)


def pump(seconds=0.0):
    ctx = GLib.MainContext.default()
    end = time.time() + seconds
    while True:
        while ctx.iteration(False):
            pass
        if time.time() >= end:
            return
        time.sleep(0.02)


def wait_for(cond, timeout=20, what="condition"):
    end = time.time() + timeout
    while time.time() < end:
        pump()
        v = cond()
        if v:
            return v
        time.sleep(0.05)
    raise AssertionError("timed out waiting for " + what)


class UiTestCase(it.BupTestCase):
    def setUp(self):
        super().setUp()
        self.conn = Gio.DBusConnection.new_for_address_sync(
            ENV.bus_address,
            Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
            None, None)
        self.watcher = FakeWatcher(self.conn)
        self.ui = None
        pump(0.1)

    def tearDown(self):
        if self.ui and self.ui.poll() is None:
            self.ui.terminate()
            try:
                self.ui.wait(10)
            except subprocess.TimeoutExpired:
                self.ui.kill()
                self.ui.wait()
        if self._outcome_failed() and getattr(self, "client", None):
            try:
                with open(os.path.join(self.client.home, ".bup", "debug_bup_ui.log")) as f:
                    sys.stderr.write("\n--- bup_ui debug log ---\n" + f.read())
            except OSError:
                pass
        self.watcher.close()
        self.conn.close_sync(None)
        super().tearDown()

    # -- setup ---------------------------------------------------------------------

    def make_client(self, schedule):
        silo = self.new_silo()
        client = it.Client(self.base)
        client.add_silo(silo)
        it.write(os.path.join(self.data, "notes.txt"), "remember the milk\n")
        it.write(os.path.join(self.data, "sub", "photo.jpg"), b"\xff\xd8" + os.urandom(5000))
        client.bup("include", "*", cwd=self.data)
        cfg_path = os.path.join(client.home, ".bup", "config.json")
        with open(cfg_path) as f:
            cfg = json.load(f)
        cfg["schedule"] = schedule
        with open(cfg_path, "w") as f:
            json.dump(cfg, f, indent=2)
        self.client = client
        return silo, client

    def ui_env(self, client, tick_ms=200):
        env = dict(client.env)
        env.update(DBUS_SESSION_BUS_ADDRESS=ENV.bus_address, DISPLAY=ENV.display, GDK_BACKEND="x11",
                   NO_AT_BRIDGE="1", BUP_UI_TICK_MS=str(tick_ms), XDG_CONFIG_HOME=os.path.join(client.home, ".config"),
                   XDG_DATA_HOME=os.path.join(client.home, ".local", "share"))
        env.pop("WAYLAND_DISPLAY", None)
        return env

    def start_ui(self, client, *args, tick_ms=200):
        with open(os.path.join(self.base, "bup_ui.out"), "a") as out:
            self.ui = subprocess.Popen([UI, "--verbose", "--background"] + list(args),
                                       env=self.ui_env(client, tick_ms), stdout=out, stderr=subprocess.STDOUT)
        wait_for(lambda: self.watcher.items, what="tray icon registration")
        self.item_bus = self.watcher.items[-1][1]
        return self.ui

    # -- D-Bus access, as a tray host does it -------------------------------------------

    def call(self, path, iface, method, args=None, sig=None):
        v = self.conn.call_sync(self.item_bus, path, iface, method, args, None, Gio.DBusCallFlags.NONE, 5000, None)
        return v.unpack() if v else None

    def sni_prop(self, name):
        return self.call("/StatusNotifierItem", "org.freedesktop.DBus.Properties", "Get",
                         GLib.Variant("(ss)", ("org.kde.StatusNotifierItem", name)))[0]

    def menu(self):
        self.call("/MenuBar", "com.canonical.dbusmenu", "AboutToShow", GLib.Variant("(i)", (0,)))
        rev, (root, props, children) = self.call("/MenuBar", "com.canonical.dbusmenu", "GetLayout",
                                                 GLib.Variant("(iias)", (0, -1, [])))
        items = []
        for c in children:
            cid, cprops, _ = c
            items.append((cid, cprops.get("label", "----" if cprops.get("type") == "separator" else ""),
                          cprops.get("enabled", True)))
        return items

    def labels(self):
        return [label for _, label, _ in self.menu()]

    def click(self, label):
        for cid, l, enabled in self.menu():
            if l == label:
                self.assertTrue(enabled, "menu item '%s' is disabled" % label)
                self.call("/MenuBar", "com.canonical.dbusmenu", "Event",
                          GLib.Variant("(isvu)", (cid, "clicked", GLib.Variant("s", ""), 0)))
                return
        self.fail("no menu item '%s' in %s" % (label, self.labels()))

    def debug_log(self):
        try:
            with open(os.path.join(self.client.home, ".bup", "debug_bup_ui.log")) as f:
                return f.read()
        except OSError:
            return ""

    def backed_up(self, silo, name):
        return os.path.exists(silo.path("JOHN", self.data, name))


class TestTray(UiTestCase):
    def test_item_properties_and_menu(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.assertTrue(self.item_bus.startswith("org.kde.StatusNotifierItem-"))
        self.assertEqual(self.sni_prop("Menu"), "/MenuBar")
        self.assertFalse(self.sni_prop("ItemIsMenu"))
        self.assertEqual(self.sni_prop("Category"), "ApplicationStatus")
        pixmaps = self.sni_prop("IconPixmap")
        sizes = sorted(w for w, h, data in pixmaps)
        self.assertIn(22, sizes)
        for w, h, data in pixmaps:
            self.assertEqual(len(data), w * h * 4)
        labels = self.labels()
        self.assertEqual(labels[0], "Silo home: Not backed up yet")
        self.assertIn("1 directory tree selected for backup", labels)
        self.assertIn("Automatic backups are turned off", labels)
        for action in ["Open", "Silos...", "Backup schedule...", "Backup now", "Quit"]:
            self.assertIn(action, labels)
        # Status lines are informational: not clickable.
        status = [e for _, l, e in self.menu() if l.startswith("Silo ")]
        self.assertEqual(status, [False])
        self.assertFalse(self.backed_up(silo, "notes.txt"))  # schedule is off

    def test_backup_now_from_menu(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        icon_before = self.sni_prop("IconPixmap")
        self.click("Backup now")
        wait_for(lambda: self.backed_up(silo, "notes.txt") and self.backed_up(silo, "sub/photo.jpg"),
                 what="files on the silo")
        wait_for(lambda: self.labels()[0].startswith("Silo home: Last successful backup"), what="menu status")
        self.assertIn("Backup now", self.labels())
        self.assertNotEqual(self.sni_prop("IconPixmap"), icon_before)  # warning -> ok
        p = client.bup("status", cwd=self.data, check=False)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("manual backup of", self.debug_log())

    def test_scheduled_backup_runs_and_repeats(self):
        silo, client = self.make_client({"enabled": True, "interval_hours": 2.0 / 3600, "idle_minutes": 0})
        self.start_ui(client)
        wait_for(lambda: self.backed_up(silo, "notes.txt"), what="first scheduled backup")
        it.write(os.path.join(self.data, "later.txt"), "added after the first backup\n")
        wait_for(lambda: self.backed_up(silo, "later.txt"), timeout=30, what="second scheduled backup")
        self.assertIn("starting scheduled backup", self.debug_log())

    def test_failed_backup_shown_and_retried_later(self):
        silo, client = self.make_client({"enabled": True, "interval_hours": 2.0 / 3600, "idle_minutes": 0,
                                         "retry_minutes": 60})
        silo.stop()
        self.start_ui(client)
        wait_for(lambda: self.labels()[0].startswith("Silo home: Last backup failed"), what="failure in menu")
        self.assertEqual(self.sni_prop("Status"), "NeedsAttention")
        pump(1.5)
        # Retried after retry_minutes, not on every tick.
        self.assertEqual(self.debug_log().count("starting scheduled backup"), 1)

    def test_quit_from_menu(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.click("Quit")
        self.assertEqual(self.ui.wait(10), 0)

    def test_activate_opens_window_and_single_instance(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.call("/StatusNotifierItem", "org.kde.StatusNotifierItem", "ProvideXdgActivationToken",
                  GLib.Variant("(s)", ("test-token",)))
        self.call("/StatusNotifierItem", "org.kde.StatusNotifierItem", "Activate", GLib.Variant("(ii)", (0, 0)))
        wait_for(lambda: "panel opened" in self.debug_log(), what="panel")
        # A second start hands over to the running instance and exits.
        env = self.ui_env(client)
        p = subprocess.run([UI, "--verbose"], env=env, capture_output=True, text=True, timeout=20)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        wait_for(lambda: self.debug_log().count("panel opened") >= 2, what="panel from second instance")
        self.assertIsNone(self.ui.poll())
        self.assertEqual(len(self.watcher.items), 1)

    def test_config_changes_picked_up(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        other = os.path.join(self.base, "other")
        it.write(os.path.join(other, "x.txt"), "x")
        client.bup("include", "*", cwd=other)
        wait_for(lambda: "2 directory trees selected for backup" in self.labels(), what="second tree in menu")
        client.bup("silo", "remove", "home")
        wait_for(lambda: self.labels()[0] == "No silos configured", what="silo removal in menu")
        disabled = [l for _, l, e in self.menu() if l == "Backup now" and not e]
        self.assertEqual(disabled, ["Backup now"])

    def test_install_and_uninstall(self):
        client = it.Client(self.base)
        env = self.ui_env(client)
        p = subprocess.run([UI, "--install"], env=env, capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        autostart = os.path.join(client.home, ".config", "autostart", "io.github.juj.bup.desktop")
        launcher = os.path.join(client.home, ".local", "share", "applications", "io.github.juj.bup.desktop")
        with open(autostart) as f:
            text = f.read()
        self.assertIn("--background", text)
        self.assertIn(os.path.realpath(UI), text)
        self.assertTrue(os.path.exists(launcher))
        # The desktop has a tray host, so it needs no GNOME extension.
        self.assertFalse(os.path.exists(os.path.join(client.home, ".local", "share", "gnome-shell")))
        subprocess.run([UI, "--uninstall"], env=env, check=True, capture_output=True)
        self.assertFalse(os.path.exists(autostart))
        self.assertFalse(os.path.exists(launcher))

    def has_owner(self, name):
        return self.conn.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                   "NameHasOwner", GLib.Variant("(s)", (name,)), None, Gio.DBusCallFlags.NONE,
                                   5000, None).unpack()[0]

    def test_missing_tray_host_noticed(self):
        silo, client = self.make_client({"enabled": False})
        missing = "nothing on this desktop shows tray icons"
        self.start_ui(client)
        wait_for(lambda: self.has_owner("io.github.juj.bup.Tray"), what="name for the GNOME extension")
        pump(0.3)
        self.assertNotIn(missing, self.debug_log())
        self.watcher.close()
        wait_for(lambda: missing in self.debug_log(), what="missing tray host noticed")
        self.watcher = FakeWatcher(self.conn)
        wait_for(lambda: self.watcher.items, what="tray icon registration")
        # The GNOME extension counts as a tray host as well.
        name = Gio.bus_own_name_on_connection(self.conn, "io.github.juj.bup.TrayHost", Gio.BusNameOwnerFlags.NONE,
                                              None, None)
        wait_for(lambda: "GNOME extension is running" in self.debug_log(), what="GNOME extension noticed")
        self.watcher.close()
        wait_for(lambda: "StatusNotifierWatcher went away" in self.debug_log().split("extension is running")[1],
                 what="watcher gone")
        pump(0.3)
        self.assertEqual(self.debug_log().count(missing), 1)
        Gio.bus_unown_name(name)
        self.watcher = FakeWatcher(self.conn)

    def test_install_on_unsupported_gnome(self):
        """A GNOME Shell version that the extension was not made for gets a hint instead."""
        self.watcher.close()
        info = Gio.DBusNodeInfo.new_for_xml("<node><interface name='org.gnome.Shell'>"
                                            "<property name='ShellVersion' type='s' access='read'/></interface></node>")
        reg = self.conn.register_object("/org/gnome/Shell", info.interfaces[0], None,
                                        lambda *args: GLib.Variant("s", "99.1"), None)
        name = Gio.bus_own_name_on_connection(self.conn, "org.gnome.Shell", Gio.BusNameOwnerFlags.NONE, None, None)
        wait_for(lambda: self.has_owner("org.gnome.Shell"), what="fake GNOME Shell")
        client = it.Client(self.base)
        p = subprocess.Popen([UI, "--install"], env=self.ui_env(client), stdout=subprocess.PIPE, text=True)
        wait_for(lambda: p.poll() is not None, what="bup_ui --install")
        out = p.communicate()[0]
        self.assertEqual(p.returncode, 0)
        self.assertIn("AppIndicator", out)
        self.assertFalse(os.path.exists(os.path.join(client.home, ".local", "share", "gnome-shell")))
        Gio.bus_unown_name(name)
        self.conn.unregister_object(reg)
        self.watcher = FakeWatcher(self.conn)


def main():
    global UI, ENV
    ap = argparse.ArgumentParser()
    ap.add_argument("--ui", required=True)
    ap.add_argument("--bup", required=True)
    ap.add_argument("--silo", required=True)
    args, rest = ap.parse_known_args()
    UI = os.path.abspath(args.ui)
    it.BUP = os.path.abspath(args.bup)
    it.SILO = os.path.abspath(args.silo)
    for tool in ("dbus-daemon", "Xvfb"):
        if not shutil.which(tool):
            print("skipping bup_ui tests: %s not installed" % tool)
            return 0
    base = tempfile.mkdtemp(prefix="bup_ui_env_")
    ENV = Environment(base)
    try:
        prog = unittest.main(argv=[sys.argv[0]] + rest, exit=False)
        return 0 if prog.result.wasSuccessful() else 1
    finally:
        ENV.close()
        shutil.rmtree(base, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
