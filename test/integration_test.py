#!/usr/bin/env python3
"""End-to-end tests for bup and bups.

Starts real bups servers on ephemeral ports and drives the real bup
client against them. Every test gets its own temporary HOME directories for
the silo and the client(s), so nothing touches the user's configuration.

On Windows the silos listen on 127.0.0.1 only, so no firewall prompt appears.
Creating symlinks there needs Developer Mode.

usage: integration_test.py --bup build/bup --silo build/bups [-v] [unittest args]
"""

import argparse
import hashlib
import json
import os
import shutil
import socket
import ssl
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

BUP = None
SILO = None
PROTOCOL_VERSION = 4
BIG_SMALL_LIMIT = 64 * 1024  # BUP_SMALL_FILE_MAX: smaller files are never asked for by hash
WINDOWS = os.name == "nt"
MACOS = sys.platform == "darwin"
MAGIC = 0x42555031


# ---------------------------------------------------------------------------
# helpers

def home_env(home):
    """Environment in which `home` is the user's home directory."""
    env = dict(os.environ, HOME=home)
    if WINDOWS:
        env.update(USERPROFILE=home, APPDATA=os.path.join(home, "AppData", "Roaming"),
                   LOCALAPPDATA=os.path.join(home, "AppData", "Local"))
    return env


class Silo:
    """A bups process with its own HOME and root."""

    def __init__(self, base, name="silo", accounts=None):
        self.home = os.path.join(base, name + "_home")
        self.root = os.path.join(base, name + "_root")
        os.makedirs(self.home)
        self.env = home_env(self.home)
        self.name = name
        self.proc = None
        self.port = None
        run([SILO, "init", self.root, "--name", name], env=self.env)
        if WINDOWS:
            cfg_path = os.path.join(self.home, ".bup", "silo.json")
            with open(cfg_path) as f:
                cfg = json.load(f)
            cfg["bind"] = "127.0.0.1"
            with open(cfg_path, "w") as f:
                json.dump(cfg, f)
        for account, password in (accounts or {"JOHN": "pw-john"}).items():
            self.add_user(account, password)

    def add_user(self, account, password):
        run([SILO, "adduser", account, "--password-stdin"], env=self.env, input=password + "\n")

    def start(self, *extra):
        port_file = os.path.join(self.home, "port")
        if os.path.exists(port_file):
            os.unlink(port_file)
        self.log = open(os.path.join(self.home, "silo.out"), "a")
        args = [SILO, "--verbose", "serve", "--port", str(self.port or 0), "--port-file", port_file] + list(extra)
        self.proc = subprocess.Popen(args, env=self.env, stdout=self.log, stderr=subprocess.STDOUT)
        for _ in range(100):
            if os.path.exists(port_file):  # written atomically
                with open(port_file) as f:
                    self.port = int(f.read())
                return self
            if self.proc.poll() is not None:
                raise RuntimeError("bups exited: " + self.output())
            time.sleep(0.05)
        raise RuntimeError("bups did not start")

    def kill(self):
        """Ends the silo abruptly, like a crash (SIGKILL / TerminateProcess)."""
        if self.proc and self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        self.stop()

    def debug_log(self):
        try:
            with open(os.path.join(self.home, ".bup", "debug_bups.log")) as f:
                return f.read()
        except OSError:
            return ""

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.proc = None
        if getattr(self, "log", None):
            self.log.close()
            self.log = None

    def output(self):
        try:
            with open(os.path.join(self.home, "silo.out"), encoding="utf-8", errors="replace") as f:
                return f.read()
        except OSError:
            return ""

    def fingerprint(self):
        return run([SILO, "fingerprint"], env=self.env).stdout.strip()

    def path(self, account, client_path, *rest):
        """Where the silo keeps `client_path` (C:\\x is stored below C\\x)."""
        drive, tail = os.path.splitdrive(client_path)
        return os.path.join(self.root, account, drive.rstrip(":"), tail.lstrip("/\\"), *rest)


class Client:
    """A bup client with its own HOME (~/.bup/config.json)."""

    def __init__(self, base, name="client"):
        self.home = os.path.join(base, name + "_home")
        os.makedirs(self.home)
        self.env = home_env(self.home)

    def bup(self, *args, cwd=None, input=None, check=True):
        return run([BUP] + list(args), env=self.env, cwd=cwd, input=input, check=check)

    def add_silo(self, silo, name="home", account="JOHN", password="pw-john", check=True):
        return self.bup("silo", "add", name, "127.0.0.1:%d" % silo.port, "--account", account,
                        "--password-stdin", "--yes", input=password + "\n", check=check)


def run(args, env=None, cwd=None, input=None, check=True, timeout=120):
    p = subprocess.run(args, env=env, cwd=cwd, input=input, capture_output=True, encoding="utf-8",
                       timeout=timeout)
    if check and p.returncode != 0:
        raise AssertionError("command failed (%d): %s\nstdout:\n%s\nstderr:\n%s"
                             % (p.returncode, " ".join(args), p.stdout, p.stderr))
    return p


def write(path, data, mtime=None):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())
    if mtime is not None:
        os.utime(path, (mtime, mtime))


def read(path):
    with open(path, "rb") as f:
        return f.read()


def listdir(path):
    return sorted(os.listdir(path))


def versions(directory, stem):
    return [n for n in listdir(directory) if n.startswith(stem + ".$")]


# ---------------------------------------------------------------------------
# raw protocol client (for tests the bup CLI cannot express)

def frame(msg_type, payload):
    return struct.pack(">IB", len(payload), msg_type) + payload


def s32(b):
    return struct.pack(">I", len(b)) + b


class RawClient:
    def __init__(self, port):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        raw = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.sock = ctx.wrap_socket(raw)
        self.buf = b""

    def send(self, msg_type, payload):
        self.sock.sendall(frame(msg_type, payload))

    def recv(self):
        while len(self.buf) < 5 or len(self.buf) < 5 + struct.unpack(">I", self.buf[:4])[0]:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("connection closed")
            self.buf += chunk
        n, t = struct.unpack(">IB", self.buf[:5])
        payload = self.buf[5:5 + n]
        self.buf = self.buf[5 + n:]
        return t, payload

    def hello(self, user, password, version=PROTOCOL_VERSION, case_sensitive=False):
        payload = struct.pack(">IIB", MAGIC, version, case_sensitive) + s32(user.encode()) + s32(password.encode()) + s32(b"test")
        self.send(1, payload)
        return self.recv()

    def close(self):
        self.sock.close()


