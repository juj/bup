#!/usr/bin/env python3
"""End-to-end tests for bup_ui on Windows.

bup_ui runs on a separate, invisible desktop, so the tests neither show
windows nor touch the real taskbar. A fake taskbar there receives the tray
icon the way Explorer does (WM_COPYDATA), and the tests click the icon, its
menu and the controls of the settings window with window messages. The effects
are checked on a real bups silo. Needs only the Python standard library.

usage: ui_test_win.py --ui build/bup_ui.exe --bup build/bup.exe --silo build/bups.exe [-v]
                      [--screenshots DIR]
"""

import argparse
import ctypes
import json
import os
import struct
import subprocess
import sys
import threading
import time
import unittest
import uuid
from ctypes import wintypes as wt

import integration_test as it

UI = None
SCREENSHOTS = None

u32 = ctypes.WinDLL("user32", use_last_error=True)
k32 = ctypes.WinDLL("kernel32", use_last_error=True)
LRESULT = ctypes.c_ssize_t
WNDPROC = ctypes.WINFUNCTYPE(LRESULT, wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM)
ENUMPROC = ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)

for name, res, args in [
        ("CreateDesktopW", wt.HANDLE, [wt.LPCWSTR, wt.LPCWSTR, ctypes.c_void_p, wt.DWORD, wt.DWORD, ctypes.c_void_p]),
        ("DefWindowProcW", LRESULT, [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM]),
        ("CreateWindowExW", wt.HWND, [wt.DWORD, wt.LPCWSTR, wt.LPCWSTR, wt.DWORD] + [ctypes.c_int] * 4 +
         [wt.HWND, wt.HMENU, wt.HINSTANCE, ctypes.c_void_p]),
        ("SendMessageTimeoutW", LRESULT, [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM, wt.UINT, wt.UINT,
                                          ctypes.POINTER(ctypes.c_size_t)]),
        ("PostMessageW", wt.BOOL, [wt.HWND, wt.UINT, wt.WPARAM, wt.LPARAM]),
        ("FindWindowW", wt.HWND, [wt.LPCWSTR, wt.LPCWSTR]),
        ("EnumWindows", wt.BOOL, [ENUMPROC, wt.LPARAM]),
        ("EnumChildWindows", wt.BOOL, [wt.HWND, ENUMPROC, wt.LPARAM]),
        ("GetWindowThreadProcessId", wt.DWORD, [wt.HWND, ctypes.POINTER(wt.DWORD)]),
        ("GetClassNameW", ctypes.c_int, [wt.HWND, wt.LPWSTR, ctypes.c_int]),
        ("IsWindowVisible", wt.BOOL, [wt.HWND]),
        ("IsWindowEnabled", wt.BOOL, [wt.HWND]),
        ("GetDlgCtrlID", ctypes.c_int, [wt.HWND]),
        ("GetParent", wt.HWND, [wt.HWND]),
        ("GetMenuItemCount", ctypes.c_int, [wt.HMENU]),
        ("GetMenuStringW", ctypes.c_int, [wt.HMENU, wt.UINT, wt.LPWSTR, ctypes.c_int, wt.UINT]),
        ("GetMenuState", wt.UINT, [wt.HMENU, wt.UINT, wt.UINT]),
        ("RegisterWindowMessageW", wt.UINT, [wt.LPCWSTR]),
        ("GetWindowRect", wt.BOOL, [wt.HWND, ctypes.POINTER(wt.RECT)]),
        ("DestroyWindow", wt.BOOL, [wt.HWND])]:
    f = getattr(u32, name)
    f.restype, f.argtypes = res, args

WM_COPYDATA, WM_COMMAND, WM_CLOSE, WM_KEYDOWN = 0x4A, 0x111, 0x10, 0x100
WM_GETTEXT, WM_GETTEXTLENGTH, WM_SETTEXT = 0x0D, 0x0E, 0x0C
BM_CLICK, BM_GETCHECK = 0xF5, 0xF0
NIM_ADD, NIM_MODIFY, NIM_DELETE = 0, 1, 2
MN_GETHMENU, MN_SELECTITEM = 0x1E1, 0x1E5
WM_CONTEXTMENU, NIN_SELECT = 0x7B, 0x400
TDM_CLICK_BUTTON, TDM_CLICK_VERIFICATION = 0x400 + 102, 0x400 + 113
LVM_GETITEMCOUNT = 0x1004
IDOK, IDCANCEL, IDCLOSE = 1, 2, 8

