This document describes *bup*, a personal networked backup software solution.

Bup is a server-client model tool written in C-like C++. It enables an individual to set up continuous backups to occur from multiple systems (*clients*) over to multiple backup hosts (*silos*).

Design principles
=================

The core idea with bup is that users should only need to *set up* backups once, and not need to manually remember to *make* backups. Bup operates in a Dropbox/Time capsule -like fashion, continuously backing up the directories that the user has specified, in an intelligent manner to conserve disk space. Backups are made automatically at a cadence, for example every day after the system is detected to be idle for N hours.

Backups are made onto one or more *silo*s, which is another PC, either on LAN, or on a remote location - a network-accessible "personal cloud" location. A silo is a system that runs the `bups{.exe}` persistent server daemon software.

A bup client can set up connections to multiple remote silos, in order to mirror copies of backups over to multiple sites. (e.g. one at home, and another elsewhere, to avoid danger of a local fire) By default, all files are backed up over to all connected silos.

Backups are always made in a version history preserving manner. I.e. when a modified local file is backed up to a silo, the old copy of that file is renamed to another name, so that the user can readily recover old copies of files. This helps fend off against crypto-ransomware attacks.

In a silo, backups are preserved in the local filesystem (using e.g. filesystem immutable/read-only bits), and not e.g. a database, so that recovering backups will be as easy as natively reading the hard drive. If the filesystem natively supports compression (NTFS or BTRFS or otherwise), bups will compress files to improve disk space usage.

Setting up backups and the `bup` Command Line Client
====================================================

To specify backups, bup uses git style include-exclude files. A file `.bup/config.json` that is saved in any directory, affects backups of the directory tree and its children hierarchically.

The `bup{.exe}` tool operates as a local CLI tool for managing backups. For example, a command `bup backup <directory>` launches the CLI to interactively perform an incremental backups of the specified directory (or CWD if omitted). The CLI will report the backup status and upload progress of each file, and e.g. if the file was not modified on the silos, and did not need to be reuploaded. `bup backup --all` will perform backups of the whole filesystem (all subdirectory trees that descend from a `.bup` directory).

The command `bup status <directory>` reports a quick status of current backup state, drawing on local information from `.bup/bup.log` related to previous backup state.

A CLI command `bup include '*'` in a directory creates a default `.bup/config.json` file that includes all files and subdirectories for backup. A command `bup ignore '*.pdb'` will result in all files with the .PDB suffix to be ignored from backup.

Nested bup configs take precedence in the child directory.

Setting up silo connections
===========================

The file `~/.bup/config.json` contains system wide configuration for connecting out to backup silos. This includes login credentials and domain names/IP addresses and passwords/SSH keys to make the connections.

The configuration also includes a set of global ignore filters, e.g. a `bup ignore --global *.pdb` will result by default each backup directory tree to ignore PDB files, unless the per-directory `.bup` file overrides.

A bup client does not have the ability to modify or delete any files on the bup silo. This guards against scenarios where an attacker gains access to the client system (and would attempt to delete all backups). Instead, bup clients can only upload files to the silo to be backed up. File deletion occurs through other administrator channels with local access to the silo server.

Implementation details
======================

Bup is developed in low-level C-like C++, utilizing C++ data structure containers, C++ threads, but low-level POSIX/Win32 API TCP socket networking. It uses OpenSSL to encrypt all communication. The project is based on a CMake build system to natively build on Visual Studio/Ninja generator and GCC/Clang.

Backup details
==============

In order to optimize backup traffic, bup implements rsync-like optimizations to avoid redundant reuploads of files.

- Before sending the byte data of a file, bup sends the file creation & modification timestamps and the file size. If those differ from the host's size, the host replies back asking either for the upload of the file, or as more information, the hash of the file.
   - If the hash is requested, the client will compute the SHA256 hash of the file, and send it to the server.
   - If the direct upload of the file is requested, the client will then send the file in full to the silo.

A bup silo implements a transparent deduplicating backup. It keeps an in-memory data structure of metadata + SHA256 hashes of all backed up files in the silo. When a client sends timestamp+file size metadata:
 1. If the metadata matches the existing file metadata in the same path, the silo reports back that the file does not need to be reuploaded.
 2. If the modification date or path does not match, but size matches with another file in the system, then the server asks for a SHA256 hash of the file.
     - if the client sends a SHA256 hash that matches an existing file in the silo with same size, then the bup silo will instead link the existing files together, avoiding reupload of the file. (this optimizes file renames to be no-copy)
 3. if the client sends a nonmatching SHA256 or a size that does not match, then the silo requests the upload of the file.

This way a bup silo implements full file deduplication, never storing multiple redundant copies of any file, even if the client renames, or makes separate copies of a given file with identical contents.

The communication protocol between client<->server is batched, i.e. the above flow does not occur for individual files, but using batched lists of files, e.g. the client can send a list of file metadata in a directory in one go, and the server will respond by "give me these N files", and "give me hashes of these M files.". This enables:
 a. the server can detect deleted files in a directory by omission (since a client sends the directory listing), and
 b. the processing is then parallelised to a degree, instead of ping-ponging communication on individual files at a time, which would increase latency.