class Relay:
    """Forwards TCP connections to a silo. Clearing `flow` holds back all traffic
    of the connections accepted so far, like a network that silently drops it."""

    def __init__(self, port):
        self.target = port
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        self.flow = threading.Event()
        self.flow.set()
        self.closed = False
        self.socks = []
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                a, _ = self.listener.accept()
            except OSError:
                return
            b = socket.create_connection(("127.0.0.1", self.target))
            self.socks += [a, b]
            for src, dst in ((a, b), (b, a)):
                threading.Thread(target=self._pump, args=(src, dst, self.flow), daemon=True).start()

    def _pump(self, src, dst, flow):
        try:
            while True:
                data = src.recv(65536)
                flow.wait()
                if not data or self.closed:
                    break
                dst.sendall(data)
        except OSError:
            pass
        for s in (src, dst):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def freeze(self):
        """Holds back the current connections for good; new ones work."""
        self.flow.clear()
        self.frozen, self.flow = self.flow, threading.Event()
        self.flow.set()

    def close(self):
        self.closed = True
        self.listener.close()
        for e in (self.flow, getattr(self, "frozen", self.flow)):
            e.set()
        for s in self.socks:
            s.close()


def wait_until(cond, what, timeout=20):
    end = time.monotonic() + timeout
    while not cond():
        if time.monotonic() > end:
            raise AssertionError("timed out waiting for " + what)
        time.sleep(0.02)


def parse_error(payload):
    code = struct.unpack(">I", payload[:4])[0]
    n = struct.unpack(">I", payload[4:8])[0]
    return code, payload[8:8 + n].decode()


# ---------------------------------------------------------------------------

class BupTestCase(unittest.TestCase):
    def setUp(self):
        # Resolved: on macOS the temp directory is behind a symlink.
        self.base = os.path.realpath(tempfile.mkdtemp(prefix="bup_it_", dir=os.environ.get("TMPDIR")))
        self.silos = []
        self.data = os.path.join(self.base, "data")
        os.makedirs(self.data)

    def tearDown(self):
        for s in self.silos:
            s.stop()
        if self._outcome_failed():
            for s in self.silos:
                sys.stderr.write("\n--- %s output ---\n%s" % (s.name, s.output()))
        for root, dirs, files in os.walk(self.base):
            # Windows cannot delete read-only files.
            for d in dirs + (files if WINDOWS else []):
                path = os.path.join(root, d)
                try:
                    if not os.path.islink(path):
                        os.chmod(path, 0o755)
                except OSError:
                    pass
        shutil.rmtree(self.base, ignore_errors=True)

    def _outcome_failed(self):
        outcome = getattr(self, "_outcome", None)
        result = getattr(outcome, "result", None)
        if result is None:
            return False
        return any(t is self for t, _ in result.failures + result.errors)

    def new_silo(self, name="silo", accounts=None, args=()):
        s = Silo(self.base, name, accounts).start(*args)
        self.silos.append(s)
        return s

    def setup_tree(self, silo=None, client_name="client"):
        silo = silo or self.new_silo()
        client = Client(self.base, client_name)
        client.add_silo(silo)
        client.bup("include", "*", cwd=self.data)
        return silo, client


