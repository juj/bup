// Silo storage engine.
//
// On-disk layout under the silo root:
//
//   <root>/<ACCOUNT>/<absolute client path>/<file>     current backed-up files
//   <root>/<ACCOUNT>/.../foo.$2026-12-21-120000.txt     previous versions
//   <root>/<ACCOUNT>/.../somedir.$2026-12-21-120000     directories deleted on the client
//   <root>/.bups/objects/ab/<sha256>                     content store (one link per unique content)
//   <root>/.bups/index.journal                           metadata journal (see below)
//   <root>/.bups/tmp/                                    uploads in progress
//   <root>/.bups/lock                                    held while a bups uses this root
//
// Backed-up files are plain files, readable without bup. Every stored file is
// made read-only (0444; the read-only attribute on Windows) and is never modified afterwards: a new version is a
// new file, and the previous one is renamed to a versioned name. Identical
// content is stored once: copies are reflinks (btrfs/xfs), hardlinks to the
// object store, or as a last resort full copies. NTFS allows 1023 links per
// file, so there every further copy of the same content is a full copy.
//
// In memory the store keeps the current tree (directory -> entries with
// size, timestamps and SHA-256) and the set of known contents (SHA-256 ->
// size). The tree is persisted as an append-only journal that is compacted
// at startup:
//   D <path>                               current directory
//   F <path> <size> <mtime_ns> <btime_ns> <sha256>   current file
//   L <path> <target> <mtime_ns>           current symlink
//   X <path>                               entry left the current tree (archived)
// Paths are relative to the root and percent-encoded.
//
// All public functions take the store mutex, so several client sessions can
// work concurrently and always see a consistent tree.
#pragma once

#include "common/os.h"
#include "common/sha256.h"
#include "common/wire.h"

#include <stdint.h>
#include <stdio.h>

#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// File names and root-relative paths compare the way the silo's file system
// compares them: on Windows "Foo.txt" and "foo.txt" are one entry.
struct NameLess {
    bool operator()(const std::string& a, const std::string& b) const { return os_name_compare(a, b) < 0; }
};
struct PathHash {
    size_t operator()(const std::string& s) const { return std::hash<std::string>()(os_fold_case(s)); }
};
struct PathEq {
    bool operator()(const std::string& a, const std::string& b) const { return os_name_compare(a, b) == 0; }
};

struct NodeMeta {
    uint8_t type = ENT_FILE;
    uint64_t size = 0;
    int64_t mtime_ns = 0;
    int64_t btime_ns = 0;
    Sha256 sha{};
    std::string target;
};

struct StoreStats {
    uint64_t files_stored = 0;   // uploads committed
    uint64_t files_linked = 0;   // deduplicated
    uint64_t entries_archived = 0;
};

struct SiloStore {
    std::string root;
    std::string meta_dir;
    std::string objects_dir;
    std::string tmp_dir;
    std::string journal_path;

    std::mutex mu;
    std::unordered_map<std::string, std::map<std::string, NodeMeta, NameLess>, PathHash, PathEq> dirs;
    std::unordered_map<Sha256, uint64_t, Sha256Hash> objects;
    std::unordered_map<uint64_t, uint32_t> size_counts;
    FILE* journal = nullptr;
    int lock_fd = -1;
    uint64_t tmp_counter = 0;
    bool case_sensitive = false;  // can "Foo" and "foo" be two files below the root?
    const char* compression = nullptr;  // file system name when transparent compression is on
    StoreStats stats;
};

bool store_open(SiloStore* s, const std::string& root, std::string* err);
void store_close(SiloStore* s);
void store_sync(SiloStore* s);

// Maps an account + absolute client directory to a root-relative silo
// directory ("JOHN" + "/home/john/x" -> "JOHN/home/john/x"). Returns false
// for invalid paths (relative, "..", etc). Windows clients send
// "/C/Users/john/x" for C:\Users\john\x.
bool store_map_dir(const std::string& account, const std::string& client_dir, std::string* rel);

void store_dir_list(SiloStore* s, const std::string& reldir, const DirListMsg& m, DirResultMsg* out);
void store_hashes(SiloStore* s, const std::string& reldir, const HashesMsg& m, HashResultMsg* out);

// Creates a new empty temp file for an upload. Returns its path, or "" on error.
std::string store_new_tmp(SiloStore* s, int* fd);

// Moves a fully received upload into place. Takes ownership of tmp_path.
bool store_commit_upload(SiloStore* s, const std::string& reldir, const std::string& name, const std::string& tmp_path,
                         uint64_t size, const Sha256& sha, int64_t mtime_ns, int64_t btime_ns, uint8_t* action,
                         std::string* err);

// Restores directory modification times at the end of a session.
void store_apply_dir_mtimes(SiloStore* s, std::vector<std::pair<std::string, int64_t>> dirs);

// Lookups for tests and admin tools.
bool store_lookup(SiloStore* s, const std::string& relpath, NodeMeta* out);
size_t store_object_count(SiloStore* s);

// Offline maintenance: deletes content-store objects no backup file links to
// any more (after an administrator deleted old backups). Requires that no
// bups is running on the root.
bool store_gc(const std::string& root, uint64_t* removed, uint64_t* bytes, std::string* err);