# Control ids in src/ui/win/panel.cpp.
(TABS, BACKUP_NOW, CANCEL_BACKUP, LOG, SILO_LIST, SILO_ADD, SILO_EDIT, SILO_TEST, SILO_REMOVE, TREE_LIST, TREE_ADD,
 TREE_EDIT, TREE_OPEN, TREE_REMOVE, GLOBAL_IGNORE, OVERLAYS, SCHED_ENABLED, SCHED_INTERVAL, SCHED_IDLE,
 AUTOSTART) = range(1000, 1020)


def send(hwnd, msg, w=0, l=0, timeout=10000):
    res = ctypes.c_size_t()
    if not u32.SendMessageTimeoutW(hwnd, msg, w, l, 2, timeout, ctypes.byref(res)):
        raise AssertionError("window %s does not respond to message %#x" % (hwnd, msg))
    return ctypes.c_ssize_t(res.value).value


def text(hwnd):
    buf = ctypes.create_unicode_buffer(send(hwnd, WM_GETTEXTLENGTH) + 1)
    send(hwnd, WM_GETTEXT, len(buf), ctypes.addressof(buf))
    return buf.value.replace("\r\n", "\n")


def set_text(hwnd, s):
    buf = ctypes.create_unicode_buffer(s.replace("\n", "\r\n"))
    send(hwnd, WM_SETTEXT, 0, ctypes.addressof(buf))


def class_name(hwnd):
    buf = ctypes.create_unicode_buffer(256)
    u32.GetClassNameW(hwnd, buf, 256)
    return buf.value


def children(hwnd):
    out = []
    u32.EnumChildWindows(hwnd, ENUMPROC(lambda h, _: out.append(h) or True), 0)
    return out


def child(hwnd, cid):
    for h in children(hwnd):
        if u32.GetDlgCtrlID(h) == cid:
            return h
    raise AssertionError("no control %d" % cid)


class GUITHREADINFO(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("flags", wt.DWORD)] + \
               [(n, wt.HWND) for n in ("active", "focus", "capture", "menu_owner", "move_size", "caret")] + \
               [("caret_rect", wt.RECT)]


def gui_state(hwnd):
    """Active window and keyboard focus of the thread that owns `hwnd`."""
    g = GUITHREADINFO(cb=ctypes.sizeof(GUITHREADINFO))
    u32.GetGUIThreadInfo(u32.GetWindowThreadProcessId(hwnd, None), ctypes.byref(g))
    return g


def wait_for(cond, timeout=20, what="condition"):
    end = time.time() + timeout
    while time.time() < end:
        v = cond()
        if v:
            return v
        time.sleep(0.03)
    raise AssertionError("timed out waiting for " + what)


class Taskbar:
    """The window that Shell_NotifyIcon talks to, with its own thread."""

    class WNDCLASS(ctypes.Structure):
        _fields_ = [("style", wt.UINT), ("proc", WNDPROC), ("cls_extra", ctypes.c_int), ("wnd_extra", ctypes.c_int),
                    ("inst", wt.HINSTANCE), ("icon", wt.HANDLE), ("cursor", wt.HANDLE), ("brush", wt.HANDLE),
                    ("menu", wt.LPCWSTR), ("name", wt.LPCWSTR)]

    class COPYDATA(ctypes.Structure):
        _fields_ = [("kind", ctypes.c_size_t), ("size", wt.DWORD), ("data", ctypes.c_void_p)]

    def __init__(self):
        self.icons = {}    # owner window -> {"callback", "tip", "icon"}
        self.adds = 0
        self.proc = WNDPROC(self._proc)
        ready = threading.Event()
        self.thread = threading.Thread(target=self._run, args=(ready,), daemon=True)
        self.thread.start()
        ready.wait(10)

    def _run(self, ready):
        cls = "Shell_TrayWnd"
        wc = self.WNDCLASS(proc=self.proc, name=cls)
        u32.UnregisterClassW(cls, None)
        u32.RegisterClassW(ctypes.byref(wc))
        self.hwnd = u32.CreateWindowExW(0, cls, "", 0, 0, 0, 0, 0, None, None, None, None)
        ready.set()
        msg = wt.MSG()
        while u32.GetMessageW(ctypes.byref(msg), None, 0, 0) > 0:
            u32.DispatchMessageW(ctypes.byref(msg))

    def _proc(self, hwnd, msg, w, l):
        if msg == WM_COPYDATA:
            cd = self.COPYDATA.from_address(l)
            if cd.kind == 1 and cd.size >= 24 + 256:
                raw = ctypes.string_at(cd.data, cd.size)
                # signature, message; NOTIFYICONDATA with 32-bit handles
                _, action, _, owner, uid, flags, callback, icon = struct.unpack_from("<8I", raw)
                if action == NIM_DELETE:
                    return 1 if self.icons.pop(owner, None) else 0
                if action != NIM_ADD and owner not in self.icons:
                    return 0
                if action in (NIM_ADD, NIM_MODIFY):
                    self.adds += action == NIM_ADD
                    tip = raw[32:32 + 256].decode("utf-16-le").split("\0")[0]
                    self.icons[owner] = dict(uid=uid, callback=callback, icon=icon, tip=tip)
                return 1
        if msg == WM_CLOSE:
            u32.DestroyWindow(hwnd)
            u32.PostQuitMessage(0)
            return 0
        return u32.DefWindowProcW(hwnd, msg, w, l)

    def close(self):
        u32.PostMessageW(self.hwnd, WM_CLOSE, 0, 0)
        self.thread.join(5)