class TestBackup(BupTestCase):
    def test_basic_backup_layout_and_metadata(self):
        silo, client = self.setup_tree()
        write(os.path.join(self.data, "foo.txt"), "hello", mtime=1600000000)
        write(os.path.join(self.data, "projects", "deep", "x.bin"), os.urandom(100000))
        write(os.path.join(self.data, ".hidden"), "dotfile")
        os.makedirs(os.path.join(self.data, "emptydir"))
        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("uploaded", out)
        self.assertIn("backup complete", out)

        dst = silo.path("JOHN", self.data)
        self.assertEqual(read(os.path.join(dst, "foo.txt")), b"hello")
        self.assertEqual(read(os.path.join(dst, ".hidden")), b"dotfile")
        self.assertEqual(read(os.path.join(dst, "projects", "deep", "x.bin")),
                         read(os.path.join(self.data, "projects", "deep", "x.bin")))
        self.assertTrue(os.path.isdir(os.path.join(dst, "emptydir")))
        self.assertFalse(os.path.exists(os.path.join(dst, ".bup")), ".bup must not be backed up")
        st = os.stat(os.path.join(dst, "foo.txt"))
        self.assertEqual(int(st.st_mtime), 1600000000, "modification time preserved")
        self.assertEqual(st.st_mode & 0o222, 0, "backed up files are read-only")

        # Second run: nothing to transfer.
        out = client.bup("backup", cwd=self.data).stdout
        self.assertNotIn("uploaded ", out.replace("uploaded (", ""))
        self.assertIn("unchanged", out)
        self.assertIn("0 uploaded", out)

    def test_unchanged_files_listed_only_with_verbose(self):
        silo, client = self.setup_tree()
        write(os.path.join(self.data, "a.txt"), "a")
        write(os.path.join(self.data, "b.txt"), "b")
        client.bup("backup", cwd=self.data)
        write(os.path.join(self.data, "b.txt"), "bb")
        out = client.bup("backup", cwd=self.data).stdout
        self.assertNotIn("unchanged  ", out)
        self.assertIn("b.txt", out)  # the uploaded file is still listed
        self.assertIn("1 unchanged", out)  # and counted in the summary
        out = client.bup("backup", "--verbose", cwd=self.data).stdout
        self.assertIn("unchanged  " + os.path.join(self.data, "a.txt"), out)
        out = client.bup("--verbose", "backup", cwd=self.data).stdout
        self.assertIn("unchanged  " + os.path.join(self.data, "b.txt"), out)

    def test_modified_file_keeps_previous_version(self):
        silo, client = self.setup_tree()
        f = os.path.join(self.data, "foo.txt")
        write(f, "version 1", mtime=1600000000)
        client.bup("backup", cwd=self.data)
        write(f, "version 2!", mtime=1600000100)
        client.bup("backup", cwd=self.data)
        write(f, "version 3!", mtime=1600000200)  # same size as v2: goes via hash
        client.bup("backup", cwd=self.data)

        dst = silo.path("JOHN", self.data)
        self.assertEqual(read(os.path.join(dst, "foo.txt")), b"version 3!")
        old = versions(dst, "foo")
        self.assertEqual(len(old), 2, old)
        contents = sorted(read(os.path.join(dst, n)) for n in old)
        self.assertEqual(contents, [b"version 1", b"version 2!"])
        for n in old:
            self.assertRegex(n, r"^foo\.\$\d{4}-\d\d-\d\d-\d{6}(-\d+)?\.txt$")

    def test_touch_without_change_creates_no_version(self):
        silo, client = self.setup_tree()
        f = os.path.join(self.data, "foo.txt")
        write(f, "same", mtime=1600000000)
        client.bup("backup", cwd=self.data)
        os.utime(f, (1600009999, 1600009999))
        out = client.bup("backup", "--verbose", cwd=self.data).stdout
        self.assertIn("timestamps updated", out)
        self.assertEqual(versions(silo.path("JOHN", self.data), "foo"), [])

    def test_deleted_files_and_directories_are_archived(self):
        silo, client = self.setup_tree()
        write(os.path.join(self.data, "keep.txt"), "keep")
        write(os.path.join(self.data, "gone.txt"), "gone")
        write(os.path.join(self.data, "somedir", "inner.txt"), "inner")
        client.bup("backup", cwd=self.data)
        os.unlink(os.path.join(self.data, "gone.txt"))
        shutil.rmtree(os.path.join(self.data, "somedir"))
        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("archived", out)

        dst = silo.path("JOHN", self.data)
        names = listdir(dst)
        self.assertIn("keep.txt", names)
        self.assertNotIn("gone.txt", names)
        self.assertNotIn("somedir", names)
        self.assertEqual(len(versions(dst, "gone")), 1)
        dirs = [n for n in names if n.startswith("somedir.$")]
        self.assertEqual(len(dirs), 1)
        self.assertEqual(read(os.path.join(dst, dirs[0], "inner.txt")), b"inner")

        # Recreating the directory starts fresh next to the archived one.
        write(os.path.join(self.data, "somedir", "new.txt"), "new")
        client.bup("backup", cwd=self.data)
        self.assertEqual(listdir(os.path.join(dst, "somedir")), ["new.txt"])

    def test_deduplication_of_copies_and_renames(self):
        silo, client = self.setup_tree()
        payload = os.urandom(200000)
        write(os.path.join(self.data, "a.bin"), payload)
        write(os.path.join(self.data, "copy1.bin"), payload)
        write(os.path.join(self.data, "sub", "copy2.bin"), payload)
        out = client.bup("backup", cwd=self.data).stdout
        self.assertEqual(out.count("uploaded   "), 1, out)
        self.assertEqual(out.count("dedup      "), 2, out)

        # Rename: no content transfer.
        os.rename(os.path.join(self.data, "a.bin"), os.path.join(self.data, "renamed.bin"))
        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("dedup", out)
        self.assertIn("0 uploaded", out)

        dst = silo.path("JOHN", self.data)
        self.assertEqual(read(os.path.join(dst, "renamed.bin")), payload)
        self.assertEqual(len(versions(dst, "a")), 1)  # old name kept as history
        # One content object in the store.
        objects = []
        for r, _, files in os.walk(os.path.join(silo.root, ".bups", "objects")):
            objects += files
        self.assertEqual(len(objects), 1)
        # On hardlink-capable filesystems the copies share one inode.
        inodes = {os.stat(os.path.join(dst, n)).st_ino for n in ["renamed.bin", "copy1.bin"]}
        st = os.stat(os.path.join(dst, "copy1.bin"))
        if st.st_nlink > 1:
            self.assertEqual(len(inodes), 1)

    def test_dedup_across_clients(self):
        silo = self.new_silo(accounts={"JOHN": "pw-john", "MARY": "pw-mary"})
        payload = os.urandom(50000)
        john = Client(self.base, "john")
        john.add_silo(silo)
        mary = Client(self.base, "mary")
        mary.add_silo(silo, account="MARY", password="pw-mary")
        d1 = os.path.join(self.base, "john_data")
        d2 = os.path.join(self.base, "mary_data")
        write(os.path.join(d1, "f.bin"), payload)
        write(os.path.join(d2, "g.bin"), payload)
        john.bup("include", "*", cwd=d1)
        mary.bup("include", "*", cwd=d2)
        john.bup("backup", cwd=d1)
        out = mary.bup("backup", cwd=d2).stdout
        self.assertIn("dedup", out)
        self.assertEqual(read(silo.path("MARY", d2, "g.bin")), payload)

    def test_small_files_batched_and_deduplicated(self):
        # Many small files: sent in batched UPLOAD_SMALL messages without
        # hash round trips, stored in a few group commits, and identical
        # contents stored once.
        silo, client = self.setup_tree()
        contents = {}
        for d in range(4):
            for i in range(100):
                data = ("content %d\n" % (i % 50)).encode()
                write(os.path.join(self.data, "d%d" % d, "f%03d.txt" % i), data)
                contents["d%d/f%03d.txt" % (d, i)] = data
        big = os.urandom(BIG_SMALL_LIMIT + 1000)
        write(os.path.join(self.data, "big.bin"), big)
        write(os.path.join(self.data, "big_copy.bin"), big)
        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("402 files", out)
        for rel, data in contents.items():
            self.assertEqual(read(silo.path("JOHN", self.data, rel)), data, rel)
        self.assertEqual(read(silo.path("JOHN", self.data, "big_copy.bin")), big)
        objects = sum(len(f) for _, _, f in os.walk(os.path.join(silo.root, ".bups", "objects")))
        self.assertEqual(objects, 51)
        log = silo.debug_log()
        self.assertLessEqual(log.count("<- HASHES"), 1)  # only for the large copy
        self.assertLess(log.count("<- UPLOAD_SMALL"), 50)
        self.assertGreater(log.count("<- UPLOAD_SMALL"), 0)
        self.assertLess(log.count("group commit:"), 40)

    def test_silo_killed_during_backup(self):
        # The silo crashes in the middle of a backup. After a restart the next
        # backup completes, and every file on the silo has the right content.
        silo, client = self.setup_tree()
        for d in range(20):
            for i in range(300):
                write(os.path.join(self.data, "d%02d" % d, "f%03d.txt" % i), ("%d/%d " % (d, i)) * (1 + i % 40))
        p = subprocess.Popen([BUP, "backup"], env=client.env, cwd=self.data, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL)
        deadline = time.time() + 60
        while "group commit:" not in silo.debug_log() and p.poll() is None and time.time() < deadline:
            time.sleep(0.01)
        killed_mid_backup = p.poll() is None
        silo.kill()
        p.wait(60)
        if killed_mid_backup:
            self.assertNotEqual(p.returncode, 0)
        silo.start()
        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("backup complete", out)
        for d in range(20):
            for i in range(300):
                rel = os.path.join("d%02d" % d, "f%03d.txt" % i)
                self.assertEqual(read(silo.path("JOHN", self.data, rel)), (("%d/%d " % (d, i)) * (1 + i % 40)).encode())
        self.assertEqual(listdir(os.path.join(silo.root, ".bups", "tmp")), [])

    def test_large_file(self):
        silo, client = self.setup_tree()
        big = os.path.join(self.data, "big.dat")
        h = hashlib.sha256()
        with open(big, "wb") as f:
            for _ in range(40):
                chunk = os.urandom(1 << 20)
                h.update(chunk)
                f.write(chunk)
        client.bup("backup", cwd=self.data)
        with open(silo.path("JOHN", self.data, "big.dat"), "rb") as f:
            self.assertEqual(hashlib.sha256(f.read()).hexdigest(), h.hexdigest())

    def test_many_files_pipelined(self):
        silo, client = self.setup_tree()
        for d in range(30):
            for i in range(20):
                write(os.path.join(self.data, "d%02d" % d, "f%02d.txt" % i), "file %d %d\n" % (d, i))
        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("600 files: 600 uploaded", out)
        self.assertEqual(read(silo.path("JOHN", self.data, "d29", "f19.txt")), b"file 29 19\n")
        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("0 uploaded", out)
        self.assertIn("600 unchanged", out)

    def test_special_names(self):
        silo, client = self.setup_tree()
        names = ["with space.txt", "ünïcödé ✓.txt", "日本語.txt", "emoji 😀.txt", "a.$2020-01-01-000000.txt"]
        if not WINDOWS:
            names += ["tab\there", "new\nline"]
        for n in names:
            write(os.path.join(self.data, n), n)
        client.bup("backup", cwd=self.data)
        dst = silo.path("JOHN", self.data)
        for n in names:
            self.assertEqual(read(os.path.join(dst, n)), n.encode())
        # Persisted journal handles them too: restart, nothing re-sent.
        silo.stop()
        silo.start()
        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("0 uploaded", out)

    def test_type_change_file_to_directory(self):
        silo, client = self.setup_tree()
        p = os.path.join(self.data, "thing")
        write(p, "i am a file")
        client.bup("backup", cwd=self.data)
        os.unlink(p)
        write(os.path.join(p, "child.txt"), "now a dir")
        client.bup("backup", cwd=self.data)
        dst = silo.path("JOHN", self.data)
        self.assertEqual(read(os.path.join(dst, "thing", "child.txt")), b"now a dir")
        self.assertEqual(len(versions(dst, "thing")), 1)

    def test_backup_subdirectory_only(self):
        silo, client = self.setup_tree()
        write(os.path.join(self.data, "top.txt"), "top")
        write(os.path.join(self.data, "sub", "s.txt"), "s")
        client.bup("backup", cwd=self.data)
        os.unlink(os.path.join(self.data, "top.txt"))
        write(os.path.join(self.data, "sub", "s2.txt"), "s2")
        client.bup("backup", os.path.join(self.data, "sub"))
        dst = silo.path("JOHN", self.data)
        # Only the subtree was compared: top.txt stays current.
        self.assertIn("top.txt", listdir(dst))
        self.assertIn("s2.txt", listdir(os.path.join(dst, "sub")))

    def test_restart_keeps_index(self):
        silo, client = self.setup_tree()
        for i in range(10):
            write(os.path.join(self.data, "f%d" % i), "content %d" % i)
        client.bup("backup", cwd=self.data)
        silo.stop()
        silo.start()
        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("10 unchanged", out)


