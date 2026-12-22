// Walks a backup tree and produces the per-directory listings sent to silos.
//
// What is backed up:
//   * regular files selected by the include/ignore rules (hidden files too,
//     unless "back_up_hidden" is false)
//   * symlinks whose target lies inside the tree being backed up are kept as
//     symlinks; symlinks to files outside the tree are deep-copied (the
//     target's content is backed up under the link's name); symlinks to
//     directories outside the tree are not followed
//   * directory symlinks and mount points (Windows: also junctions) are never
//     followed
//   * devices, FIFOs, sockets and sparse files are skipped, and so are
//     cloud-only files (OneDrive etc.), which reading would download
//   * '.bup' directories are never backed up
#pragma once

#include "client/rules.h"
#include "common/os.h"
#include "common/wire.h"

#include <stdint.h>

#include <atomic>
#include <string>
#include <vector>

struct LocalEntry {
    WireEntry w;
    std::string local_path;  // absolute path to read content from
    bool follow = false;     // deep-copied symlink: open following links
    int64_t ctime_ns = 0;
};

struct DirJob {
    std::string dir;  // absolute client path
    int64_t mtime_ns = 0;
    std::vector<LocalEntry> entries;
};

struct ScanResult {
    std::string top;
    std::vector<DirJob> dirs;  // parents before children
    uint64_t files = 0;
    uint64_t bytes = 0;
    uint64_t skipped = 0;
    std::vector<std::string> notes;  // skipped special files etc.
};

// Setting *cancel stops the walk; scan_tree then fails with "cancelled".
bool scan_tree(const std::string& top, const RuleChain& chain, ScanResult* out, std::string* err,
               const std::atomic<bool>* cancel = nullptr);

// True if a file named `path` with metadata `fi` would be part of a backup:
// a regular file (not sparse or cloud-only) or a symlink, selected by `chain`.
bool scan_selects(const RuleChain& chain, const std::string& path, const FileInfo& fi);
// True if a backup would descend into the directory `path` with metadata `fi`.
bool scan_descends(const RuleChain& chain, const std::string& path, const FileInfo& fi);
