# TODO

Open work compared with [REQUIREMENTS.md](REQUIREMENTS.md), plus items to
design or resolve in the future. As of 2026-12-21, bup, bups and bup_ui build
and pass their tests on Linux (Ubuntu 24) and Windows 10; as of 2026-12-22 also
on macOS (Apple silicon).

## Missing or partial compared with the specification

1. **macOS:** the app is not signed with a developer certificate or notarized.
   Every new build loses its privacy permissions, and the app cannot simply be
   copied to other Macs. Intel Macs and case sensitive APFS volumes are not
   tested. Extended attributes (Finder tags, resource forks) are not backed up.
2. **SSH keys:** the specification mentions "passwords/SSH keys" in the config
   and in the config panel. Only password login is implemented.
3. **Debian 13 GNOME:** this is the desktop the specification names, but only
   Ubuntu 24 has been tested. Stock Debian GNOME has no StatusNotifierItem host
   unless `gnome-shell-extension-appindicator` is installed. Without it,
   bup_ui still runs scheduled backups, but no icon appears and nothing tells
   the user why.
4. **Left-click on Linux:** the specification says left-click opens the config
   panel. On GNOME, the AppIndicator extension opens the menu on a click and
   the panel on a double-click. Windows and macOS follow the specification.
5. **`bup backup --all`:** the specification says it backs up every tree under
   a `.bup` directory anywhere on the filesystem. The implementation backs up
   the roots registered in `~/.bup/config.json` instead. A `.bup` directory
   that arrives by copying or restoring is not found until it is registered.
6. **Silo link fallback:** the specification lists hardlink, then symlink, then
   deep copy. The implementation uses reflink, then hardlink, then copy, and
   skips symlinks, which can dangle once their target is archived. Agree on
   this and update the specification.
7. **Immutability:** stored files are read-only (mode 0444 or
   `FILE_ATTRIBUTE_READONLY`). The stronger flags, Linux `chattr +i` and a
   Windows ACL deny, are not used.
8. **Tray tooltip:** GNOME's AppIndicator extension does not display tooltips,
   so the status lines are shown at the top of the tray menu instead. Windows
   shows them as a tooltip.

## Correctness and robustness

9. **Protocol upgrades:** clients and silos must have exactly the same protocol
   version (currently 4), so all of them must be upgraded together. Decide how
   upgrades should work, for example the silo accepting the previous version
   for a while.
10. **Locked files on Windows:** files held open with exclusive locks (Outlook
    PST files, databases, VM disks) cannot be read. A Volume Shadow Copy (VSS)
    snapshot would solve this but needs administrator rights.
11. **Resuming interrupted uploads:** a dropped connection restarts a large file
    from zero, which hurts on remote silos over slow uplinks. Add a resume
    offset or chunked uploads.
12. **Silo integrity checks:** add a `bups verify` that re-hashes stored objects
    against the index to catch bit rot or tampering, and consider repairing
    damaged files from another silo.
13. **Empty GNOME tray menu:** once, after bup_ui was restarted quickly, GNOME's
    AppIndicator extension showed an empty menu. Single clicks did nothing and
    double-click still opened the panel. The cause was not found. Watch for it,
    and consider re-registering the icon when the tray host never asks for the
    menu.

## Missing product features

14. **Restore:** the specification relies on browsing the silo. That works for
    single files, but a `bup restore` command or a panel view that rebuilds a
    tree as of a date would be much easier. It would undo the escaped
    characters, restore timestamps, and pull from whichever silo is reachable.
    Restore needs design because clients deliberately have upload-only rights:
    for example an export run by the silo administrator, or a separate
    read-only restore permission.
15. **Retention:** old versions never expire, so silos grow without bound.
    Design the policies, such as keeping everything, thinning to daily, weekly
    and monthly versions, or a size cap. Pruning runs on the silo only
    (`bups prune`), never from a client.
16. **Faster change detection:** every run rescans whole trees. inotify or
    fanotify on Linux, the NTFS change journal (USN) on Windows and FSEvents on
    macOS would make large trees cheap to rescan and allow near-continuous
    backups.
17. **Alerts when backups stall:** besides the icon colour, show a desktop
    notification when a silo has had no successful backup for N days. Also
    detect a missing tray host (item 3) and tell the user.
18. **Per-tree silo selection:** all trees go to all silos by default. Allow
    overrides, for example keeping a large media folder on the home silo only.
19. **Bandwidth and power:** add rate limits, pause on metered connections and
    on battery, and lower I/O priority while the user is active.

## Security

20. **Stored passwords:** silo passwords are stored in plain text in
    `~/.bup/config.json`, readable by the owner only. Move them to libsecret on
    Linux, DPAPI on Windows and the Keychain on macOS. SSH keys or client
    certificates would remove the shared secret entirely.
21. **Encryption at rest:** whoever administers a silo can read every file,
    which matters for an off-site silo, for example at a friend's place.
    Client-side encryption conflicts with the "browse the silo directly"
    principle, so this is a design decision rather than a bug. One option is to
    make it optional, per silo.
22. **Trusting a new silo:** on first contact the user has to compare the
    certificate fingerprint by eye. Consider pairing codes, or having
    `bups adduser` print a one-line setup string for the client to paste.

## Operations

23. **Running the silo as a service:** the README describes a systemd unit on
    Linux, a Task Scheduler entry on Windows and a launch daemon on macOS. A `bups install-service`
    command would remove that manual setup.
24. **Packaging and updates:** provide `.deb` and MSI or MSIX packages, sign the
    Windows binaries (especially the overlay DLL), and give clients and silos a
    way to update together (see item 9).
