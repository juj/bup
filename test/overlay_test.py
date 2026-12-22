#!/usr/bin/env python3
"""Tests for bup_overlay.dll, the Explorer extension behind the icon overlays.

bup_overlay_probe loads the DLL and calls its COM objects like Explorer does.
The state it reports is checked against real backups to a real bups silo.
Nothing is registered with Windows.

usage: overlay_test.py --probe build/bup_overlay_probe.exe --dll build/bup_overlay.dll
                       --bup build/bup.exe --silo build/bups.exe [-v]
"""

import argparse
import os
import subprocess
import sys
import time
import unittest

import integration_test as it

PROBE = None
DLL = None


class Probe:
    """A process that keeps the DLL loaded, as Explorer does."""

    def __init__(self, client):
        self.p = subprocess.Popen([PROBE, DLL, "--serve"], env=client.env, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, encoding="utf-8")
        self.micros = []

    def state(self, path):
        self.p.stdin.write(path + "\n")
        self.p.stdin.flush()
        state, micros = self.p.stdout.readline().split()
        self.micros.append(int(micros))
        return state

    def wait_state(self, path, want, timeout=15):
        """Folder states are computed in the background."""
        end = time.time() + timeout
        while time.time() < end:
            got = self.state(path)
            if got == want:
                return
            time.sleep(0.1)
        raise AssertionError("%s: expected '%s', got '%s'" % (path, want, got))

    def close(self):
        self.p.stdin.close()
        self.p.wait(10)
        self.p.stdout.close()