class TestRules(BupTestCase):
    def test_global_and_local_ignores(self):
        silo, client = self.setup_tree()
        client.bup("ignore", "--global", "*.pdb")
        client.bup("ignore", "build/", "*.tmp", cwd=self.data)
        write(os.path.join(self.data, "a.txt"), "a")
        write(os.path.join(self.data, "a.pdb"), "pdb")
        write(os.path.join(self.data, "x.tmp"), "tmp")
        write(os.path.join(self.data, "build", "out.o"), "o")
        write(os.path.join(self.data, "src", "build.txt"), "file named build is fine")
        # Nested config overrides the global ignore and adds its own.
        nested = os.path.join(self.data, "symbols")
        write(os.path.join(nested, "keep.pdb"), "keep")
        write(os.path.join(nested, "notes.txt"), "notes")
        client.bup("ignore", "!*.pdb", "*.txt", cwd=nested)
        client.bup("backup", cwd=self.data)

        dst = silo.path("JOHN", self.data)
        self.assertEqual(listdir(dst), ["a.txt", "src", "symbols"])
        self.assertEqual(listdir(os.path.join(dst, "symbols")), ["keep.pdb"])
        self.assertEqual(listdir(os.path.join(dst, "src")), ["build.txt"])

    def test_include_patterns(self):
        silo = self.new_silo()
        client = Client(self.base)
        client.add_silo(silo)
        client.bup("include", "docs", "*.md", cwd=self.data)
        write(os.path.join(self.data, "docs", "deep", "x.bin"), "x")
        write(os.path.join(self.data, "readme.md"), "md")
        write(os.path.join(self.data, "other.txt"), "no")
        client.bup("backup", cwd=self.data)
        dst = silo.path("JOHN", self.data)
        self.assertTrue(os.path.exists(os.path.join(dst, "docs", "deep", "x.bin")))
        self.assertTrue(os.path.exists(os.path.join(dst, "readme.md")))
        self.assertFalse(os.path.exists(os.path.join(dst, "other.txt")))

    def test_newly_ignored_file_moves_to_history(self):
        silo, client = self.setup_tree()
        write(os.path.join(self.data, "secret.key"), "k")
        client.bup("backup", cwd=self.data)
        client.bup("ignore", "*.key", cwd=self.data)
        client.bup("backup", cwd=self.data)
        dst = silo.path("JOHN", self.data)
        self.assertNotIn("secret.key", listdir(dst))
        self.assertEqual(len(versions(dst, "secret")), 1)

    @unittest.skipUnless(WINDOWS, "Windows only")
    def test_hidden_files_left_out(self):
        silo, client = self.setup_tree()
        write(os.path.join(self.data, "a.txt"), "a")
        write(os.path.join(self.data, ".dotfile"), "a name alone does not hide a file on Windows")
        write(os.path.join(self.data, "h.txt"), "h")
        write(os.path.join(self.data, "hdir", "inside.txt"), "not hidden itself")
        write(os.path.join(self.data, "nested", "h2.txt"), "h2")
        for p in ("h.txt", "hdir", os.path.join("nested", "h2.txt")):
            run(["attrib", "+h", os.path.join(self.data, p)])
        client.bup("backup", cwd=self.data)
        dst = silo.path("JOHN", self.data)
        self.assertEqual(listdir(dst), [".dotfile", "a.txt", "h.txt", "hdir", "nested"])

        def set_hidden(directory, value):
            path = os.path.join(directory, ".bup", "config.json")
            cfg = json.loads(read(path)) if os.path.exists(path) else {}
            cfg["back_up_hidden"] = value
            write(path, json.dumps(cfg))

        set_hidden(self.data, False)
        client.bup("ignore", "*.tmp", cwd=self.data)  # rewriting the config keeps the setting
        client.bup("backup", cwd=self.data)
        self.assertFalse(os.path.exists(os.path.join(dst, "h.txt")))
        self.assertFalse(os.path.exists(os.path.join(dst, "hdir")))
        self.assertFalse(os.path.exists(os.path.join(dst, "nested", "h2.txt")))
        self.assertTrue(os.path.exists(os.path.join(dst, "a.txt")))
        self.assertTrue(os.path.exists(os.path.join(dst, ".dotfile")))
        set_hidden(os.path.join(self.data, "nested"), True)
        client.bup("backup", cwd=self.data)
        self.assertEqual(read(os.path.join(dst, "nested", "h2.txt")), b"h2")
        self.assertFalse(os.path.exists(os.path.join(dst, "h.txt")))

    def test_not_in_tree(self):
        silo = self.new_silo()
        client = Client(self.base)
        client.add_silo(silo)
        p = client.bup("backup", cwd=self.data, check=False)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("not inside a backup tree", p.stderr)

    def test_config_files(self):
        silo, client = self.setup_tree()
        client.bup("ignore", "*.pdb", cwd=self.data)
        with open(os.path.join(self.data, ".bup", "config.json")) as f:
            cfg = json.load(f)
        self.assertEqual(cfg["include"], ["*"])
        self.assertEqual(cfg["ignore"], ["*.pdb"])
        with open(os.path.join(client.home, ".bup", "config.json")) as f:
            gcfg = json.load(f)
        self.assertIn(self.data, gcfg["roots"])
        # Files with secrets are accessible to their owner only.
        for path in [os.path.join(client.home, ".bup", "config.json"), os.path.join(silo.home, ".bup", "silo.json"),
                     os.path.join(silo.home, ".bup", "silo_key.pem")]:
            if not WINDOWS:
                self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)
            elif not path.endswith("silo.json"):  # rewritten by this test
                acl = run(["powershell", "-NoProfile", "-Command",
                           "(Get-Acl -LiteralPath '%s').Sddl" % path]).stdout.strip()
                dacl = acl[acl.index("D:"):]
                self.assertTrue(dacl.startswith("D:P"), acl)  # nothing inherited
                self.assertEqual(dacl.count("(A;"), 3, acl)   # SYSTEM, administrators, the user
                for sid in (";WD)", ";BU)", ";AU)"):  # Everyone, Users, Authenticated Users
                    self.assertNotIn(sid, dacl)


