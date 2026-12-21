# bup — personal networked backup

`bup` continuously backs up selected directory trees from client machines to
one or more **silos** (machines running `bups`). Silos keep every version
of every file as plain, read-only files that you can browse without bup.
See [REQUIREMENTS.md](REQUIREMENTS.md) for the full specification.

This repository contains, for Linux:

| Program | Role |
|---------|------|
| `bups`  | silo server daemon plus administration commands |
| `bup`   | command line client: choose what to back up, run backups, show status |
| `bup_ui` | backup daemon with a tray icon and a settings window (GTK 3) |

Windows and macOS support are not implemented yet.

## Building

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

To run the silo as a service, create `/etc/systemd/system/bups.service`:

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

`bup backup` lists only the files it uploads, deduplicates or archives; add
`--verbose` to also list unchanged files. With `--verbose`, either program also
writes a debug log to `~/.bup/debug_bup.log`
or `~/.bup/debug_bups.log`. Run `bup --help` or `bups --help` for the
full list of commands.

## The tray daemon: bup_ui

`bup_ui` keeps backups running in the background and shows their state as a
tray icon. Run `bup_ui --install` once to add it to the applications menu and
start it at login. `--uninstall` removes both.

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
  until the session has been idle for 30 minutes, measured with GNOME
  Mutter's IdleMonitor, falling back to `org.freedesktop.ScreenSaver`. If
  the user never steps away, the backup runs anyway once it is a full
  interval late. After a failure, bup retries after `retry_minutes` (60).
  The settings live under `"schedule"` in `~/.bup/config.json`.
* **Sharing with the CLI:** the CLI and `bup_ui` use the same configuration,
  logs and a `~/.bup/backup.lock`, so only one backup runs at a time. Changes
  made with `bup` show up in the tray within one scheduling tick (30 s).
* **Single instance:** starting `bup_ui` again opens the running instance's
  window. `--verbose` writes `~/.bup/debug_bup_ui.log`.

**Desktop integration:** the icon uses the StatusNotifierItem D-Bus
protocol, and its menu uses `com.canonical.dbusmenu`. Both are implemented
directly with GDBus, without libayatana. Ubuntu's
GNOME shows such icons through its preinstalled AppIndicator extension, and
KDE and most other desktops support them natively. Click behaviour follows
each desktop. On Ubuntu's GNOME, a click opens the menu, a double-click
opens the window, and GNOME does not show tooltips. On KDE, a left click opens
the window and a right click opens the menu. If no tray host is present,
`bup_ui` still runs backups on schedule, and running `bup_ui` again
opens the window.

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
  parent directories, and it is not ignored.
* Ignore lists are evaluated from `global_ignore` in `~/.bup/config.json`,
  then from the outermost tree to the innermost; the last match wins. A
  nested config can therefore override a global ignore with `!*.pdb`.
* Hidden files are backed up. `.bup` directories, devices, FIFOs, sockets
  and sparse files are not.
* Symlinks that point inside the tree are stored as symlinks; absolute
  targets are rewritten as relative ones. Symlinks to files outside the
  tree are deep-copied. Directory symlinks and mount points are not
  followed.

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
  file is placed as a reflink (btrfs/xfs), a hardlink, or a full copy as a
  last resort. On btrfs, the silo also turns on transparent compression for
  its root.
* `.bups/index.journal` records the current tree: path, size,
  timestamps, and SHA-256. It is append-only and compacted at startup.

## Protocol

The protocol is TLS 1.3 over TCP. The silo uses a self-signed certificate,
which the client pins by fingerprint on `bup silo add` (trust on first use,
like SSH). Messages are length-prefixed binary frames; see
`src/common/wire.h`. Login checks the protocol version (both sides must
match exactly) and the OS (Linux clients connect only to Linux silos), then
the account password, which is stored on the silo as PBKDF2-SHA256.

A backup sends one batched `DIR_LIST` per directory. The silo answers per
entry: *unchanged*, *send hash*, or *send content*. Entries the silo has
but the listing omits are archived as versions. The client keeps up to 16
listings in flight. A worker thread hashes files while uploads stream in
256 KiB chunks over the same connection. Sockets are non-blocking, and every
wait has a timeout. Each silo is backed up from its own thread, and the silo
serves each client from its own thread, sharing one locked in-memory index.

## Design decisions not fixed by the specification

* **Silo path:** the silo path is `<root>/<account>/<absolute client path>`,
  for example `JOHN/home/john/projects/foo.txt`. Using the absolute path
  means two trees with the same final directory name cannot collide. The
  account name doubles as the machine name and defaults to the hostname.
* **Version timestamps:** a file version is named by the old version's
  modification time. A deleted directory is named by the time its deletion
  was detected.
* **Creation time:** Linux cannot set a file's creation time, so the silo
  records it in its index rather than on disk. Modification times are set
  on disk, including directory mtimes, which are applied when a session ends.
* **Shared hardlinks:** hardlinked duplicates share one inode, so they show
  the timestamp of the first copy on disk. The index keeps each file's own
  timestamps, and reflinks don't have this limitation.
* **Duplicates within one run:** when two new identical files appear in the
  same backup, the client uploads one. It then offers the other's hash once
  that upload has landed, so the content is transferred only once.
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
  certificate pinning, protocol and OS mismatch, path-escape attempts,
  ransomware-style overwrites, multiple silos with one down, concurrent
  clients, `status`, `--all`, and the debug logs.
* `test/ui_test.py` starts `bup_ui` on a private D-Bus session bus and
  Xvfb. A fake StatusNotifierWatcher plays the desktop's tray host. The
  test checks icon registration and properties, and the menu contents. It
  checks *Backup now* (files arrive on a real silo), scheduled and repeated
  backups, failure display and retry back-off, Quit, Activate, single
  instance hand-over, outside config changes, and `--install`.
* The scheduling rules are unit tested in `unit_tests.cpp`.

Run it directly with
`python3 test/integration_test.py --bup build/bup --silo build/bups`.