class TestOverlay(it.BupTestCase):
    def setUp(self):
        super().setUp()
        self.probe = None

    def tearDown(self):
        if self.probe:
            self.probe.close()
        super().tearDown()

    def path(self, *parts):
        return os.path.join(self.data, *parts)

    def start(self):
        self.silo, self.client = self.setup_tree()
        self.probe = Probe(self.client)

    def test_file_states(self):
        self.start()
        a, unicode_name = self.path("a.txt"), self.path("sub", "ünï 日本.txt")
        it.write(a, "a")
        it.write(unicode_name, "u")
        it.write(self.path("x.tmp"), "ignored")
        it.write(self.path("build", "out.o"), "in an ignored folder")
        it.write(os.path.join(self.base, "outside.txt"), "not in a tree")
        self.client.bup("ignore", "*.tmp", "build/", cwd=self.data)
        s = self.probe.state
        self.assertEqual(s(a), "pending")
        self.assertEqual(s(unicode_name), "pending")
        self.client.bup("backup", cwd=self.data)
        time.sleep(0.3)
        self.assertEqual(s(a), "ok")
        self.assertEqual(s(a.upper()), "ok")
        self.assertEqual(s(unicode_name), "ok")
        for none in [self.path("x.tmp"), self.path("build"), self.path("build", "out.o"), self.path(".bup"),
                     self.path(".bup", "config.json"), os.path.join(self.base, "outside.txt"), self.base,
                     self.path("missing.txt"), "C:\\", "::{20D04FE0-3AEA-1069-A2D8-08002B30309D}"]:
            self.assertEqual(s(none), "none", none)
        # Changed and new files, also when copied with an old timestamp.
        time.sleep(0.05)
        it.write(a, "changed")
        old = self.path("old.txt")
        it.write(old, "old", mtime=1500000000)
        self.assertEqual(s(a), "pending")
        self.assertEqual(s(old), "pending")
        self.assertEqual(s(unicode_name), "ok")
        self.client.bup("backup", cwd=self.data)
        time.sleep(0.3)
        self.assertEqual([s(a), s(old)], ["ok", "ok"])

    def test_hidden_files_left_out(self):
        self.start()
        hidden, inside, shown = self.path("h.txt"), self.path("hdir", "in.txt"), self.path("a.txt")
        for f in (hidden, inside, shown):
            it.write(f, "x")
        for f in (hidden, self.path("hdir")):
            it.run(["attrib", "+h", f])
        s = self.probe.state
        self.assertEqual([s(hidden), s(inside), s(shown)], ["pending"] * 3)
        it.write(self.path(".bup", "config.json"), '{"include": ["*"], "back_up_hidden": false}')
        time.sleep(0.3)
        self.assertEqual([s(hidden), s(self.path("hdir")), s(inside), s(shown)], ["none", "none", "none", "pending"])
        self.client.bup("backup", cwd=self.data)
        self.probe.wait_state(self.data, "ok")

    def test_folder_states(self):
        self.start()
        deep = self.path("one", "two", "deep.txt")
        it.write(deep, "d")
        it.write(self.path("other", "o.txt"), "o")
        os.makedirs(self.path("empty"))
        w = self.probe.wait_state
        w(self.data, "pending")
        self.client.bup("backup", cwd=self.data)
        for d in [self.data, self.path("one"), self.path("one", "two"), self.path("other")]:
            w(d, "ok")
        time.sleep(0.05)
        it.write(deep, "changed deep below")
        for d in [self.data, self.path("one"), self.path("one", "two")]:
            w(d, "pending")
        w(self.path("other"), "ok")
        self.assertEqual(self.probe.state(self.path("empty")), "none")

    def test_every_silo_must_have_the_file(self):
        self.start()
        f = self.path("f.txt")
        it.write(f, "f")
        second = self.new_silo("second")
        self.client.bup("backup", cwd=self.data)
        time.sleep(0.3)
        self.assertEqual(self.probe.state(f), "ok")
        self.client.add_silo(second, name="second")
        time.sleep(0.3)
        self.assertEqual(self.probe.state(f), "pending")
        self.client.bup("backup", cwd=self.data)
        time.sleep(0.3)
        self.assertEqual(self.probe.state(f), "ok")
        self.client.bup("silo", "remove", "home")
        self.client.bup("silo", "remove", "second")
        time.sleep(0.3)
        self.assertEqual(self.probe.state(f), "none")  # nothing to back up to

    def test_speed(self):
        """Explorer calls the handlers on its UI thread for every icon."""
        self.start()
        files = [self.path("d%d" % (i // 100), "f%d.txt" % i) for i in range(500)]
        for f in files:
            it.write(f, "x")
        self.client.bup("backup", cwd=self.data)
        time.sleep(0.3)
        self.assertEqual({self.probe.state(f) for f in files}, {"ok"})
        inside = sorted(self.probe.micros)
        self.probe.micros = []
        for i in range(500):
            self.probe.state("C:\\Windows\\System32\\file%d.dll" % i)
        outside = sorted(self.probe.micros)
        sys.stderr.write("median per item: %d us in a tree, %d us elsewhere\n" % (inside[250], outside[250]))
        self.assertLess(inside[250], 5000)
        self.assertLess(outside[250], 500)

    def test_windows_shell_draws_the_overlays(self):
        self.start()
        done, new = self.path("done.txt"), self.path("new.txt")
        ignored, outside = self.path("x.tmp"), os.path.join(self.base, "outside.txt")
        it.write(done, "d")
        it.write(ignored, "i")
        it.write(outside, "o")
        self.client.bup("ignore", "*.tmp", cwd=self.data)
        self.client.bup("backup", cwd=self.data)
        time.sleep(0.05)
        it.write(new, "n")
        out = it.run([PROBE, DLL, "--shell", done, new, ignored, outside], env=self.client.env).stdout.split()
        self.assertEqual(out, ["ok", "pending", "none", "none"])

    def test_icons_and_registration(self):
        out = it.run([PROBE, DLL, "--info"]).stdout.splitlines()
        self.assertEqual(len(out), 2)
        for i, line in enumerate(out):
            self.assertIn("hr=0 index=%d flags=3 " % i, line)
            self.assertIn("icon=yes", line)
            self.assertTrue(line.lower().endswith("bup_overlay.dll"), line)
        out = it.run([PROBE, DLL, "--register"]).stdout
        self.assertTrue(out.startswith("register 0x00000000"), out)
        registered, after = out.split("unregister 0x00000000\n")
        self.assertEqual(registered.count("ShellIconOverlayIdentifiers\\   Bup"), 2)
        self.assertEqual(registered.count("ThreadingModel] = Apartment"), 2)
        self.assertEqual(registered.lower().count("\\inprocserver32 [] = " + DLL.lower()), 2)
        self.assertEqual(after.strip(), "")


def main():
    global PROBE, DLL
    ap = argparse.ArgumentParser()
    for name in ("--probe", "--dll", "--bup", "--silo"):
        ap.add_argument(name, required=True)
    args, rest = ap.parse_known_args()
    PROBE, DLL = os.path.abspath(args.probe), os.path.abspath(args.dll)
    it.BUP, it.SILO = os.path.abspath(args.bup), os.path.abspath(args.silo)
    unittest.main(argv=[sys.argv[0]] + rest)


if __name__ == "__main__":
    main()
