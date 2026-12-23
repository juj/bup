#!/usr/bin/env python3
"""End-to-end tests for bup's GNOME Shell extension, the tray host on Debian.

Runs a real GNOME Shell, headless and on a private D-Bus bus with its own HOME,
so it does not touch the desktop session it is started from. bup_ui installs the
extension into it; the test then clicks the icon with a virtual pointer and
checks what happens. A second extension, only for the test, allows the shell's
Eval method, which the test uses to look inside the shell.

usage: gnome_shell_test.py --ui build/bup_ui --bup build/bup --silo build/bups [-v]
                           [--screenshots DIR]
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import unittest

import integration_test as it
import ui_test
from ui_test import Gio, GLib, FakeWatcher, wait_for

UI = None
SCREENSHOTS = None
UUID = "bup@juj.github.io"
PROBE = "probe@bup.test"
INDICATOR = "Main.panel.statusArea['%s']" % UUID


def shell_version():
    if not shutil.which("gnome-shell"):
        return 0
    out = subprocess.run(["gnome-shell", "--version"], capture_output=True, text=True).stdout
    m = re.search(r"(\d+)", out)
    return int(m.group(1)) if m else 0


class TestGnomeShell(ui_test.UiTestCase):
    def setUp(self):
        it.BupTestCase.setUp(self)
        self.ui = self.shell = self.watcher = None
        self.bus = ui_test.Environment.__new__(ui_test.Environment)
        self.bus.procs = []
        self.addCleanup(self.bus.close)
        self.address = self.bus._start_bus(self.base)
        self.conn = Gio.DBusConnection.new_for_address_sync(
            self.address,
            Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION,
            None, None)
        self.silo, self.client = self.make_client({"enabled": False})
        home = self.client.home
        self.runtime = os.path.join(self.base, "run")
        os.mkdir(self.runtime, 0o700)
        self.extensions = os.path.join(home, ".local", "share", "gnome-shell", "extensions")
        probe = os.path.join(self.extensions, PROBE)
        it.write(os.path.join(probe, "metadata.json"), json.dumps(
            {"uuid": PROBE, "name": "probe", "description": "test", "shell-version": [str(shell_version())]}))
        it.write(os.path.join(probe, "extension.js"),
                 "export default class { enable() { global.context.unsafe_mode = true; } disable() {} }\n")
        self.settings = os.path.join(home, ".config", "glib-2.0", "settings", "keyfile")
        it.write(self.settings, "[org/gnome/shell]\nenabled-extensions=['%s']\n"
                                "welcome-dialog-last-shown-version='999'\n"
                                "[org/gnome/desktop/media-handling]\nautomount=false\n" % PROBE)

    def tearDown(self):
        try:
            if self._outcome_failed():
                with open(os.path.join(self.base, "shell.out")) as f:
                    sys.stderr.write("\n--- gnome-shell output ---\n" + f.read()[-6000:])
        except OSError:
            pass
        if self.watcher is None:
            self.watcher = FakeWatcher(self.conn)  # closed by the base class
        self.stop_shell()  # before its HOME is deleted, which it writes to
        super().tearDown()

    # -- the shell -------------------------------------------------------------------

    def ui_env(self, client, tick_ms=200):
        home = client.home
        env = dict(client.env)
        env.update(DBUS_SESSION_BUS_ADDRESS=self.address, DBUS_SYSTEM_BUS_ADDRESS=self.address,
                   XDG_RUNTIME_DIR=self.runtime, WAYLAND_DISPLAY="bup-test", GDK_BACKEND="wayland",
                   XDG_CONFIG_HOME=os.path.join(home, ".config"), XDG_CACHE_HOME=os.path.join(home, ".cache"),
                   XDG_DATA_HOME=os.path.join(home, ".local", "share"), GSETTINGS_BACKEND="keyfile",
                   XDG_CURRENT_DESKTOP="GNOME", NO_AT_BRIDGE="1", BUP_UI_TICK_MS=str(tick_ms))
        env.pop("DISPLAY", None)
        return env

    def start_shell(self):
        env = self.ui_env(self.client)
        env["LIBGL_ALWAYS_SOFTWARE"] = "1"
        with open(os.path.join(self.base, "shell.out"), "a") as out:
            self.shell = subprocess.Popen(
                ["gnome-shell", "--headless", "--no-x11", "--wayland-display", "bup-test",
                 "--virtual-monitor", "1280x900"], env=env, stdout=out, stderr=subprocess.STDOUT)
        self.eval_error = None
        try:
            wait_for(lambda: self.try_eval("Main.layoutManager._startingUp === false"), what="GNOME Shell")
        except AssertionError as e:
            raise AssertionError("%s: %s" % (e, self.eval_error))
        # Before any window opens: a window misses clicks of a mouse that was just plugged in.
        self.eval("""(async () => {
            const Clutter = (await import('gi://Clutter')).default;
            globalThis.testMouse = Clutter.get_default_backend().get_default_seat()
                .create_virtual_device(Clutter.InputDeviceType.POINTER_DEVICE);
        })()""")
        self.eval("Main.overview.hide()")
        wait_for(lambda: not self.eval("Main.overview.visible"), what="overview to close")

    def stop_shell(self):
        if self.shell and self.shell.poll() is None:
            self.shell.terminate()
            try:
                self.shell.wait(5)
            except subprocess.TimeoutExpired:
                self.shell.kill()
                self.shell.wait()

    def eval(self, code):
        v = self.conn.call_sync("org.gnome.Shell", "/org/gnome/Shell", "org.gnome.Shell", "Eval",
                                GLib.Variant("(s)", (code,)), None, Gio.DBusCallFlags.NO_AUTO_START, 5000, None)
        ok, result = v.unpack()
        if not ok:
            raise AssertionError("Eval failed: %s\n%s" % (result, code))
        return json.loads(result) if result else None

    def try_eval(self, code):
        self.assertIsNone(self.shell.poll(), "gnome-shell exited")
        try:
            return self.eval(code)
        except (GLib.Error, AssertionError) as e:
            self.eval_error = e
            return None

    def click_at(self, actor, button):
        """Clicks the middle of `actor` (a JavaScript expression) with a virtual mouse."""
        self.eval("""(async () => {
            const Clutter = (await import('gi://Clutter')).default;
            const GLib = (await import('gi://GLib')).default;
            const actor = %s;
            const [x, y] = actor.get_transformed_position();
            const [w, h] = actor.get_transformed_size();
            const now = () => GLib.get_monotonic_time();
            testMouse.notify_absolute_motion(now(), x + w / 2, y + h / 2);
            testMouse.notify_button(now(), Clutter.%s, Clutter.ButtonState.PRESSED);
            testMouse.notify_button(now(), Clutter.%s, Clutter.ButtonState.RELEASED);
        })()""" % (actor, button, button))

    def icon_shown(self):
        return self.eval("!!%s?.mapped && %s._icon.gicon !== null && %s._icon.width > 0" % ((INDICATOR,) * 3))

    def shell_menu(self):
        return self.eval("%s.menu._getMenuItems().map(i => [i.label?.text ?? '', i.sensitive])" % INDICATOR)

    def screenshot(self, name):
        if SCREENSHOTS:
            ui_test.pump(0.6)  # animations
            self.conn.call_sync("org.gnome.Shell", "/org/gnome/Shell/Screenshot", "org.gnome.Shell.Screenshot",
                                "Screenshot", GLib.Variant("(bbs)", (False, False, os.path.join(SCREENSHOTS, name))),
                                None, Gio.DBusCallFlags.NONE, 10000, None)

    def run_ui(self, *args):
        p = subprocess.run([UI] + list(args), env=self.ui_env(self.client), capture_output=True, text=True, timeout=20)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        return p.stdout

    def start_daemon(self):
        with open(os.path.join(self.base, "bup_ui.out"), "a") as out:
            self.ui = subprocess.Popen([UI, "--verbose", "--background"], env=self.ui_env(self.client),
                                       stdout=out, stderr=subprocess.STDOUT)

    def start_with_extension(self):
        """Installs the extension, logs in again, and starts bup_ui."""
        self.start_shell()
        self.assertIn("Log out and back in", self.run_ui("--install"))
        self.stop_shell()
        self.start_shell()
        self.start_daemon()
        wait_for(self.icon_shown, what="icon in the top bar")

    # -- tests -----------------------------------------------------------------------

    def test_icon_menu_and_clicks(self):
        self.start_with_extension()
        wait_for(lambda: "Quit" in [l for l, _ in self.shell_menu()], what="menu")
        items = self.shell_menu()
        self.assertEqual(items[0], ["Silo home: Not backed up yet", False])
        self.assertIn(["Open", True], items)
        self.screenshot("icon.png")

        # The left button opens the window, which gets the focus.
        self.click_at(INDICATOR, "BUTTON_PRIMARY")
        wait_for(lambda: self.eval("global.display.focus_window?.title ?? ''") == "bup backup", what="focused window")
        self.assertFalse(self.eval(INDICATOR + ".menu.isOpen"))
        self.screenshot("window.png")

        # The right button opens the menu, whose items work.
        self.click_at(INDICATOR, "BUTTON_SECONDARY")
        wait_for(lambda: self.eval(INDICATOR + ".menu.isOpen"), what="open menu")
        self.screenshot("menu.png")
        self.eval("globalThis.iconBefore = %s._icon.gicon; 0" % INDICATOR)
        ui_test.pump(0.5)  # until the opening animation is over
        self.click_at(INDICATOR + ".menu._getMenuItems().find(i => i.label?.text === 'Backup now')", "BUTTON_PRIMARY")
        wait_for(lambda: self.backed_up(self.silo, "notes.txt"), what="files on the silo")
        wait_for(lambda: self.shell_menu()[0][0].startswith("Silo home: Last successful backup"), what="menu status")
        self.assertTrue(self.eval("%s._icon.gicon !== iconBefore" % INDICATOR))
        self.screenshot("done.png")

    def test_icon_follows_bup_ui_and_other_hosts(self):
        self.start_with_extension()
        self.ui.kill()
        self.ui.wait()
        wait_for(lambda: not self.eval("!!" + INDICATOR), what="icon to go away")
        self.start_daemon()
        wait_for(self.icon_shown, what="icon of the new bup_ui")
        # AppIndicator shows the icon if it is there; not both.
        self.watcher = FakeWatcher(self.conn)
        wait_for(lambda: self.watcher.items and not self.eval("!!" + INDICATOR), what="other tray host")
        self.watcher.close()
        self.watcher = None
        wait_for(self.icon_shown, what="icon to return")

        self.run_ui("--uninstall")
        wait_for(lambda: not self.eval("!!" + INDICATOR), what="icon to go away on --uninstall")
        self.assertFalse(os.path.exists(os.path.join(self.extensions, UUID)))
        with open(self.settings) as f:
            text = f.read()
        self.assertIn(PROBE, text)  # other extensions stay enabled
        self.assertNotIn(UUID, text)
        with open(os.path.join(self.base, "shell.out")) as f:
            self.assertNotIn(UUID, f.read())  # stack traces name the file

    def test_window_offers_the_extension(self):
        self.start_shell()
        self.start_daemon()
        wait_for(lambda: "nothing on this desktop shows tray icons" in self.debug_log(), what="missing host noticed")
        self.run_ui()  # opens the window of the running one
        wait_for(lambda: self.eval("global.display.focus_window?.title ?? ''") == "bup backup", what="window")
        ui_test.pump(0.3)
        self.screenshot("offer.png")
        # "Add tray icon" is in the upper right corner, below the title bar and the tabs.
        self.click_at("""(() => {
            const r = global.display.focus_window.get_frame_rect();
            return {get_transformed_position: () => [r.x + r.width - 76, r.y + 110],
                get_transformed_size: () => [0, 0]};
        })()""", "BUTTON_PRIMARY")
        self.screenshot("offer_clicked.png")
        wait_for(lambda: os.path.exists(os.path.join(self.extensions, UUID, "metadata.json")), what="extension files")
        wait_for(lambda: UUID in it.read(self.settings).decode(), what="extension in the settings")
        self.screenshot("offer_done.png")


def main():
    global UI, SCREENSHOTS
    ap = argparse.ArgumentParser()
    ap.add_argument("--ui", required=True)
    ap.add_argument("--bup", required=True)
    ap.add_argument("--silo", required=True)
    ap.add_argument("--screenshots")
    args, rest = ap.parse_known_args()
    UI = os.path.abspath(args.ui)
    it.BUP = os.path.abspath(args.bup)
    it.SILO = os.path.abspath(args.silo)
    if args.screenshots:
        SCREENSHOTS = os.path.abspath(args.screenshots)
        os.makedirs(SCREENSHOTS, exist_ok=True)
    if not 45 <= shell_version() <= 48 or not shutil.which("dbus-daemon"):
        print("skipping GNOME Shell tests: GNOME Shell 45 to 48 not installed")
        return 0
    prog = unittest.main(argv=[sys.argv[0]] + rest, exit=False)
    return 0 if prog.result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
