# bup — personal networked backup

`bup` continuously backs up selected directory trees from client machines to
one or more **silos** (machines running `bups`). Silos keep every version
of every file as plain, read-only files that you can browse without bup.
See [REQUIREMENTS.md](REQUIREMENTS.md) for the full specification.

This repository contains, for Linux, Windows 10 or newer, and macOS:

| Program | Role |
|---------|------|
| `bups`  | silo server daemon plus administration commands |
| `bup`   | command line client: choose what to back up, run backups, show status |
| `bup_ui` | backup daemon with a tray icon and a settings window (GTK 3 / Win32 / Cocoa) |
| `bup_overlay.dll` | Windows only: shows the backup state on file icons in Explorer |
| `bup_finder` | macOS only: the same for the Finder; `bup_ui` installs it |

## Building

### Linux

Requirements on Ubuntu 24.04:

```sh
sudo apt install g++ cmake ninja-build libssl-dev nlohmann-json3-dev
sudo apt install libgtk-3-dev xvfb   # for bup_ui and its tests; skipped when missing
```

```sh
cmake -S . -B build -G Ninja
ninja -C build                 # -> build/bup, build/bups, build/bup_ui
cd build && ctest --output-on-failure
```

### Windows

Requirements: Visual Studio 2019 or newer with the C++ workload, Git, and
Python 3 for the tests. In any command prompt:

```bat
tools\build_windows.cmd
cd build && ctest -j4 --output-on-failure
```