class STARTUPINFO(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("reserved", wt.LPWSTR), ("desktop", wt.LPWSTR), ("title", wt.LPWSTR)] + \
               [(n, wt.DWORD) for n in ("x", "y", "xs", "ys", "xc", "yc", "fill", "flags")] + \
               [("show", wt.WORD), ("cb2", wt.WORD), ("res2", ctypes.c_void_p)] + \
               [(n, wt.HANDLE) for n in ("stdin", "stdout", "stderr")]


class PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [("process", wt.HANDLE), ("thread", wt.HANDLE), ("pid", wt.DWORD), ("tid", wt.DWORD)]


def rerun_on_private_desktop():
    """Runs this script again on a new desktop; everything it starts then runs there too."""
    name = "bup_test_%d" % os.getpid()
    desktop = u32.CreateDesktopW(name, None, None, 0, 0x10000000, None)
    if not desktop:
        raise ctypes.WinError(ctypes.get_last_error())
    si, pi = STARTUPINFO(), PROCESS_INFORMATION()
    si.cb, si.desktop, si.flags = ctypes.sizeof(si), name, 0x100  # STARTF_USESTDHANDLES
    k32.GetStdHandle.restype = wt.HANDLE
    for field, n in (("stdin", -10), ("stdout", -11), ("stderr", -12)):
        h = k32.GetStdHandle(n)
        k32.SetHandleInformation(wt.HANDLE(h), 1, 1)
        setattr(si, field, h)
    sys.stdout.flush()
    cmd = ctypes.create_unicode_buffer(subprocess.list2cmdline([sys.executable] + sys.argv + ["--on-desktop", name]))
    if not k32.CreateProcessW(None, cmd, None, None, True, 0, None, None, ctypes.byref(si), ctypes.byref(pi)):
        raise ctypes.WinError(ctypes.get_last_error())
    k32.WaitForSingleObject(wt.HANDLE(pi.process), 0xFFFFFFFF)
    code = wt.DWORD()
    k32.GetExitCodeProcess(wt.HANDLE(pi.process), ctypes.byref(code))
    return code.value


def current_desktop():
    u32.GetThreadDesktop.restype = wt.HANDLE
    buf = ctypes.create_unicode_buffer(256)
    u32.GetUserObjectInformationW(wt.HANDLE(u32.GetThreadDesktop(k32.GetCurrentThreadId())), 2, buf, 512, None)
    return buf.value