class TestFileTypes(BupTestCase):
    def test_symlinks(self):
        silo, client = self.setup_tree()
        outside = os.path.join(self.base, "outside")
        write(os.path.join(outside, "ext.txt"), "external content")
        os.makedirs(os.path.join(outside, "extdir"))
        write(os.path.join(self.data, "target.txt"), "t")
        os.symlink("target.txt", os.path.join(self.data, "rel_link"))
        os.symlink(os.path.join(self.data, "target.txt"), os.path.join(self.data, "abs_link"))
        os.symlink(os.path.join(outside, "ext.txt"), os.path.join(self.data, "out_link"))
        os.symlink(os.path.join(outside, "extdir"), os.path.join(self.data, "out_dir_link"), target_is_directory=True)
        os.makedirs(os.path.join(self.data, "realdir"))
        os.symlink("realdir", os.path.join(self.data, "in_dir_link"), target_is_directory=True)
        write(os.path.join(self.data, "realdir", "inner.txt"), "inner")
        os.symlink(os.path.join("realdir", "inner.txt"), os.path.join(self.data, "deep_link"))
        os.symlink("nowhere", os.path.join(self.data, "dangling"))
        client.bup("backup", cwd=self.data)

        dst = silo.path("JOHN", self.data)
        self.assertEqual(os.readlink(os.path.join(dst, "rel_link")), "target.txt")
        self.assertEqual(os.readlink(os.path.join(dst, "abs_link")), "target.txt")  # made relative
        self.assertEqual(read(os.path.join(dst, "abs_link")), b"t")
        self.assertFalse(os.path.islink(os.path.join(dst, "out_link")))  # deep copied
        self.assertEqual(read(os.path.join(dst, "out_link")), b"external content")
        self.assertFalse(os.path.lexists(os.path.join(dst, "out_dir_link")))  # not followed
        self.assertEqual(os.readlink(os.path.join(dst, "in_dir_link")), "realdir")
        self.assertEqual(read(os.path.join(dst, "in_dir_link", "inner.txt")), b"inner")
        self.assertEqual(read(os.path.join(dst, "deep_link")), b"inner")
        self.assertEqual(os.readlink(os.path.join(dst, "dangling")), "nowhere")

        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("0 uploaded", out)

    @unittest.skipUnless(WINDOWS, "Windows only")
    def test_windows_junctions_and_sparse_files_skipped(self):
        silo, client = self.setup_tree()
        outside = os.path.join(self.base, "outside")
        write(os.path.join(outside, "x.txt"), "x")
        run(["cmd", "/c", "mklink", "/J", os.path.join(self.data, "junction"), outside])
        sparse = os.path.join(self.data, "sparse")
        write(sparse, b"\1" * (1 << 20))
        run(["fsutil", "sparse", "setflag", sparse])
        run(["fsutil", "sparse", "setrange", sparse, "0", str(1 << 20)])  # punch a hole
        full = os.path.join(self.data, "flagged_but_full")  # sparse attribute, but no holes
        write(full, b"\1" * 200000)
        run(["fsutil", "sparse", "setflag", full])
        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("not following mount point", out)
        self.assertIn("skipping sparse file", out)
        self.assertEqual(listdir(silo.path("JOHN", self.data)), ["flagged_but_full"])

    @unittest.skipUnless(WINDOWS, "Windows only")
    def test_windows_metadata_case_and_long_paths(self):
        silo, client = self.setup_tree()
        src = os.path.join(self.data, "Doc.txt")
        write(src, "doc")
        hidden = os.path.join(self.data, "hidden.txt")
        write(hidden, "h")
        run(["attrib", "+h", "+r", hidden])
        deep = "\\\\?\\" + os.path.join(self.data, *["d" * 60] * 5)  # beyond MAX_PATH
        os.makedirs(deep)
        write(os.path.join(deep, "deep.txt"), "deep")
        client.bup("backup", cwd=self.data)
        dst = silo.path("JOHN", self.data)
        self.assertEqual(os.stat(os.path.join(dst, "Doc.txt")).st_ctime_ns, os.stat(src).st_ctime_ns,
                         "creation time preserved")
        self.assertEqual(read(os.path.join(dst, "hidden.txt")), b"h")
        self.assertEqual(read("\\\\?\\" + os.path.join(dst, *["d" * 60] * 5, "deep.txt")), b"deep")
        # However the directory is spelled, it is the same tree on the silo.
        out = client.bup("backup", self.data.upper().replace("\\", "/")).stdout
        self.assertIn("0 uploaded", out)
        self.assertIn("0 archived", out)
        self.assertIn("3 unchanged", out)
        # Files kept open by other programs do not get lost: reported, others proceed.
        write(os.path.join(self.data, "new.txt"), "new")
        lock = subprocess.Popen(["powershell", "-NoProfile", "-Command",
                                 "$f=[IO.File]::Open('%s','Create','ReadWrite','None'); 'ready'; [Console]::In.ReadLine()"
                                 % os.path.join(self.data, "locked.txt")],
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        try:
            self.assertEqual(lock.stdout.readline().strip(), "ready")
            p = client.bup("backup", cwd=self.data, check=False)
        finally:
            lock.communicate("\n")
        self.assertEqual(p.returncode, 1, p.stdout)
        self.assertRegex(p.stdout, "FAILED .*locked.txt")
        self.assertEqual(read(os.path.join(dst, "new.txt")), b"new")

    @unittest.skipUnless(MACOS, "macOS only")
    def test_mac_metadata_and_case(self):
        silo, client = self.setup_tree()
        src = os.path.join(self.data, "Caf\u00e9.txt")
        write(src, "doc", mtime=1500000000)  # moves the creation time back too
        client.bup("backup", cwd=self.data)
        dst = silo.path("JOHN", self.data)
        self.assertEqual(os.stat(os.path.join(dst, "Caf\u00e9.txt")).st_birthtime, os.stat(src).st_birthtime)
        # However the directory is spelled, it is the same tree on the silo.
        out = client.bup("backup", self.data.upper()).stdout
        self.assertIn("0 uploaded", out)
        self.assertIn("0 archived", out)
        self.assertIn("1 unchanged", out)
        # Rules ignore case and how accents are stored, like the file system.
        client.bup("ignore", "CAFE\u0301.*", cwd=self.data)
        self.assertIn("1 archived", client.bup("backup", cwd=self.data).stdout)

    @unittest.skipUnless(MACOS, "macOS only")
    def test_mac_mounted_volume_not_followed(self):
        silo, client = self.setup_tree()
        write(os.path.join(self.data, "a.txt"), "a")
        mnt = os.path.join(self.data, "mnt")
        os.makedirs(mnt)
        image = os.path.join(self.base, "volume.dmg")
        run(["hdiutil", "create", "-size", "10m", "-fs", "HFS+", "-volname", "bup_test", image])
        run(["hdiutil", "attach", image, "-mountpoint", mnt, "-nobrowse"])
        try:
            write(os.path.join(mnt, "on_volume.txt"), "v")
            # Also when the tree is reached through a symlink.
            link = os.path.join(self.base, "link")
            os.symlink(self.base, link)
            for path in (self.data, os.path.join(link, "data")):
                out = client.bup("backup", path).stdout
                self.assertIn("not following mount point", out)
                self.assertFalse(os.path.exists(silo.path("JOHN", path, "mnt", "on_volume.txt")))
        finally:
            run(["hdiutil", "detach", "-force", mnt])

    @unittest.skipIf(WINDOWS, "FIFOs and Unix sockets")
    def test_special_files_skipped(self):
        silo, client = self.setup_tree()
        os.mkfifo(os.path.join(self.data, "fifo"))
        with open(os.path.join(self.data, "sparse"), "wb") as f:
            f.truncate(10 << 20)  # all hole
        sock = socket.socket(socket.AF_UNIX)
        sock.bind(os.path.join(self.data, "sock"))
        write(os.path.join(self.data, "normal"), "n")
        out = client.bup("backup", cwd=self.data).stdout
        sock.close()
        self.assertIn("skipped", out)
        self.assertEqual(listdir(silo.path("JOHN", self.data)), ["normal"])


class TestSilosAndSecurity(BupTestCase):
    def test_wrong_password_rejected(self):
        silo = self.new_silo()
        client = Client(self.base)
        p = client.add_silo(silo, password="wrong", check=False)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("login failed", p.stderr)
        p = client.add_silo(silo, account="NOBODY", check=False)
        self.assertNotEqual(p.returncode, 0)

    def test_fingerprint_pinning(self):
        silo = self.new_silo()
        client = Client(self.base)
        p = client.bup("silo", "add", "home", "127.0.0.1:%d" % silo.port, "--account", "JOHN",
                       "--password-stdin", "--fingerprint", "SHA256:" + "00" * 32, input="pw-john\n", check=False)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("mismatch", p.stderr)
        client.bup("silo", "add", "home", "127.0.0.1:%d" % silo.port, "--account", "JOHN",
                   "--password-stdin", "--fingerprint", silo.fingerprint(), input="pw-john\n")
        client.bup("include", "*", cwd=self.data)
        write(os.path.join(self.data, "x"), "x")

        # The silo's certificate is replaced: the client refuses to talk to it.
        silo.stop()
        os.unlink(os.path.join(silo.home, ".bup", "silo_cert.pem"))
        os.unlink(os.path.join(silo.home, ".bup", "silo_key.pem"))
        silo.start()
        p = client.bup("backup", cwd=self.data, check=False)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("fingerprint mismatch", p.stdout)

    def test_protocol_version_mismatch(self):
        silo = self.new_silo()
        c = RawClient(silo.port)
        t, payload = c.hello("JOHN", "pw-john", version=PROTOCOL_VERSION + 1)
        self.assertEqual(t, 3)  # ERROR
        code, msg = parse_error(payload)
        self.assertEqual(code, 2)
        self.assertIn("upgrade the silo", msg)
        c.close()

    def test_case_sensitivity(self):
        silo = self.new_silo()
        # Clients with case insensitive file names (Windows, macOS) can use any silo.
        c = RawClient(silo.port)
        self.assertEqual(c.hello("JOHN", "pw-john", case_sensitive=False)[0], 2)  # HELLO_OK
        c.close()
        # The others need a silo that can tell "Foo" and "foo" apart.
        silo_is_sensitive = not os.path.exists(os.path.join(silo.root, ".BUPS"))
        c = RawClient(silo.port)
        t, payload = c.hello("JOHN", "pw-john", case_sensitive=True)
        if silo_is_sensitive:
            self.assertEqual(t, 2)
        else:
            self.assertEqual(t, 3)
            self.assertEqual(parse_error(payload), (4, "This silo runs on a case insensitive filesystem and this "
                                                       "client has a case sensitive filesystem."))
        c.close()

    def test_client_cannot_escape_its_account(self):
        silo = self.new_silo()
        c = RawClient(silo.port)
        self.assertEqual(c.hello("JOHN", "pw-john")[0], 2)
        # DIR_LIST for "/../../etc": rejected as a protocol error.
        payload = struct.pack(">I", 1) + s32(b"/../../outside") + struct.pack(">qI", 0, 0)
        c.send(10, payload)
        t, payload = c.recv()
        self.assertEqual(t, 3)
        c.close()
        self.assertFalse(os.path.exists(os.path.join(silo.root, "..", "outside")))
        # A ".." entry name inside a listing is rejected individually.
        c = RawClient(silo.port)
        c.hello("JOHN", "pw-john")
        entry = struct.pack(">B", 2) + s32(b"..") + struct.pack(">Qqq", 0, 0, 0) + s32(b"")
        c.send(10, struct.pack(">I", 1) + s32(b"/x") + struct.pack(">qI", 0, 1) + entry)
        t, payload = c.recv()
        self.assertEqual(t, 11)
        self.assertEqual(payload[-1], 6)  # ACT_REJECTED
        c.close()

    def test_client_cannot_overwrite_or_delete(self):
        """Whatever the client sends, existing content is only ever renamed, never lost."""
        silo, client = self.setup_tree()
        write(os.path.join(self.data, "doc.txt"), "precious")
        client.bup("backup", cwd=self.data)
        # Simulate ransomware: encrypt + delete everything, then back up.
        write(os.path.join(self.data, "doc.txt"), "ENCRYPTED!")
        client.bup("backup", cwd=self.data)
        os.unlink(os.path.join(self.data, "doc.txt"))
        client.bup("backup", cwd=self.data)
        dst = silo.path("JOHN", self.data)
        contents = sorted(read(os.path.join(dst, n)) for n in listdir(dst))
        self.assertEqual(contents, [b"ENCRYPTED!", b"precious"])

    def test_multiple_silos_and_one_down(self):
        a = self.new_silo("silo_a")
        b = self.new_silo("silo_b")
        client = Client(self.base)
        client.add_silo(a, name="A")
        client.add_silo(b, name="B")
        client.bup("include", "*", cwd=self.data)
        write(os.path.join(self.data, "f.txt"), "mirrored")
        out = client.bup("backup", cwd=self.data).stdout
        self.assertIn("[A] backup complete", out)
        self.assertIn("[B] backup complete", out)
        self.assertEqual(read(a.path("JOHN", self.data, "f.txt")), b"mirrored")
        self.assertEqual(read(b.path("JOHN", self.data, "f.txt")), b"mirrored")

        b.stop()
        write(os.path.join(self.data, "g.txt"), "only on A")
        p = client.bup("backup", cwd=self.data, check=False)
        self.assertEqual(p.returncode, 1)
        self.assertIn("[A] backup complete", p.stdout)
        self.assertIn("[B] BACKUP FAILED", p.stdout)
        self.assertEqual(read(a.path("JOHN", self.data, "g.txt")), b"only on A")

        out = client.bup("backup", "--silo", "A", cwd=self.data).stdout
        self.assertNotIn("[B]", out)

        st = client.bup("status", cwd=self.data, check=False)
        self.assertIn("Silo 'A': last successful backup", st.stdout)
        self.assertIn("FAILED", st.stdout)

    def test_concurrent_clients(self):
        silo = self.new_silo(accounts={"PC%d" % i: "pw%d" % i for i in range(4)})
        clients = []
        for i in range(4):
            c = Client(self.base, "pc%d" % i)
            c.add_silo(silo, account="PC%d" % i, password="pw%d" % i)
            d = os.path.join(self.base, "pc%d_data" % i)
            for j in range(40):
                write(os.path.join(d, "f%d.txt" % j), "shared %d" % (j % 7) if j % 2 else os.urandom(5000))
            c.bup("include", "*", cwd=d)
            clients.append((c, d))
        results = [None] * 4

        def go(i):
            c, d = clients[i]
            results[i] = c.bup("backup", cwd=d, check=False)

        threads = [threading.Thread(target=go, args=(i,)) for i in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        for i, r in enumerate(results):
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            c, d = clients[i]
            for j in range(40):
                self.assertEqual(read(silo.path("PC%d" % i, d, "f%d.txt" % j)), read(os.path.join(d, "f%d.txt" % j)))

    def test_silo_admin_commands(self):
        silo = self.new_silo()
        out = run([SILO, "users"], env=silo.env).stdout
        self.assertEqual(out.split(), ["JOHN"])
        run([SILO, "deluser", "JOHN"], env=silo.env)
        client = Client(self.base)
        p = client.add_silo(silo, check=False)
        self.assertNotEqual(p.returncode, 0)  # takes effect without restart


    def test_sync_keeps_the_session_open(self):
        silo = self.new_silo()
        c = RawClient(silo.port)
        self.assertEqual(c.hello("JOHN", "pw-john")[0], 2)
        for i in range(2):  # two "trees" in one session
            name = b"/tree%d" % i
            c.send(10, struct.pack(">I", i + 1) + s32(name) + struct.pack(">qI", 1600000000 * 10**9, 0))
            self.assertEqual(c.recv()[0], 11)  # DIR_RESULT
            c.send(32, b"")
            self.assertEqual(c.recv(), (33, b""))  # SYNC_OK
            # Directory times are in place as soon as SYNC is answered.
            st = os.stat(os.path.join(silo.root, "JOHN", "tree%d" % i))
            self.assertEqual(int(st.st_mtime), 1600000000)
        c.send(30, b"")
        self.assertEqual(c.recv()[0], 31)  # BYE_OK
        c.close()

    def between_trees(self, action, silo_args=()):
        """Backs up two trees to silos A and B, and calls action(a, relay) when A
        is done with the first tree while B still works on it. Returns A and the
        output. A is reached through `relay`."""
        a = self.new_silo("silo_a", args=silo_args)
        b = self.new_silo("silo_b")
        relay_a, relay_b = Relay(a.port), Relay(b.port)
        self.addCleanup(relay_a.close)
        self.addCleanup(relay_b.close)
        client = Client(self.base)
        for name, silo, relay in (("A", a, relay_a), ("B", b, relay_b)):
            client.bup("silo", "add", name, "127.0.0.1:%d" % relay.port, "--account", "JOHN",
                       "--password-stdin", "--yes", input="pw-john\n")
        trees = [os.path.join(self.base, t) for t in ("tree1", "tree2")]
        for t in trees:
            write(os.path.join(t, "f.txt"), "content of " + os.path.basename(t))
            client.bup("include", "*", cwd=t)
        logins, syncs = a.output().count("logged in"), a.debug_log().count("<- SYNC")
        relay_b.flow.clear()  # B now hangs in the TLS handshake
        result = []
        th = threading.Thread(target=lambda: result.append(client.bup("--verbose", "backup", "--all", check=False)))
        th.start()
        try:
            wait_until(lambda: a.debug_log().count("<- SYNC") > syncs, "the first tree on A", 10)
            time.sleep(0.3)  # let the answer reach the client
            action(a, relay_a)
        finally:
            relay_b.flow.set()
            th.join()
        p = result[0]
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        for silo in (a, b):
            for t in trees:
                self.assertEqual(read(silo.path("JOHN", t, "f.txt")), read(os.path.join(t, "f.txt")))
        self.assertEqual(p.stdout.count("[B] connected"), 1, p.stdout)
        self.assertEqual(p.stdout.count("[A] backup complete"), 2, p.stdout)
        return p.stdout, a.output().count("logged in") - logins

    def test_connection_reused_for_all_trees(self):
        out, logins = self.between_trees(lambda a, relay: None)
        self.assertEqual(out.count("[A] connected"), 1, out)
        self.assertEqual(logins, 1)

    def test_silo_restarted_between_trees(self):
        def restart(a, relay):
            a.stop()
            a.start()
        out, logins = self.between_trees(restart)
        self.assertEqual(out.count("[A] connected"), 2, out)
        self.assertEqual(logins, 2)

    def test_idle_timeout_between_trees(self):
        out, logins = self.between_trees(
            lambda a, relay: wait_until(lambda: "idle timeout" in a.output(), "the idle timeout", 8),
            silo_args=("--idle-timeout", "1"))
        self.assertEqual(out.count("[A] connected"), 2, out)
        self.assertEqual(logins, 2)

    def test_connection_silently_lost_between_trees(self):
        out, logins = self.between_trees(lambda a, relay: relay.freeze())
        self.assertEqual(out.count("[A] connected"), 2, out)
        self.assertEqual(logins, 2)

    def test_failed_tree_does_not_affect_the_next(self):
        """A tree with a broken configuration fails; the session goes on with the next."""
        silo = self.new_silo()
        client = Client(self.base)
        client.add_silo(silo)
        trees = [os.path.join(self.base, t) for t in ("tree1", "tree2", "tree3")]
        for t in trees:
            write(os.path.join(t, "f.txt"), os.path.basename(t))
            client.bup("include", "*", cwd=t)
        write(os.path.join(trees[1], ".bup", "config.json"), "{ not json")
        logins = silo.output().count("logged in")
        p = client.bup("backup", "--all", check=False)
        self.assertEqual(p.returncode, 1, p.stdout + p.stderr)
        self.assertEqual(p.stdout.count("backup complete"), 2, p.stdout)
        self.assertEqual(silo.output().count("logged in") - logins, 1)
        self.assertEqual(read(silo.path("JOHN", trees[2], "f.txt")), b"tree3")


class TestStatusAndCli(BupTestCase):
    def test_status(self):
        silo, client = self.setup_tree()
        write(os.path.join(self.data, "a.txt"), "a")
        st = client.bup("status", cwd=self.data, check=False)
        self.assertIn("never backed up", st.stdout)
        client.bup("backup", cwd=self.data)
        st = client.bup("status", cwd=self.data)
        self.assertIn("Up to date", st.stdout)
        self.assertIn("last successful backup", st.stdout)
        time.sleep(0.05)
        write(os.path.join(self.data, "b.txt"), "b")
        st = client.bup("status", cwd=self.data, check=False)
        self.assertEqual(st.returncode, 3)
        self.assertIn("b.txt", st.stdout)
        self.assertNotIn("a.txt", st.stdout)
        with open(os.path.join(self.data, ".bup", "bup.log")) as f:
            log = f.read()
        self.assertIn('"ok":true', log)

    def test_backup_all(self):
        silo = self.new_silo()
        client = Client(self.base)
        client.add_silo(silo)
        d1 = os.path.join(self.base, "tree1")
        d2 = os.path.join(self.base, "tree2")
        write(os.path.join(d1, "x"), "1")
        write(os.path.join(d2, "y"), "2")
        nested = os.path.join(d1, "nested")
        write(os.path.join(nested, "z"), "3")
        client.bup("include", "*", cwd=d1)
        client.bup("include", "*", cwd=d2)
        client.bup("include", "*", cwd=nested)
        out = client.bup("backup", "--all").stdout
        self.assertEqual(out.count("Scanning"), 2, out)  # nested tree covered by tree1
        self.assertEqual(read(silo.path("JOHN", d1, "nested", "z")), b"3")
        self.assertEqual(read(silo.path("JOHN", d2, "y")), b"2")
        roots = client.bup("roots").stdout.split()
        self.assertEqual(sorted(roots), sorted([d1, d2, nested]))

    def test_verbose_logs(self):
        silo, client = self.setup_tree()
        write(os.path.join(self.data, "a.txt"), "a")
        client.bup("--verbose", "backup", cwd=self.data)
        self.assertTrue(os.path.getsize(os.path.join(client.home, ".bup", "debug_bup.log")) > 0)
        self.assertTrue(os.path.getsize(os.path.join(silo.home, ".bup", "debug_bups.log")) > 0)

    def test_silo_list_test_remove(self):
        silo, client = self.setup_tree()
        self.assertIn("home", client.bup("silo", "list").stdout)
        self.assertIn("ok", client.bup("silo", "test").stdout)
        client.bup("silo", "remove", "home")
        p = client.bup("backup", cwd=self.data, check=False)
        self.assertIn("no silos configured", p.stderr)

    def test_version_flags(self):
        self.assertIn("protocol %d" % PROTOCOL_VERSION, run([BUP, "--version"]).stdout)
        self.assertIn("protocol %d" % PROTOCOL_VERSION, run([SILO, "--version"]).stdout)


def main():
    global BUP, SILO
    ap = argparse.ArgumentParser()
    ap.add_argument("--bup", required=True)
    ap.add_argument("--silo", required=True)
    args, rest = ap.parse_known_args()
    BUP = os.path.abspath(args.bup)
    SILO = os.path.abspath(args.silo)
    unittest.main(argv=[sys.argv[0]] + rest)


if __name__ == "__main__":
    main()