The first run downloads [vcpkg](https://github.com/microsoft/vcpkg) into
`build-vcpkg\` and builds OpenSSL and nlohmann-json with it (some minutes; set
`VCPKG_ROOT` to use an existing vcpkg). Everything is linked statically: the
programs in `build\` run on their own, without DLLs. The tests create
symlinks, which needs Developer Mode.

### macOS

Requirements: the Xcode command line tools (`xcode-select --install`), CMake,
and Python 3 for the tests.

```sh
tools/build_macos.sh           # -> build/bup, build/bups, build/bup_ui
cd build && ctest -j4 --output-on-failure
```

Like on Windows, the first run downloads vcpkg into `build-vcpkg/` and builds
OpenSSL and nlohmann-json with it, linked statically. With Homebrew, this works
too: `brew install cmake ninja openssl@3 nlohmann-json`, then the two commands
from the Linux section.

## Quick start

On the silo machine:

```sh
bups init /srv/bup --name homesilo  # writes ~/.bup/silo.json and a TLS certificate
bups adduser JOHN                   # one account per client machine (asks for a password)
bups serve                          # listens on port 47474
bups fingerprint                    # note this to verify the silo from clients
```

On each client:

```sh
bup silo add home nas.lan               # pins the silo certificate, tests the login
cd ~/projects
bup include '*'                         # back up everything in this tree
bup ignore 'build/' '*.o'               # ...except these
bup ignore --global '*.pdb'             # ...and these, in every tree
bup backup                              # back up the current tree now
bup backup --all                        # back up every tree registered with 'bup include'
bup status                              # last backup per silo, files changed since
```

To run the silo as a service on Linux, create `/etc/systemd/system/bups.service`:

```ini
[Unit]
Description=bup backup silo
After=network-online.target

[Service]
User=bup
ExecStart=/usr/local/bin/bups serve
Restart=on-failure

[Install]
WantedBy=multi-user.target
```

### On Windows

The commands are the same. Differences to know about:

* Quote patterns with double quotes: `bup include "*"`. In `cmd`, single
  quotes are ordinary characters.
* `~/.bup` is `%USERPROFILE%\.bup`.
* A Windows client can back up to a silo on Windows or Linux. A Linux client
  cannot use a silo on Windows: `Foo` and `foo` can be two files on Linux, but
  not on a case insensitive filesystem.
* On a Linux silo, a file or folder whose name only changed in case is a new
  one: the old spelling is archived as deleted, and no content is sent again.
  Linux limits names to 255 bytes, so very long names in non-Latin scripts
  are reported as failed there.
* The first `bups serve` makes Windows Firewall ask whether to accept
  connections; allow private networks. To run the silo at startup, create a
  task in Task Scheduler that runs `bups.exe serve` "whether user is logged on
  or not", as the user who ran `bups init`.
* Files that another program has open for exclusive access cannot be read.
  They are reported as failed, and the next backup tries them again.

### On macOS

* **Names:** upper and lower case are the same, and so are the two ways to
  store an accented character, as on APFS. A Mac client can back up to any
  silo; a Linux client cannot use a silo on a Mac. This also applies to
  volumes formatted as case sensitive.
* **Privacy permissions:** macOS asks before a program reads Desktop,
  Documents, Downloads or external volumes, and silently refuses folders such as
  Mail and Photos. Allow *bup backup* under System Settings > Privacy &
  Security > Full Disk Access, or your terminal program when you use `bup`
  there. Folders that cannot be read are reported as skipped.
* **Local network:** macOS also asks whether *bup backup* may find devices on
  the local network. Without that permission, silos at home cannot be reached
  ("No route to host").
* **Not backed up:** files that exist only in iCloud Drive (reading would
  download them), and extended attributes such as Finder tags and resource
  forks. `bup ignore --global .DS_Store` leaves out the Finder's view settings.
* **Silo:** uses APFS clones, so identical files share their space. APFS has no
  compression that applies to a whole folder. To run the silo at startup, create
  `/Library/LaunchDaemons/bups.plist` and load it with
  `sudo launchctl bootstrap system /Library/LaunchDaemons/bups.plist`:

```xml
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>bups</string>
  <key>UserName</key><string>john</string>
  <key>EnvironmentVariables</key><dict><key>HOME</key><string>/Users/john</string></dict>
  <key>ProgramArguments</key><array><string>/usr/local/bin/bups</string><string>serve</string></array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
</dict></plist>
```

`bup backup` lists only the files it uploads, deduplicates or archives; add
`--verbose` to also list unchanged files. With `--verbose`, either program also
writes a debug log to `~/.bup/debug_bup.log`
or `~/.bup/debug_bups.log`. Run `bup --help` or `bups --help` for the
full list of commands.

## The tray daemon: bup_ui

`bup_ui` keeps backups running in the background and shows their state as a
tray icon. Run `bup_ui --install` once to add it to the applications menu and
start it at login. On Debian's GNOME this also installs a small GNOME Shell
extension that shows the icon; log out and back in once to load it.
`--uninstall` removes all of it.

* **Tray icon:** green ✓ means every silo has a recent backup. Blue ↑ means
  a backup is running. Orange ! means a backup is overdue or was never made.
  Red ! means the last backup failed. Grey means nothing is set up yet.
* **Menu:** the first lines show each silo's state, for example
  "Silo home: Last successful backup 2026-12-21 12:00". Next come how many
  trees are selected for backup and when the next backup runs, or that one
  is in progress. Below them are *Open*, *Silos…*, *Backup schedule…*,
  *Backup now* (or *Cancel backup* during a run) and *Quit*.
* **Window:** has four tabs. *Status* shows the silos and live backup output.
  *Silos* adds and edits silos; a new silo shows its certificate
  fingerprint for confirmation, then tests the login. *Backup trees* adds
  folders, edits their include/ignore rules and the global ignore list.
  *Schedule* sets automatic backups, the interval, idle detection and
  starting at login. Closing the window keeps bup running in the tray.
* **Schedule:** the default is a backup every 24 hours. A due backup waits
  until the session has been idle for 30 minutes. On Linux this is measured
  with GNOME Mutter's IdleMonitor, falling back to
  `org.freedesktop.ScreenSaver`; on Windows with `GetLastInputInfo`,
  on macOS with `CGEventSource`. If
  the user never steps away, the backup runs anyway once it is a full
  interval late. After a failure, bup retries after `retry_minutes` (60).
  The settings live under `"schedule"` in `~/.bup/config.json`.
* **Sharing with the CLI:** the CLI and `bup_ui` use the same configuration,
  logs and a `~/.bup/backup.lock`, so only one backup runs at a time. Changes
  made with `bup` show up in the tray within one scheduling tick (30 s).
* **Single instance:** starting `bup_ui` again opens the running instance's
  window. `--verbose` writes `~/.bup/debug_bup_ui.log`.

**Desktop integration on Linux:** the icon uses the StatusNotifierItem D-Bus
protocol, and its menu uses `com.canonical.dbusmenu`. Both are implemented
directly with GDBus, without libayatana. Ubuntu's
GNOME shows such icons through its preinstalled AppIndicator extension, and
KDE and most other desktops support them natively. Click behaviour follows
each desktop. On Ubuntu's GNOME, a click opens the menu, a double-click
opens the window, and GNOME does not show tooltips. On KDE, a left click opens
the window and a right click opens the menu.

Stock GNOME, as on Debian 13, has no tray, and only a GNOME Shell extension can
add an icon to its top bar. bup brings its own, which shows nothing but bup's
icon: a left click opens the window, a right click the menu. It needs no
administrator rights or additional packages. `bup_ui --install` installs it if
the desktop has no other tray host, and so does *Add tray icon* on the window's
*Status* tab. GNOME loads new extensions only at login, so log out and back in
afterwards; the same goes for running `--install` again to update it with a new
version of bup. The extension supports GNOME 45 to 48 and is tested with
Debian 13's GNOME 48. On other versions, install the AppIndicator extension
(`gnome-shell-extension-appindicator`). If that is running, bup uses it, and its
own extension shows nothing.

If no tray host is present, `bup_ui` still runs backups on schedule, its window
says why there is no icon, and running `bup_ui` again opens the window.

**Desktop integration on Windows:** a left click on the icon opens the window,
a right click the menu. Windows hides new icons behind the `^` arrow at first;
drag the icon onto the taskbar to keep it visible. `--install` creates
shortcuts in the Start menu and its Startup folder.

**Desktop integration on macOS:** the icon is in the menu bar. A left click
opens the window, a right click (or Control-click) the menu. `--install` copies
the program to `~/Applications/bup backup.app` and creates a launch agent in
`~/Library/LaunchAgents`; install again after building a new version. The app is
not signed with a developer certificate, so macOS then asks for the privacy
permissions again. bup keeps the Mac awake during a backup but does not wake it
for one: choose an idle time shorter than the one after which the Mac sleeps.

## Icon overlays in Explorer (Windows)

Inside backup trees, Explorer marks files and folders with a dot in the lower
left corner of the icon:

* **green:** the current version is on every enabled silo,
* **orange:** new or changed since the last successful backup. A folder is
  orange if anything below it is.

Ignored files and everything outside backup trees stay unmarked. Deleting a
file changes nothing until the next backup, like in `bup status`.

Install them with *Show in Explorer…* on the *Backup trees* tab or with
`bup_ui --install-overlays`, then sign out and in, or restart "Windows
Explorer" in the Task Manager. Windows accepts such extensions from
administrators only, so it asks for approval. The DLL is copied to
`C:\Program Files\bup`; install again after building a new version.
`bup_ui --uninstall-overlays` removes it.

**When no dots appear:** Windows loads only the first dozen or so overlay
handlers, in alphabetical order, and an icon can show just one overlay.
OneDrive, TortoiseGit and others therefore start their names with spaces. bup
takes the first two places with three spaces, which can push out the last
handlers of the others. Look under
`HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Explorer\ShellIconOverlayIdentifiers`.
On files that several programs mark, the others win: bup asks for a low
priority.

## Icon overlays in the Finder (macOS)

The Finder shows the same green and orange dots, by the same rules. Turn them on
with *Show in Finder* on the *Backup trees* tab or with
`bup_ui --install-overlays`; both install *bup backup* in `~/Applications` if it
is not there yet. `bup_ui --uninstall-overlays` or *Hide in Finder* turns them
off. macOS lists the extension under System Settings > General > Login Items &
Extensions.

* The dots are there only while `bup_ui` runs. The extension itself runs in a
  sandbox without access to your files and asks `bup_ui` for the states.
* Changes show up after a second or two. For changes that other computers make
  on a network volume, it can take longer.
* After building a new version, run `bup_ui --install` again, and quit and
  reopen *bup backup*.
* The Finder shows only one dot per file. For folders that another program such
  as Dropbox also marks, either one can win.

## Choosing what to back up

Rules live in `.bup/config.json` in any directory and apply to that tree:

```json
{ "include": ["*"], "ignore": ["build/", "*.tmp"] }
```

* Patterns follow git conventions. `*.pdb` matches a name at any depth.
  `docs/*.md` (contains `/`) is relative to the directory holding the
  config. A trailing `/` matches directories only. `**` spans
  directories. `!pattern` negates.
* A file is backed up when an include pattern selects it, or one of its
  parent directories, and it is not ignored. On Windows and macOS, upper
  and lower case are the same.
* Ignore lists are evaluated from `global_ignore` in `~/.bup/config.json`,
  then from the outermost tree to the innermost; the last match wins. A
  nested config can therefore override a global ignore with `!*.pdb`.
* Hidden files are backed up. On Windows, `"back_up_hidden": false`, or
  clearing *Back up hidden files* under *Edit rules…*, leaves out files and
  folders with the hidden attribute, whatever the patterns say. This works on
  NTFS only. A nested config can set it differently for its own directory.
* `.bup` directories, devices, FIFOs, sockets
  and sparse files are not.
* Symlinks that point inside the tree are stored as symlinks; absolute
  targets are rewritten as relative ones. Symlinks to files outside the
  tree are deep-copied. Directory symlinks and mount points (on Windows also
  junctions) are not followed.
* On Windows and macOS, files that exist only in the cloud (OneDrive
  "online-only", iCloud Drive) are skipped, since reading them would download them.

## What a silo looks like

```
/srv/bup/JOHN/home/john/projects/foo.txt                    current version
/srv/bup/JOHN/home/john/projects/foo.$2026-12-20-093000.txt previous version (named by its mtime)
/srv/bup/JOHN/home/john/projects/olddir.$2026-12-21-120000  directory deleted on the client
/srv/bup/.bups/                                             bup's own metadata
```

* All stored files are read-only (0444) and are never modified. A changed
  or deleted file is renamed to a versioned name. If that name is taken, a
  counter is added (`foo.$…-1.txt`).
* Clients can only upload. Nothing a client sends can delete or overwrite
  data on the silo. Deleting old versions is an administrator task done
  directly on the silo filesystem; `bups gc` (with the server stopped)
  then frees content that no backup file references any more.
* Identical content is stored once, across all files and all clients. The
  content store `.bups/objects/` holds one copy per SHA-256. Each backup
  file is placed as a reflink (btrfs/xfs/APFS), a hardlink, or a full copy as a
  last resort. On btrfs, the silo also turns on transparent compression for
  its root.
* On Windows, `C:\Users\john\foo.txt` is stored as
  `JOHN\C\Users\john\foo.txt`, and names that Windows cannot store get `_`
  in place of the offending characters. The silo uses NTFS hardlinks and
  compression.
* `.bups/index.journal` records the current tree: path, size,
  timestamps, and SHA-256. It is append-only and compacted at startup.

## Protocol

The protocol is TLS 1.3 over TCP. The silo uses a self-signed certificate,
which the client pins by fingerprint on `bup silo add` (trust on first use,
like SSH). Messages are length-prefixed binary frames; see
`src/common/wire.h`. Login checks the protocol version (both sides must
match exactly) and case sensitivity (a client with a case sensitive
filesystem needs a silo that has one too; the silo tests its root), then
the account password, which is stored on the silo as PBKDF2-SHA256.

A backup run opens one connection per silo and uses it for all trees. After
each tree the client sends `SYNC`. The silo then finishes storing the
uploads, applies the directory timestamps, and flushes its index before it
answers `SYNC_OK`; only then does the client record the tree as backed up.
`BYE` does the same and ends the session. A connection failure fails only the
current tree. Before the next tree, the client checks a kept connection with
another `SYNC`, and reconnects if the silo has closed it or does not answer
within 5 seconds.

A backup sends one batched `DIR_LIST` per directory. The silo answers per
entry: *unchanged*, *send hash*, or *send content*. Entries the silo has
but the listing omits are archived as versions. The client keeps up to 16
listings in flight. A worker thread hashes files while uploads stream in
256 KiB chunks over the same connection. Sockets are non-blocking, and every
wait has a timeout. Each silo is backed up from its own thread, and the silo
serves each client from its own thread, sharing one locked in-memory index.

Small files are handled differently, because their cost is per file rather
than per byte:

* **No hash round trip:** a file under 64 KiB is never asked for by hash.
  The client sends it right away, together with the other small files of its
  directory, in one `UPLOAD_SMALL` message. The silo deduplicates the
  content when it stores it.
* **Group commit:** the silo confirms an upload only once its content is
  safely on disk. Instead of an fsync per file, it writes uploads to temp
  files and a commit thread syncs them in batches: up to 1024 files or 64 MB,
  or every 200 ms. On Linux one `syncfs()` covers a batch; macOS
  flushes the drive's cache once per batch (`F_FULLFSYNC`); Windows flushes the
  batch's files in parallel. Only then are they moved into the content
  store and the backup tree, so a crash can never leave a stored file whose
  content did not reach the disk. The silo confirms a whole batch in one
  `UPLOAD_RESULTS` message.
* **Upload window:** the client keeps up to 4096 uploads (256 MB)
  unconfirmed, so it keeps sending while the silo syncs.

On one machine with an ext4 disk, the first backup of 20,000 files of
0.5–4 KB went from 72 s to 3.4 s with these changes.

## Design decisions not fixed by the specification

* **Silo path:** the silo path is `<root>/<account>/<absolute client path>`,
  for example `JOHN/home/john/projects/foo.txt`. Using the absolute path
  means two trees with the same final directory name cannot collide. The
  account name doubles as the machine name and defaults to the hostname.
* **Version timestamps:** a file version is named by the old version's
  modification time. A deleted directory is named by the time its deletion
  was detected.
* **Creation time:** Linux cannot set a file's creation time, so the silo
  records it in its index rather than on disk; on Windows and macOS it
  is set on the stored file as well. Modification times are set
  on disk, including directory mtimes, which are applied on `SYNC`, at the end of
  each tree.
* **Shared hardlinks:** hardlinked duplicates share one inode, so they show
  the timestamp of the first copy on disk. The index keeps each file's own
  timestamps, and reflinks don't have this limitation.
* **Duplicates within one run:** when two new identical files of 64 KiB or
  more appear in the same backup, the client uploads one. It then offers the
  other's hash once that upload has landed, so the content is transferred
  only once. Smaller duplicates are sent each time and stored once.
* **`bup status`:** lists files whose mtime or ctime is newer than the last
  successful backup to each silo. Exit code 3 means something is pending.
  Local deletions are only detected by the next backup.
* **Authentication:** login is by password. SSH keys and client
  certificates are not implemented yet.

## Tests

* `test/unit_tests.cpp` covers naming, escaping, the wire codec, glob and
  rule evaluation, and the silo store: versioning, deduplication,
  archiving, journal persistence, root locking, concurrent sessions, and gc.
* `test/integration_test.py` starts real silos on ephemeral ports with
  temporary HOMEs and drives the real client. It covers versions,
  deletions, dedup, renames, large files, 600-file pipelining, odd file
  names, symlinks, special files, ignore rules, wrong passwords,
  certificate pinning, protocol and case sensitivity mismatch, path-escape attempts,
  ransomware-style overwrites, multiple silos with one down, concurrent
  clients, `status`, `--all`, and the debug logs. It also covers batched
  small-file uploads, a silo killed in the middle of a backup, and reusing
  the connection for several trees, including after a silo restart, an idle
  timeout and a silent network failure between two trees.
* `test/ui_test.py` starts `bup_ui` on a private D-Bus session bus and
  Xvfb. A fake StatusNotifierWatcher plays the desktop's tray host. The
  test checks icon registration and properties, and the menu contents. It
  checks *Backup now* (files arrive on a real silo), scheduled and repeated
  backups, failure display and retry back-off, Quit, Activate, single
  instance hand-over, outside config changes, and `--install`.
* `test/gnome_shell_test.py` installs the GNOME Shell extension into a real
  GNOME Shell, headless and on a private bus with its own HOME, and clicks the
  icon and its menu with a virtual mouse. It is skipped if GNOME Shell 45 to 48
  is not installed.
* `test/ui_test_win.py` does the same on Windows. It runs `bup_ui` on a
  separate, invisible desktop with a fake taskbar, and also drives the
  settings window: silos, rules, schedule, message boxes and screenshots.
* `test/ui_test_mac.py` does the same on macOS, in the real login session, so
  icons and windows appear for a moment. It loads a small library
  (`ui_probe_mac.mm`) into `bup_ui` that presses its buttons and reads its texts.
* `test/finder_test_mac.py` runs the Finder extension's code against a real
  `bup_ui` and real backups, with a small program in the Finder's place.
* `test/overlay_test.py` checks the overlay DLL against real backups, through
  its COM interface and by asking the Windows shell which overlay it would
  draw. It needs no administrator rights.
* The scheduling rules are unit tested in `unit_tests.cpp`.

Run the integration tests directly with
`python3 test/integration_test.py --bup build/bup --silo build/bups`.