class UiTestCase(it.BupTestCase):
    def setUp(self):
        super().setUp()
        self.ui = None
        self.taskbar = Taskbar()

    def tearDown(self):
        if self.ui and self.ui.poll() is None:
            self.ui.kill()
            self.ui.wait()
        if self._outcome_failed() and getattr(self, "client", None):
            sys.stderr.write("\n--- bup_ui debug log ---\n" + self.debug_log())
        self.taskbar.close()
        super().tearDown()

    # -- setup ---------------------------------------------------------------------

    def make_client(self, schedule):
        silo = self.new_silo()
        client = it.Client(self.base)
        client.add_silo(silo)
        it.write(os.path.join(self.data, "notes.txt"), "remember the milk\n")
        it.write(os.path.join(self.data, "sub", "photo.jpg"), b"\xff\xd8" + os.urandom(5000))
        client.bup("include", "*", cwd=self.data)
        self.client = client
        cfg = self.config()
        cfg["schedule"] = schedule
        with open(self.config_path(), "w") as f:
            json.dump(cfg, f, indent=2)
        return silo, client

    def config_path(self):
        return os.path.join(self.client.home, ".bup", "config.json")

    def config(self):
        for attempt in range(20):
            try:
                with open(self.config_path(), encoding="utf-8") as f:
                    return json.load(f)
            except PermissionError:  # bup_ui is replacing the file right now
                time.sleep(0.02)
        self.fail("cannot read the configuration")

    def ui_env(self, client, tick_ms=200):
        return dict(client.env, BUP_UI_TICK_MS=str(tick_ms))

    def start_ui(self, client, *args, tick_ms=200):
        with open(os.path.join(self.base, "bup_ui.out"), "a") as out:
            self.ui = subprocess.Popen([UI, "--verbose", "--background"] + list(args),
                                       env=self.ui_env(client, tick_ms), stdout=out, stderr=subprocess.STDOUT)
        wait_for(lambda: self.taskbar.icons, what="tray icon")
        return self.ui

    def debug_log(self):
        try:
            with open(os.path.join(self.client.home, ".bup", "debug_bup_ui.log"), encoding="utf-8") as f:
                return f.read()
        except OSError:
            return ""

    def backed_up(self, silo, *name):
        return os.path.exists(silo.path("JOHN", self.data, *name))

    # -- tray icon and menu -----------------------------------------------------------

    def tray(self):
        (hwnd, icon), = self.taskbar.icons.items()
        return hwnd, icon

    def tray_event(self, event):
        hwnd, icon = self.tray()
        u32.PostMessageW(hwnd, icon["callback"], 100 | 100 << 16, event | icon["uid"] << 16)

    def with_menu(self, fn):
        """Opens the tray menu, calls fn(window, items) and closes the menu."""
        self.tray_event(WM_CONTEXTMENU)
        win = wait_for(lambda: [h for h in self.windows("#32768") if u32.IsWindowVisible(h)], what="menu")[0]
        menu = send(win, MN_GETHMENU)
        items = []
        for i in range(u32.GetMenuItemCount(menu)):
            buf = ctypes.create_unicode_buffer(500)
            u32.GetMenuStringW(menu, i, buf, 500, 0x400)
            state = u32.GetMenuState(menu, i, 0x400)
            items.append(("----" if state & 0x800 else buf.value.replace("&&", "&"), not state & 3))
        owner = self.tray()[0]
        try:
            return fn(win, items)
        finally:
            if self.ui.poll() is None:
                if u32.IsWindowVisible(win):
                    u32.PostMessageW(owner, WM_KEYDOWN, 0x1B, 0)
                wait_for(lambda: not u32.IsWindowVisible(win), what="menu to close")

    def menu(self):
        return self.with_menu(lambda win, items: items)

    def labels(self):
        return [label for label, _ in self.menu()]

    def click(self, label):
        def choose(win, items):
            self.assertIn((label, True), items)
            send(win, MN_SELECTITEM, [l for l, _ in items].index(label))
            u32.PostMessageW(self.tray()[0], WM_KEYDOWN, 0x0D, 0)
            wait_for(lambda: self.ui.poll() is not None or not u32.IsWindowVisible(win), what="menu to close")
        self.with_menu(choose)

    # -- windows ------------------------------------------------------------------------

    def windows(self, cls=None, title=None):
        """Top-level windows of bup_ui."""
        out = []

        def each(h, _):
            pid = wt.DWORD()
            u32.GetWindowThreadProcessId(h, ctypes.byref(pid))
            if pid.value == self.ui.pid and (cls is None or class_name(h) == cls):
                out.append(h)
            return True
        u32.EnumWindows(ENUMPROC(each), 0)

        def matches(h):
            try:
                return u32.IsWindowVisible(h) and text(h) == title
            except AssertionError:
                if u32.IsWindow(wt.HWND(h)):
                    raise
                return False  # closed just now
        return [h for h in out if title is None or matches(h)]

    def wait_window(self, title, cls=None):
        return wait_for(lambda: self.windows(cls, title), what="window '%s'" % title)[0]

    def open_panel(self):
        self.tray_event(NIN_SELECT)
        self.win = self.wait_window("bup backup", "bup_ui_form")
        return self.win

    def press(self, hwnd, cid):
        """Clicks a button without waiting: it may open a dialog."""
        b = child(hwnd, cid)
        self.assertTrue(u32.IsWindowEnabled(b), "button %d is disabled" % cid)
        u32.PostMessageW(b, BM_CLICK, 0, 0)

    def answer_message(self, contains, button, verify=None):
        """Finds a message box by its text and presses a button."""
        box = self.wait_window("bup backup", "#32770")
        # The texts of a task dialog are only reachable through accessibility.
        wait_for(lambda: contains in self.all_texts(box), 5, "'%s' in message box: %s" % (contains, self.all_texts(box)))
        if verify is not None:
            send(box, TDM_CLICK_VERIFICATION, verify, 0)
        u32.PostMessageW(box, TDM_CLICK_BUTTON, button, 0)
        wait_for(lambda: not u32.IsWindowVisible(box), what="message box to close")

    def all_texts(self, box):
        return "\n".join(accessible_names(box))

    def edits(self, dlg):
        return [h for h in children(dlg) if class_name(h) == "Edit"]