The backup process does not need to strive to guarantee atomicity of snapshots, but instead implements a "eventual consistency with the client filesystem" behavior. That is, if the user is actively modifying files, while a backup is in progress, then the silo can acquire a partial state of backups. Eventually it will catch up when the system is idle, to create a full backup state. A silo does not need to store specific information to guarantee "This was the exact state of the filesystem at this precise time", so it does not need to implement atomicity mechanisms in the backup process.

The `.bup` directories themselves are not backed up, but any other files and directories that start with `.` or are hidden on Windows, are backed up by default. On Windows, each backup tree on an NTFS filesystem has a "Back up hidden files" setting (default on) that can be turned off to leave out files and directories that have the hidden attribute.

Network communication details
=============================

The network communication should be robust and async, and not synchronously blocking.

Multiple clients (e.g. from different hardware) should be able to connect to a single silo simultaneously, and perform backups. The in-memory silo file structure should therefore be atomically consistent so that multiple clients can perform updates to it. Keep synchronization simple with locks.

Implement protocol version fields, so that server and client can detect if either is out of date. There is no hard requirements for backwards compatibility needed at this point, only require that clients have a compatible protocol version.


Silo file naming details
========================

Files that are backed up in a silo are named in a manner that is optimized for local filesystem browsing. This ensures that no proprietary database software or other mechanisms are needed to recover data in case of a failure. A file "foo.txt" on a client PC named "JOHN" in a directory "projects", will be saved in "<silo_root>/JOHN/projects/foo.txt" on the bup silo server, for easy browsing.

If the user updates the file foo.txt (or deletes the file), the previous version of the foo.txt file will be renamed to `foo.$YYYY-MM-DD-HHMMSS.txt`. This ensures that historical versions of a file will be easy to compare from the filesystem. If this renaming would result in a naming conflict, a counter number, e.g. `foo.$YYYY-MM-DD-HHMMSS-<number>.txt` will be inserted.

Similarly, if the user deletes a directory `somedir` on the client, the directory will not be deleted on the silo, but it gets renamed to `somedir.$YYYY-MM-DD-HHMMSS` to reflect that its contents no longer exist in the current state.

The file hash based uploading means that some of these files may be hardlinks (e.g. BTRFS copy-on-write duplicates). If the silo host filesystem does not support hardlinks, symlinks, or as last resort, deep copies are used.

All written files in a silo are always immutable, so hardlinks can provide the guarantee that multiple references to a same file will not change the contents. This requires that a `bups{.exe}` server needs to save a database of its file SHA256 hashes. (rely on the BTRFS filesystem providing that automatically)

User interface and usability polish
===================================

In addition to enabling a CLI `bup backup` immediate backup (which is more for development and testing purposes), the `bup_ui{.exe}` software launches a persistent daemon on the client system, with user interface improvements. On Windows, Linux (Debian 13 GNOME supported) and macOS, the UI creates a system tray notification icon, which brings up current backup state (e.g. "Silo A: Last successful backup 2026-12-21 12:00\nSilo B: Last successful backup 2026-12-20 23:00.") where directory tree count refers to the number of root `.bup` client directories. Left-clicking on the UI icon brings up a config panel that enables the user to configure all items (Silo connections, SSH keys, passwords) in a user-friendly manner, and to also view the directory trees and set up new ones and manage existing ones. Right-clicking the UI brings up a quick context menu of actions. First one is "Open" which opens up the same menu as with left-clicking. Then the other settings are quick jumps to configuration: a "Silos..." option that opens up a menu for setting up connections. A "Backup schedule..." option that enables configuring the backup cadence, "Backup now" option and "Quit".

On Windows, bup implements file and directory icon overlays, similar to what TortoiseGit does. These overlays appear for files that reside inside backed up directory trees and are not in the config ignore list. They show a small green dot on files that have a backup state that is up to date, and an orange dot on files that are out of date and should be backed up.

Backup handling of file metadata
================================

Bup preserves file and directory creation and modification dates in the silo. It is focused on user documents backup, so does not preserve file permissions, ACLs or hardlink information. Linux file symlinks are preserved if possible, or deep copied if content points outside the silo directory. Any special files like devices, FIFOs, sockets, sparse files are ignored and not backed up.

Directory symlinks, or Windows PC mount points or network drives are not followed.

Operating system compatibility
==============================

If a client asks to upload a file that has a character in a path that the silo filesystem does not support, then simply escape that character with a `_` character. (e.g. `:` and `\` and `/` may need special handling)

A client with a case sensitive filesystem (Linux) is not allowed to connect to a silo that runs on a case insensitive filesystem (Windows, macOS). Windows and macOS clients can connect to any silo.

Development
===========

A developer log of operations is saved in `~/.bup/debug_{tool}.log`. Launching any of the bup commands with `bup --verbose` (or `bups --verbose` -> `~/.bup/debug_bups.log`) will output debug log into the respective log file, to help troubleshooting issues later.
