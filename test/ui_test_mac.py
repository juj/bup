#!/usr/bin/env python3
"""End-to-end tests for bup_ui on macOS.

Runs the real bup_ui with a temporary home directory against real silos, and
drives it through a small library loaded into it (ui_probe_mac.mm), which
opens its menu, presses its buttons and reads its texts. Needs a login session:
while the tests run, icons and windows appear on the screen for a moment.

usage: ui_test_mac.py --ui build/bup_ui --probe build/libbup_ui_probe.dylib --bup build/bup --silo build/bups [-v]
"""

import argparse
import json
import os
import plistlib
import signal
import socket
import subprocess
import sys
import time
import unittest

import integration_test as it

UI = None
PROBE = None


def wait_for(cond, timeout=20, what="condition"):
    end = time.time() + timeout
    while time.time() < end:
        v = cond()
        if v:
            return v
        time.sleep(0.05)
    raise AssertionError("timed out waiting for " + what)


class UiTestCase(it.BupTestCase):
    def setUp(self):
        super().setUp()
        self.ui = None
        self.sock = None

    def tearDown(self):
        if self._outcome_failed() and self.ui and self.ui.poll() is None:  # what is it doing?
            sys.stderr.write(it.run(["sample", str(self.ui.pid), "1"], check=False).stdout[:8000])
        if self.ui and self.ui.poll() is None:
            self.ui.terminate()
            try:
                self.ui.wait(10)
            except subprocess.TimeoutExpired:
                self.ui.kill()
                self.ui.wait()
        if self.sock:
            self.replies.close()
            self.sock.close()
        if self._outcome_failed() and getattr(self, "client", None):
            sys.stderr.write("\n--- bup_ui debug log ---\n" + self.debug_log())
        super().tearDown()

    def make_client(self, schedule):
        silo = self.new_silo()
        client = it.Client(self.base)
        client.add_silo(silo)
        it.write(os.path.join(self.data, "notes.txt"), "remember the milk\n")
        it.write(os.path.join(self.data, "sub", "photo.jpg"), b"\xff\xd8" + os.urandom(5000))
        client.bup("include", "*", cwd=self.data)
        cfg = self.config(client)
        cfg["schedule"] = schedule
        with open(os.path.join(client.home, ".bup", "config.json"), "w") as f:
            json.dump(cfg, f, indent=2)
        self.client = client
        return silo, client

    def config(self, client):
        with open(os.path.join(client.home, ".bup", "config.json")) as f:
            return json.load(f)

    def ui_env(self, client, tick_ms=200):
        # The second one keeps AppKit's preferences out of the real home.
        return dict(client.env, CFFIXED_USER_HOME=client.home, BUP_UI_TICK_MS=str(tick_ms))

    def start_ui(self, client, *args):
        self.sock, theirs = socket.socketpair()
        self.sock.settimeout(10)
        env = dict(self.ui_env(client), DYLD_INSERT_LIBRARIES=PROBE, BUP_PROBE_FD=str(theirs.fileno()))
        with open(os.path.join(self.base, "bup_ui.out"), "a") as out:
            self.ui = subprocess.Popen([UI, "--verbose", "--background"] + list(args), env=env, stdout=out,
                                       stderr=subprocess.STDOUT, pass_fds=(theirs.fileno(),))
        theirs.close()
        self.replies = self.sock.makefile("r", encoding="utf-8")
        wait_for(lambda: self.ui.poll() is not None or "bup_ui started" in self.debug_log(), what="bup_ui to start")
        if self.ui.poll() is not None:
            self.fail("bup_ui exited: " + it.read(os.path.join(self.base, "bup_ui.out")).decode())

    def probe(self, *cmd):
        self.sock.sendall((json.dumps(cmd) + "\n").encode())
        return json.loads(self.replies.readline())[0]

    def do(self, *cmd):
        """Repeats an action until it is possible (dialogs open with a delay)."""
        wait_for(lambda: self.probe(*cmd) is True, what=str(cmd))

    def labels(self):
        return [label for label, _ in self.probe("menu")]

    def texts(self):
        return self.probe("texts")

    def wait_text(self, text):
        wait_for(lambda: text in self.texts(), what="text '%s'" % text)

    def open_tab(self, name):
        if not self.probe("window")[1]:
            self.probe("click_icon")
            wait_for(lambda: self.probe("window")[1], what="window")
        self.do("tab", name)

    def wait_no_sheet(self):
        wait_for(lambda: not self.probe("window")[2], what="dialog to close")

    def debug_log(self):
        try:
            with open(os.path.join(self.client.home, ".bup", "debug_bup_ui.log")) as f:
                return f.read()
        except OSError:
            return ""

    def backed_up(self, silo, name):
        return os.path.exists(silo.path("JOHN", self.data, name))


