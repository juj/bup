#!/usr/bin/env python3
"""Tests for the icon overlays in the Finder.

The extension's code runs in bup_finder_probe, which plays the Finder's part,
and talks to a real bup_ui with a temporary home directory. The states are
checked against real backups to a real silo. Nothing is registered with macOS.

usage: finder_test_mac.py --ui build/bup_ui --probe build/bup_finder_probe --bup build/bup --silo build/bups [-v]
"""

import argparse
import os
import subprocess
import sys
import time
import unicodedata
import unittest

import integration_test as it
import ui_test_mac as ui

PROBE = None


class TestFinder(ui.UiTestCase):
    def setUp(self):
        super().setUp()
        self.finder = None

    def tearDown(self):
        if self.finder:
            self.finder.kill()
            self.finder.communicate()
        super().tearDown()

    def path(self, *parts):
        return os.path.join(self.data, *parts)

    def start_ui(self, client):
        # Without the probe that presses buttons.
        with open(os.path.join(self.base, "bup_ui.out"), "a") as out:
            self.ui = subprocess.Popen([ui.UI, "--verbose", "--background"], env=self.ui_env(client), stdout=out,
                                       stderr=subprocess.STDOUT)
        ui.wait_for(lambda: "bup_ui started" in self.debug_log(), what="bup_ui to start")

    def start(self):
        self.silo, self.client = self.setup_tree()
        self.start_finder()
        self.start_ui(self.client)
        ui.wait_for(lambda: self.ask("trees") == self.data, what="backup tree")

    def start_finder(self):
        self.finder = subprocess.Popen([PROBE], env=self.ui_env(self.client), stdin=subprocess.PIPE,
                                       stdout=subprocess.PIPE, encoding="utf-8")

    def ask(self, *cmd):
        self.finder.stdin.write(" ".join(cmd) + "\n")
        self.finder.stdin.flush()
        return self.finder.stdout.readline().rstrip("\n")

    def badge(self, *path):
        return self.ask("badge", self.path(*path))

    def wait_badge(self, want, *path, timeout=15):
        """No further request: the icons on the screen must change by themselves."""
        end = time.time() + timeout
        while self.badge(*path) != want:
            if time.time() > end:
                self.fail("%s: expected '%s', got '%s'" % (path, want, self.badge(*path)))
            time.sleep(0.05)

    def test_file_states(self):
        self.start()
        nfd = unicodedata.normalize("NFD", "ünï 日本.txt")
        for name in ["a.txt", nfd, "x.tmp", "build/out.o"]:
            it.write(self.path(name), name)
        self.client.bup("ignore", "*.tmp", "build/", cwd=self.data)
        for d in [self.data, self.path("build"), self.base]:
            self.ask("show", d)
        self.wait_badge("pending", "a.txt")
        self.wait_badge("pending", nfd)
        self.client.bup("backup", cwd=self.data)  # not by bup_ui
        self.wait_badge("ok", "a.txt")
        self.wait_badge("ok", nfd)
        for name in ["x.tmp", "build", "build/out.o", ".bup"]:
            self.assertEqual(self.badge(name), "none", name)
        self.assertEqual(self.ask("badge", self.client.home), "none")  # outside the tree
        it.write(self.path("a.txt"), "changed")
        self.wait_badge("pending", "a.txt")
        self.assertEqual(self.badge(nfd), "ok")
        self.client.bup("backup", cwd=self.data)
        self.wait_badge("ok", "a.txt")
        self.client.bup("ignore", "a.*", cwd=self.data)  # a change of the rules
        self.wait_badge("none", "a.txt")

    def test_folder_states(self):
        self.start()
        it.write(self.path("one", "two", "deep.txt"), "d")
        it.write(self.path("other", "o.txt"), "o")
        os.makedirs(self.path("empty"))
        for d in [self.base, self.data, self.path("one")]:
            self.ask("show", d)
        self.wait_badge("pending")
        self.client.bup("backup", cwd=self.data)
        folders = [(), ("one",), ("one", "two"), ("other",)]
        for d in folders:
            self.wait_badge("ok", *d)
        # At once, although the folders were looked at a moment ago.
        it.write(self.path("one", "two", "deep.txt"), "changed deep below")
        for d in folders[:3]:
            self.wait_badge("pending", *d)
        self.assertEqual(self.badge("other"), "ok")
        self.assertEqual(self.badge("empty"), "none")

    def test_trees_silos_and_quitting(self):
        self.start()
        it.write(self.path("f.txt"), "f")
        self.client.bup("backup", cwd=self.data)
        self.ask("show", self.data)
        self.wait_badge("ok", "f.txt")
        # A tree reached through a symlink, which the Finder resolves.
        real, link = os.path.join(self.base, "real"), os.path.join(self.base, "link")
        it.write(os.path.join(real, "in", "g.txt"), "g")
        os.symlink(real, link)
        self.client.bup("include", "*", cwd=os.path.join(link, "in"))
        ui.wait_for(lambda: len(self.ask("trees").split("\t")) == 2, what="second tree")
        self.assertIn(os.path.join(real, "in"), self.ask("trees").split("\t"))
        self.ask("show", os.path.join(real, "in"))
        ui.wait_for(lambda: self.ask("badge", os.path.join(real, "in", "g.txt")) == "pending", what="badge")
        # No silo: nothing to compare with.
        self.client.bup("silo", "remove", "home")
        self.wait_badge("none", "f.txt")
        self.assertEqual(self.ask("trees"), "")
        self.client.add_silo(self.silo)
        ui.wait_for(lambda: self.ask("trees"), what="trees")
        self.ask("show", self.data)
        self.wait_badge("ok", "f.txt")
        # No dots without bup_ui, and they return with it.
        self.ui.terminate()
        self.assertEqual(self.ui.wait(10), 0)
        self.wait_badge("none", "f.txt")
        self.assertEqual(self.ask("trees"), "")
        os.unlink(os.path.join(self.client.home, ".bup", "debug_bup_ui.log"))
        self.start_ui(self.client)
        self.wait_badge("ok", "f.txt")

    def test_large_folder(self):
        self.start()
        for i in range(3000):
            it.write(self.path("many", "f%d" % i), "x")
        self.client.bup("backup", cwd=self.data)
        start = time.time()
        self.ask("show", self.path("many"))
        for i in range(3000):
            self.wait_badge("ok", "many", "f%d" % i)
        took = time.time() - start
        sys.stderr.write("3000 badges in %.2f s\n" % took)
        self.assertLess(took, 5)
        # Closed: no longer updated.
        self.ask("hide", self.path("many"))
        it.write(self.path("many", "f1"), "changed")
        it.write(self.path("sign.txt"), "x")
        self.ask("show", self.data)
        self.wait_badge("pending", "sign.txt")
        self.wait_badge("pending", "many")
        self.assertEqual(self.badge("many", "f1"), "ok")


def main():
    global PROBE
    ap = argparse.ArgumentParser()
    for name in ("--ui", "--probe", "--bup", "--silo"):
        ap.add_argument(name, required=True)
    args, rest = ap.parse_known_args()
    PROBE = os.path.realpath(args.probe)
    ui.UI = os.path.realpath(args.ui)
    it.BUP, it.SILO = os.path.abspath(args.bup), os.path.abspath(args.silo)
    if not ui.has_login_session():
        print("skipping Finder tests: not in a graphical login session")
        return 0
    prog = unittest.main(argv=[sys.argv[0]] + rest, exit=False)
    return 0 if prog.result.wasSuccessful() else 1


if __name__ == "__main__":
    sys.exit(main())
