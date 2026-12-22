// Client side of the backup protocol: one session per silo.
#pragma once

#include "client/config.h"
#include "client/scan.h"
#include "common/net.h"
#include "common/os.h"
#include "common/sha256.h"

#include <stdint.h>

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>


// SHA-256 results shared between the sessions of one backup run, so a file
// is hashed once even when several silos ask for it.
struct HashCache {
    struct Item {
        uint64_t size;
        int64_t mtime_ns;
        Sha256 sha;
    };
    std::mutex mu;
    std::map<std::string, Item> items;
    bool get(const std::string& path, uint64_t size, int64_t mtime_ns, Sha256* out);
    void put(const std::string& path, uint64_t size, int64_t mtime_ns, const Sha256& sha);
};

// Thread-safe progress output with a per-silo prefix. Without a sink, lines
// go to stdout and errors to stderr; the UI installs a sink instead.
struct Printer {
    std::mutex mu;
    bool show_unchanged = false;  // list files that needed no transfer (--verbose)
    std::function<void(const std::string& line, bool is_error)> sink;
    void line(const std::string& prefix, const char* fmt, ...) BUP_PRINTF(3, 4);
    void error(const char* fmt, ...) BUP_PRINTF(2, 3);
    void emit(const std::string& text, bool is_error);
};

struct BackupStats {
    bool ok = false;
    std::string error;
    int64_t started = 0;  // unix seconds
    int64_t started_ns = 0;
    int64_t finished = 0;
    uint64_t files = 0;
    uint64_t unchanged = 0;
    uint64_t uploaded = 0;
    uint64_t linked = 0;  // deduplicated on the silo, no transfer
    uint64_t updated = 0;  // metadata-only change or symlink
    uint64_t failed = 0;
    uint64_t archived = 0;  // deleted locally -> moved to history on the silo
    uint64_t bytes_uploaded = 0;
    uint64_t bytes_on_wire = 0;
};

// Connects and logs in. On success returns true with an open connection.
bool silo_connect(const SiloEntry& silo, SSL_CTX* ctx, Conn* c, std::string* silo_name, std::string* err);

// Ends a session politely (BYE / BYE_OK) and closes the connection.
void silo_disconnect(Conn* c);

// Fetches the certificate fingerprint of a silo without logging in.
bool silo_probe_fingerprint(const std::string& host, uint16_t port, std::string* fingerprint, std::string* err);

// The connection to one silo during a backup run. It is opened when the first
// tree is ready to be sent, and then reused for the other trees.
struct SiloLink {
    const SiloEntry* silo = nullptr;
    SSL_CTX* ctx = nullptr;
    Conn conn;
    bool open = false;
};

// Backs up `scan` to one silo, connecting if needed. The link stays open for
// the next tree unless the connection failed or the backup was cancelled.
// Setting *cancel aborts the backup.
void backup_to_silo(SiloLink* link, const ScanResult& scan, HashCache* cache, Printer* out, BackupStats* st,
                    const std::atomic<bool>* cancel = nullptr);

// Ends the session, if one is open, and frees the link's resources.
void silo_link_close(SiloLink* link);