class TestTray(UiTestCase):
    def test_icon_and_menu(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.assertEqual(self.probe("icon"), "bup backup: backup overdue")
        self.assertIn("Silo home: Not backed up yet", self.probe("tooltip"))
        menu = self.probe("menu")
        self.assertEqual(menu[0], ["Silo home: Not backed up yet", False])
        self.assertIn(["1 directory tree selected for backup", False], menu)
        self.assertIn(["Automatic backups are turned off", False], menu)
        for action in ["Open", "Silos...", "Backup schedule...", "Backup now", "Quit"]:
            self.assertIn([action, True], menu)
        self.assertFalse(self.backed_up(silo, "notes.txt"))  # schedule is off

    def test_menu_opens_and_program_keeps_working(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.probe("open_menu")
        wait_for(lambda: self.probe("menu_open"), what="menu")
        # The schedule keeps running below an open menu.
        client.bup("silo", "remove", "home")
        wait_for(lambda: self.labels()[0] == "No silos configured", what="silo removal in menu")
        self.probe("close_menu")
        wait_for(lambda: not self.probe("menu_open"), what="menu to close")
        self.assertFalse(self.probe("window")[1])  # it did not open the window
        self.probe("click_icon")  # a click still does, not the menu
        wait_for(lambda: self.probe("window")[1], what="window")
        self.assertFalse(self.probe("menu_open"))

    def test_backup_now_from_menu(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.do("choose", "Backup now")
        wait_for(lambda: self.backed_up(silo, "notes.txt") and self.backed_up(silo, "sub/photo.jpg"),
                 what="files on the silo")
        wait_for(lambda: self.labels()[0].startswith("Silo home: Last successful backup"), what="menu status")
        self.assertIn("Backup now", self.labels())
        self.assertEqual(self.probe("icon"), "bup backup: up to date")
        p = client.bup("status", cwd=self.data, check=False)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)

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
        self.assertEqual(self.probe("icon"), "bup backup: backup failed")
        time.sleep(1.5)
        # Retried after retry_minutes, not on every tick.
        self.assertEqual(self.debug_log().count("starting scheduled backup"), 1)

    def test_quit(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.do("choose", "Quit")
        self.assertEqual(self.ui.wait(10), 0)

    def test_terminated_during_backup(self):
        silo, client = self.make_client({"enabled": False})
        for i in range(3000):
            it.write(os.path.join(self.data, "many", "f%d" % i), "file %d" % i)
        self.start_ui(client)
        self.do("choose", "Backup now")
        wait_for(lambda: "starting manual backup" in self.debug_log(), what="backup")
        start = time.time()
        self.ui.send_signal(signal.SIGTERM)
        self.assertEqual(self.ui.wait(10), 0)
        self.assertLess(time.time() - start, 4.5)  # cancelled, not given up on after 5 s

    def test_window_and_single_instance(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.probe("click_icon")
        wait_for(lambda: self.probe("window")[1], what="window")
        self.assertTrue(self.probe("key", "w"))  # Command-W
        wait_for(lambda: not self.probe("window")[1], what="window to close")
        self.assertIsNone(self.ui.poll())  # keeps running in the menu bar
        # A second start hands over to the running instance and exits.
        p = subprocess.run([UI, "--background"], env=self.ui_env(client), capture_output=True, text=True, timeout=20)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertFalse(self.probe("window")[1])
        p = subprocess.run([UI], env=self.ui_env(client), capture_output=True, text=True, timeout=20)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        wait_for(lambda: self.probe("window")[1], what="window from second instance")
        self.assertIsNone(self.ui.poll())

    def test_config_changes_picked_up(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        other = os.path.join(self.base, "other")
        it.write(os.path.join(other, "x.txt"), "x")
        client.bup("include", "*", cwd=other)
        wait_for(lambda: "2 directory trees selected for backup" in self.labels(), what="second tree in menu")
        client.bup("silo", "remove", "home")
        wait_for(lambda: self.labels()[0] == "No silos configured", what="silo removal in menu")
        self.assertIn(["Backup now", False], self.probe("menu"))

    def test_install_and_uninstall(self):
        client = it.Client(self.base)
        env = self.ui_env(client)
        app = os.path.join(client.home, "Applications", "bup backup.app")
        agent = os.path.join(client.home, "Library", "LaunchAgents", "io.github.juj.bup.plist")
        for _ in range(2):  # the second time replaces the first
            p = subprocess.run([UI, "--install"], env=env, capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr)
        exe = os.path.join(app, "Contents", "MacOS", "bup_ui")
        with open(agent, "rb") as f:
            job = plistlib.load(f)
        self.assertEqual(job["ProgramArguments"], [exe, "--background"])
        self.assertTrue(job["RunAtLoad"])
        with open(os.path.join(app, "Contents", "Info.plist"), "rb") as f:
            info = plistlib.load(f)
        self.assertEqual(info["CFBundleIdentifier"], "io.github.juj.bup")
        self.assertEqual(os.listdir(os.path.dirname(app)), ["bup backup.app"])  # nothing left over
        it.run(["/usr/bin/codesign", "--verify", "--strict", "--deep", app])
        ext = os.path.join(app, "Contents", "PlugIns", "bup_finder.appex")
        rights = plistlib.loads(it.run(["/usr/bin/codesign", "-d", "--entitlements", "-", "--xml", ext]).stdout.encode())
        with open(os.path.join(ext, "Contents", "Info.plist"), "rb") as f:
            info = plistlib.load(f)
        self.assertEqual(rights, {"com.apple.security.app-sandbox": True,
                                  "com.apple.security.temporary-exception.mach-lookup.global-name": [info["BupPort"]]})
        # Only for the user's own home, as macOS has one list of extensions per user.
        p = subprocess.run([UI, "--install-overlays"], env=env, capture_output=True, text=True)
        self.assertEqual(p.returncode, 1)
        self.assertIn("own home folder", p.stderr)
        it.run(["/usr/bin/sips", "-g", "pixelWidth", os.path.join(app, "Contents", "Resources", "bup.icns")])
        self.assertIn("bup_ui", it.run([exe, "--version"], env=env).stdout)
        it.run([exe, "--install"], env=env)  # from the installed copy: keeps it
        self.assertTrue(os.path.exists(exe))
        subprocess.run([UI, "--uninstall"], env=env, check=True, capture_output=True)
        self.assertFalse(os.path.exists(agent))
        self.assertFalse(os.path.exists(app))


class TestWindow(UiTestCase):
    def test_backup_from_window_shows_progress(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.open_tab("Status")
        self.do("press", "Backup now")
        self.wait_text("Backup finished successfully")
        self.assertIn("notes.txt", self.texts())
        self.assertIn("Silo home: Last successful backup", self.texts())
        self.assertTrue(self.backed_up(silo, "notes.txt"))

    def test_add_edit_and_remove_silo(self):
        silo, client = self.make_client({"enabled": False})
        second = self.new_silo("second")
        self.start_ui(client)
        self.open_tab("Silos")
        self.assertFalse(self.probe("enabled", "Edit..."))  # nothing selected
        self.do("press", "Add silo...")
        wait_for(lambda: self.probe("get", "Port") == "47474", what="dialog")
        self.do("press", "Add")
        self.wait_text("Give the silo a name.")
        for label, value in [("Name", "home"), ("Host", "127.0.0.1"), ("Port", str(second.port)), ("Account", "JOHN"),
                             ("Password", "wrong")]:
            self.do("set", label, value)
        self.do("press", "Add")
        self.wait_text("already exists")
        self.do("set", "Name", "away")
        self.do("press", "Add")
        self.wait_text("Trust this silo?")
        self.assertIn(second.fingerprint(), self.texts())
        self.do("press", "Cancel")
        self.wait_text("Silo not trusted.")
        self.do("press", "Add")
        self.wait_text("Trust this silo?")
        self.do("press", "Trust")
        self.wait_text("Login failed")
        self.assertEqual(len(self.config(client)["silos"]), 1)
        self.do("set", "Password", "pw-john")
        self.do("press", "Add")
        self.wait_text("Trust this silo?")
        self.do("press", "Trust")
        self.wait_no_sheet()
        added = self.config(client)["silos"][1]
        self.assertEqual((added["name"], added["port"], added["fingerprint"], added["password"]),
                         ("away", second.port, second.fingerprint(), "pw-john"))

        # Editing without a new password keeps the old one.
        self.do("select", 1)
        self.do("press", "Edit...")
        self.do("set", "Name", "elsewhere")
        self.do("press", "Save")
        self.wait_no_sheet()
        edited = self.config(client)["silos"][1]
        self.assertEqual((edited["name"], edited["password"]), ("elsewhere", "pw-john"))

        self.do("select", 1)
        self.do("press", "Test connection")
        self.wait_text("Connection to 'elsewhere' works")
        self.do("press", "OK")
        self.wait_no_sheet()

        self.do("press", "Back up to elsewhere")  # the check box
        wait_for(lambda: not self.config(client)["silos"][1]["enabled"], what="silo to be disabled")
        self.do("press", "Remove")
        self.wait_text("Remove silo 'elsewhere'?")
        self.do("press", "Remove")
        wait_for(lambda: len(self.config(client)["silos"]) == 1, what="silo removal")

    def test_rules_and_trees(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.open_tab("Backup trees")
        self.assertIn(self.data, self.texts())
        self.do("select", 0)
        self.do("press", "Edit rules...")
        self.do("edit", 1, "*.tmp\n# comment\n  \"quoted\" -- x  \n")
        self.do("press", "Save")
        self.wait_no_sheet()
        rules = os.path.join(self.data, ".bup", "config.json")

        def ignores():
            with open(rules) as f:
                return json.load(f).get("ignore")
        wait_for(lambda: ignores() == ["*.tmp", "\"quoted\" -- x"], what="rules")
        self.wait_text("*.tmp")
        self.do("press", "Global ignore patterns...")
        self.do("edit", 0, "*.pdb\n.DS_Store")
        self.do("press", "Save")
        wait_for(lambda: self.config(client)["global_ignore"] == ["*.pdb", ".DS_Store"], what="global patterns")
        self.wait_text("Left out everywhere: *.pdb  .DS_Store")
        self.do("press", "Stop backing up...")
        self.wait_text("Stop backing up this folder?")
        self.do("press", "Stop backing up")
        wait_for(lambda: self.config(client)["roots"] == [], what="tree removal")
        self.assertTrue(os.path.exists(rules))

    def test_schedule(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.do("choose", "Backup schedule...")
        wait_for(lambda: self.probe("window")[1], what="window")
        self.do("press", "Back up automatically")
        wait_for(lambda: self.config(client)["schedule"]["enabled"], what="schedule to be on")
        self.do("set", "Back up every", "500")  # out of range
        wait_for(lambda: self.config(client)["schedule"]["interval_hours"] == 168, what="interval")
        self.assertEqual(self.probe("get", "Back up every"), "168")
        self.assertIn("Idle detection (macOS)", self.texts())
        agent = os.path.join(client.home, "Library", "LaunchAgents", "io.github.juj.bup.plist")
        self.do("press", "Start bup when I log in")
        wait_for(lambda: os.path.exists(agent), what="login item")
        self.do("press", "Start bup when I log in")
        wait_for(lambda: not os.path.exists(agent), what="login item removal")


def has_login_session():
    return subprocess.run(["launchctl", "managername"], capture_output=True, text=True).stdout.strip() == "Aqua"


def main():
    global UI, PROBE
    ap = argparse.ArgumentParser()
    for name in ("--ui", "--probe", "--bup", "--silo"):
        ap.add_argument(name, required=True)
    args, rest = ap.parse_known_args()
    UI = os.path.realpath(args.ui)
    PROBE = os.path.realpath(args.probe)
    it.BUP = os.path.abspath(args.bup)
    it.SILO = os.path.abspath(args.silo)
    # Without a login session (ssh, CI), there is no menu bar.
    if not has_login_session():
        print("skipping bup_ui tests: not in a graphical login session")
        return 0
    prog = unittest.main(argv=[sys.argv[0]] + rest, exit=False)
    return 0 if prog.result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
