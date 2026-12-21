// Backup runs shared by the `bup` CLI and the `bup_ui` daemon: selecting
// trees and silos, scanning, backing up to every silo in parallel, the
// per-tree .bup/bup.log records, and status summaries derived from them.
#pragma once

#include "client/config.h"
#include "client/session.h"

#include <stdint.h>

#include <atomic>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

struct BackupRunOptions {
    std::vector<std::string> only_silos;  // empty: all enabled silos
    bool show_unchanged = false;
    const std::atomic<bool>* cancel = nullptr;
    // Only one backup runs at a time per user (~/.bup/backup.lock). When
    // set, wait for a running one to finish; otherwise give up at once.
    bool wait_for_lock = true;
};

struct SiloRunResult {
    std::string silo;
    BackupStats stats;
};

struct TreeRunResult {
    std::string path;
    std::string error;  // tree-level failure (not in a backup tree, scan failed)
    std::vector<SiloRunResult> silos;
};

struct BackupRunResult {
    bool ok = false;
    bool lock_busy = false;  // another backup was running (wait_for_lock = false)
    std::string error;       // run-level failure (no silos, cancelled, ...)
    std::vector<TreeRunResult> trees;
};

// Registered trees (config "roots") that still exist, with trees nested in
// another registered tree removed (the outer backup covers them).
std::vector<std::string> registered_trees(const GlobalConfig& g);

// The tree root for `dir`: the innermost ancestor-or-self whose
// .bup/config.json has include patterns. Its .bup/bup.log records backups.
std::string tree_root_for(const std::string& dir);

// bup.log records of backups that covered `dir`, oldest first.
std::vector<nlohmann::json> read_logs_for(const std::string& dir);

// Builds the include/ignore chain for `dir`. Fails (with a user-facing
// message) if `dir` is not inside a backup tree.
bool chain_for(const GlobalConfig& g, const std::string& dir, RuleChain* chain, std::string* err);

// Runs backups of `targets` (absolute directories) to the selected silos.
void run_backups(const GlobalConfig& g, const std::vector<std::string>& targets, const BackupRunOptions& opt,
                 Printer* out, BackupRunResult* res);

// What the logs say about one silo across a set of trees.
struct SiloStatus {
    std::string silo;
    bool never = true;           // some tree was never backed up successfully to this silo
    int64_t last_success = 0;    // unix seconds: every tree is backed up at least as of this run's end
    int64_t covered_since_ns = 0;  // start of that oldest successful run: later changes are pending
    int64_t last_attempt = 0;    // unix seconds of the most recent attempt (any tree)
    bool last_attempt_ok = true;
    std::string last_error;
};

std::vector<SiloStatus> silo_statuses(const GlobalConfig& g, const std::vector<std::string>& trees);
