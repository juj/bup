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
//
// Durability (group commit): content must be on disk before any name in the
// silo refers to it, or a power cut could leave a valid-looking object with
// garbage inside, which later backups would then link to. Rather than an
// fsync per uploaded file, sessions write uploads to temp files and queue
// them with store_queue_commit(). A commit thread syncs a whole batch at once
// (os_sync_files), then moves the files into place and reports the results
// to each session's CommitSink. A crash before that sync loses only uploads
// that were never confirmed to the client, which the next backup sends again.
#pragma once

#include "common/os.h"
#include "common/sha256.h"
#include "common/wire.h"

#include <stdint.h>
#include <stdio.h>

#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// File names and root-relative paths compare the way the silo's file system
// compares them: on Windows and macOS "Foo.txt" and "foo.txt" are one entry.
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

// Where the commit thread reports one session's results.
struct CommitSink {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<UploadResult> done;  // not yet sent to the client
    size_t pending = 0;              // queued, not yet in `done`
};

// A fully received upload waiting for the next group commit.
struct PendingCommit {
    std::shared_ptr<CommitSink> sink;
    uint32_t upload_id = 0;
    std::string reldir, name;
    // The received content, not yet synced. Empty when the content was
    // already in the store on arrival; then `data` keeps a small file's
    // content in case that object disappears before the commit.
    std::string tmp_path;
    std::string data;
    uint64_t size = 0;
    Sha256 sha{};
    int64_t mtime_ns = 0, btime_ns = 0;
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
    int pid = 0;
    bool reflink_ok = true;  // cleared after the first failure: the file system has no reflinks
    bool case_sensitive = false;  // can "Foo" and "foo" be two files below the root?
    const char* compression = nullptr;  // file system name when transparent compression is on
    StoreStats stats;

    // Group commit (see above). commit_mu guards the queue; the commit
    // thread takes `mu` only to move a synced batch into place.
    std::mutex commit_mu;
    std::condition_variable commit_cv;
    std::vector<PendingCommit> commit_queue;
    uint64_t commit_bytes = 0;
    double commit_oldest = 0;  // monotonic_seconds() of the oldest queued item
    bool commit_urgent = false;
    bool commit_stop = false;
    std::thread committer;

    SiloStore() = default;
    SiloStore(const SiloStore&) = delete;
    SiloStore& operator=(const SiloStore&) = delete;
    ~SiloStore();  // stops the commit thread if store_close() was not called
};

// Group commit limits: a batch is synced when it reaches either size, or
// when its oldest upload has waited COMMIT_MAX_DELAY_S.
static const size_t COMMIT_MAX_FILES = 1024;
static const uint64_t COMMIT_MAX_BYTES = 64u << 20;
static const double COMMIT_MAX_DELAY_S = 0.2;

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

// Is this content already in the store? (Memory only: no disk access.)
bool store_has_object(SiloStore* s, const Sha256& sha, uint64_t size);

// Queues a received upload for the next group commit; its result arrives in
// item.sink. Takes ownership of item.tmp_path.
void store_queue_commit(SiloStore* s, PendingCommit&& item);
// Asks the commit thread not to wait for a fuller batch (end of a session).
void store_commit_soon(SiloStore* s);
// Waits until the commit thread has handled every item of `sink`.
bool store_wait_commits(SiloStore* s, CommitSink* sink, int timeout_ms);

// Moves a received upload into place right away. The caller must have made
// tmp_path's content durable (fsync or os_sync_files) first. Takes ownership
// of tmp_path.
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