class VARIANT(ctypes.Structure):
    _fields_ = [("vt", ctypes.c_ushort), ("reserved", ctypes.c_ushort * 3), ("val", ctypes.c_void_p),
                ("pad", ctypes.c_void_p)]


IID_IACCESSIBLE = (ctypes.c_byte * 16).from_buffer_copy(uuid.UUID("618736e0-3c3d-11cf-810c-00aa00389b71").bytes_le)


def accessible_names(hwnd):
    """Names of all accessible objects in a window. Calls IAccessible through its vtable."""
    ctypes.windll.ole32.CoInitialize(None)
    oleacc = ctypes.windll.oleacc
    names = []

    def method(obj, index, *args):
        vtbl = ctypes.cast(ctypes.cast(obj, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
        return ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, *[type(a) if not hasattr(a, "_obj") else ctypes.c_void_p
                                                                    for a in args])(vtbl[index])(obj, *args)

    def add_name(obj, child_id):
        s = ctypes.c_void_p()
        if method(obj, 10, VARIANT(vt=3, val=child_id), ctypes.byref(s)) == 0 and s:  # get_accName
            names.append(ctypes.wstring_at(s))
            ctypes.windll.oleaut32.SysFreeString(s)

    def visit(obj, depth):
        add_name(obj, 0)
        count = ctypes.c_long()
        method(obj, 8, ctypes.byref(count))  # get_accChildCount
        if depth > 8 or not 0 < count.value < 200:
            return
        kids, got = (VARIANT * count.value)(), ctypes.c_long()
        oleacc.AccessibleChildren(obj, 0, count, kids, ctypes.byref(got))
        for k in kids[:got.value]:
            if k.vt == 3:
                add_name(obj, k.val or 0)
            elif k.vt == 9 and k.val:  # IDispatch
                acc = ctypes.c_void_p()
                if method(ctypes.c_void_p(k.val), 0, ctypes.byref(IID_IACCESSIBLE), ctypes.byref(acc)) == 0:
                    visit(acc, depth + 1)
                    method(acc, 2)
                method(ctypes.c_void_p(k.val), 2)

    acc = ctypes.c_void_p()
    if oleacc.AccessibleObjectFromWindow(wt.HWND(hwnd), 0xFFFFFFFC, ctypes.byref(IID_IACCESSIBLE), ctypes.byref(acc)) == 0:
        visit(acc, 0)
        method(acc, 2)
    return names


class TestTray(UiTestCase):
    def test_icon_and_menu(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        wait_for(lambda: self.tray()[1]["tip"].startswith("bup backup\nSilo home: Not backed up yet"), what="tooltip")
        self.assertTrue(self.tray()[1]["icon"])
        items = self.menu()
        labels = [l for l, _ in items]
        self.assertEqual(labels[0], "Silo home: Not backed up yet")
        self.assertIn("1 directory tree selected for backup", labels)
        self.assertIn("Automatic backups are turned off", labels)
        for action in ["Open", "Silos...", "Backup schedule...", "Backup now", "Quit"]:
            self.assertIn((action, True), items)
        self.assertFalse(items[0][1])  # status lines are not clickable
        self.assertFalse(self.backed_up(silo, "notes.txt"))  # schedule is off

    def test_backup_now_from_menu(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        icon_before = self.tray()[1]["icon"]
        self.click("Backup now")
        wait_for(lambda: self.backed_up(silo, "notes.txt") and self.backed_up(silo, "sub", "photo.jpg"),
                 what="files on the silo")
        wait_for(lambda: "Last successful backup" in self.tray()[1]["tip"], what="tooltip")
        self.assertTrue(self.labels()[0].startswith("Silo home: Last successful backup"))
        self.assertNotEqual(self.tray()[1]["icon"], icon_before)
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
        wait_for(lambda: "Last backup failed" in self.tray()[1]["tip"], what="failure in tooltip")
        time.sleep(1.5)
        # Retried after retry_minutes, not on every tick.
        self.assertEqual(self.debug_log().count("starting scheduled backup"), 1)

    def test_quit_from_menu(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.click("Quit")
        self.assertEqual(self.ui.wait(10), 0)
        self.assertFalse(self.taskbar.icons)  # removed, not left behind

    def test_icon_returns_after_explorer_restart(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.taskbar.close()
        self.taskbar = Taskbar()
        # Explorer broadcasts this once its new taskbar is ready.
        u32.PostMessageW(0xFFFF, u32.RegisterWindowMessageW("TaskbarCreated"), 0, 0)
        wait_for(lambda: self.taskbar.icons, what="icon in the new taskbar")
        self.assertIn("Open", self.labels())

    def test_started_before_explorer(self):
        self.taskbar.close()
        silo, client = self.make_client({"enabled": False})
        self.ui = subprocess.Popen([UI, "--verbose", "--background"], env=self.ui_env(client))
        time.sleep(1)
        self.taskbar = Taskbar()
        wait_for(lambda: self.taskbar.icons, what="icon in the late taskbar")

    def test_activate_opens_window_and_single_instance(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        win = self.open_panel()
        send(win, WM_CLOSE)
        self.assertFalse(u32.IsWindowVisible(win))
        self.assertIsNone(self.ui.poll())  # keeps running in the tray
        # A second start hands over to the running instance and exits.
        p = subprocess.run([UI, "--verbose"], env=self.ui_env(client), capture_output=True, text=True, timeout=20)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertTrue(u32.IsWindowVisible(win))
        self.assertIsNone(self.ui.poll())
        self.assertEqual(self.taskbar.adds, 1)

    def test_config_changes_picked_up(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        other = os.path.join(self.base, "other")
        it.write(os.path.join(other, "x.txt"), "x")
        client.bup("include", "*", cwd=other)
        wait_for(lambda: "2 directory trees" in self.tray()[1]["tip"], what="second tree")
        client.bup("silo", "remove", "home")
        wait_for(lambda: "No silos configured" in self.tray()[1]["tip"], what="silo removal")
        self.assertIn(("Backup now", False), self.menu())

    def test_install_and_uninstall(self):
        client = it.Client(self.base)
        env = self.ui_env(client)
        p = subprocess.run([UI, "--install"], env=env, capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("start at login", p.stdout)
        programs = os.path.join(env["APPDATA"], "Microsoft", "Windows", "Start Menu", "Programs")
        autostart = os.path.join(programs, "Startup", "bup backup.lnk")
        launcher = os.path.join(programs, "bup backup.lnk")
        link = it.read(autostart)
        self.assertIn("--background".encode("utf-16-le"), link)
        self.assertIn(os.path.basename(UI).encode("utf-16-le"), link)
        self.assertNotIn("--background".encode("utf-16-le"), it.read(launcher))
        subprocess.run([UI, "--uninstall"], env=env, check=True, capture_output=True)
        self.assertFalse(os.path.exists(autostart))
        self.assertFalse(os.path.exists(launcher))


class TestWindow(UiTestCase):
    def test_backup_from_window_shows_progress(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        win = self.open_panel()
        self.press(win, BACKUP_NOW)
        log = child(win, LOG)
        wait_for(lambda: "Backup finished successfully" in text(log), what="activity log")
        self.assertIn("notes.txt", text(log))
        # The keyboard focus went to "Cancel backup" and back.
        wait_for(lambda: gui_state(win).focus == child(win, BACKUP_NOW), what="focus on the button")
        self.assertTrue(self.backed_up(silo, "notes.txt"))
        status = "\n".join(text(h) for h in children(win) if class_name(h) == "Static")
        self.assertIn("Silo home: Last successful backup", status)

    def test_add_silo_dialog(self):
        silo, client = self.make_client({"enabled": False})
        second = self.new_silo("second")
        self.start_ui(client)
        win = self.open_panel()
        self.press(win, SILO_ADD)
        dlg = self.wait_window("Add silo")
        self.assertFalse(u32.IsWindowEnabled(win))  # modal
        name, host, port, account, password = self.edits(dlg)
        self.assertEqual(text(port), "47474")

        def message():
            return "\n".join(text(h) for h in children(dlg) if class_name(h) == "Static")
        self.press(dlg, IDOK)
        wait_for(lambda: "Give the silo a name." in message(), what="validation message")
        for h, s in [(name, "home"), (host, "127.0.0.1"), (port, str(second.port)), (account, "JOHN"),
                     (password, "wrong")]:
            set_text(h, s)
        self.press(dlg, IDOK)
        wait_for(lambda: "already exists" in message(), what="duplicate name message")
        set_text(name, "second")
        self.press(dlg, IDOK)
        self.answer_message(second.fingerprint(), IDCANCEL)
        wait_for(lambda: "Silo not trusted." in message(), what="refusal")
        self.press(dlg, IDOK)
        self.answer_message("Trust this silo?", IDOK)
        wait_for(lambda: "Login failed" in message(), what="login failure")
        self.assertEqual(len(self.config()["silos"]), 1)
        set_text(password, "pw-john")
        self.press(dlg, IDOK)
        self.answer_message("Trust this silo?", IDOK)
        wait_for(lambda: not self.windows(title="Add silo"), what="dialog to close")
        silos = self.config()["silos"]
        self.assertEqual([s["name"] for s in silos], ["home", "second"])
        self.assertEqual(send(child(win, SILO_LIST), LVM_GETITEMCOUNT), 2)
        self.assertTrue(u32.IsWindowEnabled(win))
        self.press(win, BACKUP_NOW)
        wait_for(lambda: self.backed_up(silo, "notes.txt") and self.backed_up(second, "notes.txt"),
                 what="backup on both silos")

    def test_rules_ignore_patterns_and_schedule(self):
        silo, client = self.make_client({"enabled": True, "interval_hours": 24, "idle_minutes": 240})
        self.start_ui(client)
        win = self.open_panel()
        self.press(win, GLOBAL_IGNORE)
        dlg = self.wait_window("Global ignore patterns")
        editor, = self.edits(dlg)
        set_text(editor, "*.tmp\n\n# comment\n  build/  ")
        self.press(dlg, IDOK)
        wait_for(lambda: self.config().get("global_ignore") == ["*.tmp", "build/"], what="saved patterns")
        wait_for(lambda: u32.IsWindowEnabled(win), what="dialog to close")
        wait_for(lambda: gui_state(win).active == win, what="main window to become active again")

        set_text(child(win, SCHED_INTERVAL), "12")
        set_text(child(win, SCHED_IDLE), "999")
        # Saved after a pause, and corrected to the allowed range.
        wait_for(lambda: self.config()["schedule"]["interval_hours"] == 12, what="saved interval")
        self.assertEqual(self.config()["schedule"]["idle_minutes"], 240)
        wait_for(lambda: text(child(win, SCHED_IDLE)) == "240", what="corrected number")
        self.press(win, SCHED_ENABLED)
        wait_for(lambda: not self.config()["schedule"]["enabled"], what="schedule turned off")
        self.assertFalse(u32.IsWindowEnabled(child(win, SCHED_INTERVAL)))
        self.press(win, AUTOSTART)
        startup = os.path.join(client.env["APPDATA"], "Microsoft", "Windows", "Start Menu", "Programs", "Startup")
        wait_for(lambda: os.path.exists(os.path.join(startup, "bup backup.lnk")), what="startup shortcut")

        # Backup rules of the (only) tree.
        send(child(win, TREE_LIST), WM_KEYDOWN, 0x28, 0)  # Down selects the first row
        self.press(win, TREE_EDIT)
        dlg = self.wait_window("Backup rules")
        include, ignore = self.edits(dlg)
        self.assertEqual(text(include), "*")
        set_text(ignore, "*.jpg")
        hidden, = [h for h in children(dlg) if text(h) == "Back up &hidden files"]
        self.assertEqual(send(hidden, BM_GETCHECK), 1)
        send(hidden, BM_CLICK)
        self.press(dlg, IDOK)
        wait_for(lambda: u32.IsWindowEnabled(win), what="dialog to close")
        with open(os.path.join(self.data, ".bup", "config.json")) as f:
            self.assertIs(json.load(f)["back_up_hidden"], False)
        self.press(win, TREE_EDIT)
        dlg = self.wait_window("Backup rules")
        hidden, = [h for h in children(dlg) if text(h) == "Back up &hidden files"]
        self.assertEqual(send(hidden, BM_GETCHECK), 0)
        self.press(dlg, IDCANCEL)
        wait_for(lambda: u32.IsWindowEnabled(win), what="dialog to close")
        self.press(win, BACKUP_NOW)
        wait_for(lambda: self.backed_up(silo, "notes.txt"), what="backup")
        wait_for(lambda: "Backup finished" in text(child(win, LOG)), what="end of backup")
        self.assertFalse(self.backed_up(silo, "sub", "photo.jpg"))

    def test_remove_tree_and_silo(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        win = self.open_panel()
        send(child(win, TREE_LIST), WM_KEYDOWN, 0x28, 0)
        self.press(win, TREE_REMOVE)
        self.answer_message("Stop backing up this folder?", IDCANCEL)
        self.assertEqual(len(self.config()["roots"]), 1)
        self.press(win, TREE_REMOVE)
        self.answer_message(self.data, IDOK, verify=1)
        wait_for(lambda: self.config()["roots"] == [], what="tree removal")
        wait_for(lambda: not os.path.exists(os.path.join(self.data, ".bup", "config.json")), what="rule removal")
        self.assertTrue(os.path.exists(os.path.join(self.data, "notes.txt")))
        send(child(win, SILO_LIST), WM_KEYDOWN, 0x28, 0)
        self.press(win, SILO_TEST)
        self.answer_message("Connection to 'home' works", IDCLOSE)
        self.press(win, SILO_REMOVE)
        self.answer_message("Remove silo 'home'?", IDOK)
        wait_for(lambda: self.config()["silos"] == [], what="silo removal")

    def test_quit_with_open_dialog(self):
        silo, client = self.make_client({"enabled": False})
        self.start_ui(client)
        self.press(self.open_panel(), SILO_ADD)
        self.wait_window("Add silo")
        self.click("Quit")
        self.assertEqual(self.ui.wait(10), 0)

    def test_screenshots(self):
        silo, client = self.make_client({"enabled": False})
        client.bup("backup", cwd=self.data)
        out = SCREENSHOTS or os.path.join(self.base, "shots")
        p = subprocess.run([UI, "--screenshot", out], env=self.ui_env(client), capture_output=True, text=True, timeout=30)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        for tab in ("status", "silos", "trees", "schedule"):
            png = it.read(os.path.join(out, "panel_%s.png" % tab))
            w, h = struct.unpack(">II", png[16:24])
            self.assertGreaterEqual((w, h), (640, 420))
            self.assertGreater(len(png), 5000, "blank screenshot")


def main():
    global UI, SCREENSHOTS
    ap = argparse.ArgumentParser()
    ap.add_argument("--ui", required=True)
    ap.add_argument("--bup", required=True)
    ap.add_argument("--silo", required=True)
    ap.add_argument("--screenshots")
    ap.add_argument("--on-desktop", help=argparse.SUPPRESS)
    args, rest = ap.parse_known_args()
    UI = os.path.abspath(args.ui)
    it.BUP, it.SILO = os.path.abspath(args.bup), os.path.abspath(args.silo)
    SCREENSHOTS = args.screenshots and os.path.abspath(args.screenshots)
    if not args.on_desktop:
        sys.exit(rerun_on_private_desktop())
    if current_desktop() != args.on_desktop:
        sys.exit("not on the private desktop; refusing to open windows on '%s'" % current_desktop())
    unittest.main(argv=[sys.argv[0]] + rest)


if __name__ == "__main__":
    main()
