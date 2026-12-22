#include "client/session.h"
#include "common/log.h"
#include "common/net.h"
#include "common/tls.h"
#include "common/util.h"
#include "common/wire.h"

#include <stdarg.h>
#include <stdio.h>

#include <openssl/ssl.h>

#include <condition_variable>
#include <deque>
#include <set>
#include <thread>

static const int CONNECT_TIMEOUT_MS = 15000;
static const int STALL_TIMEOUT_S = 180;
static const int SYNC_TIMEOUT_MS = 60000;
// How long a connection kept from the previous tree may take to answer.
static const int REUSE_CHECK_TIMEOUT_MS = 5000;
static const size_t MAX_DIRS_IN_FLIGHT = 16;
static const size_t MAX_OUTPUT_BACKLOG = 4u << 20;
// Uploads sent but not yet confirmed. The silo confirms in batches once they
// are safely on its disk (group commit: up to 1024 files or 64 MB, or after
// 200 ms), so the window must hold more than one such batch.
static const size_t MAX_UNACKED_UPLOADS = 4096;
static const uint64_t MAX_UNACKED_BYTES = 256u << 20;
// Small files of one directory travel together in UPLOAD_SMALL messages.
static const size_t SMALL_BATCH_FILES = 512;
static const size_t SMALL_BATCH_BYTES = 1u << 20;

// ---- shared helpers ---------------------------------------------------------

bool HashCache::get(const std::string& path, uint64_t size, int64_t mtime_ns, Sha256* out)
{
    std::lock_guard<std::mutex> lk(mu);
    auto it = items.find(path);
    if (it == items.end() || it->second.size != size || it->second.mtime_ns != mtime_ns) return false;
    *out = it->second.sha;
    return true;
}

void HashCache::put(const std::string& path, uint64_t size, int64_t mtime_ns, const Sha256& sha)
{
    std::lock_guard<std::mutex> lk(mu);
    items[path] = Item{size, mtime_ns, sha};
}

void Printer::emit(const std::string& text, bool is_error)
{
    std::lock_guard<std::mutex> lk(mu);
    if (sink) {
        sink(text, is_error);
        return;
    }
    FILE* f = is_error ? stderr : stdout;
    fprintf(f, "%s\n", text.c_str());
    fflush(f);
}

void Printer::line(const std::string& prefix, const char* fmt, ...)
{
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    emit(prefix + buf, false);
}

void Printer::error(const char* fmt, ...)
{
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    emit(buf, true);
}

static bool hello(Conn* c, const SiloEntry& silo, std::string* silo_name, std::string* err)
{
    HelloMsg h;
    h.username = silo.account;
    h.password = silo.password;
    h.software_version = BUP_VERSION_STRING;
    conn_queue(c, MSG_HELLO, encode(h));
    Frame f;
    if (!conn_recv(c, &f, 30000)) {
        *err = "no answer to login: " + c->err;
        return false;
    }
    if (f.type == MSG_ERROR) {
        ErrorMsg e;
        decode(f.payload, &e);
        *err = e.message;
        return false;
    }
    HelloOkMsg ok;
    if (f.type != MSG_HELLO_OK || !decode(f.payload, &ok)) {
        *err = "unexpected answer to login (is this a bup silo?)";
        return false;
    }
    if (ok.protocol != BUP_PROTOCOL_VERSION) {
        *err = "silo speaks protocol version " + std::to_string(ok.protocol) + ", this client " +
               std::to_string(BUP_PROTOCOL_VERSION) + "; upgrade the " +
               (ok.protocol > BUP_PROTOCOL_VERSION ? "client" : "silo");
        return false;
    }
    *silo_name = ok.silo_name;
    return true;
}

bool silo_connect(const SiloEntry& silo, SSL_CTX* ctx, Conn* c, std::string* silo_name, std::string* err)
{
    int fd = tcp_connect(silo.host, silo.port, CONNECT_TIMEOUT_MS, err);
    if (fd < 0) return false;
    c->peer = silo.host + ":" + std::to_string(silo.port);
    if (!conn_start(c, fd, ctx, false, CONNECT_TIMEOUT_MS)) {
        *err = c->err;
        conn_close(c);
        return false;
    }
    std::string fp = conn_peer_fingerprint(c);
    if (silo.fingerprint.empty() || fp != silo.fingerprint) {
        *err = "silo certificate fingerprint mismatch!\n  expected " +
               (silo.fingerprint.empty() ? std::string("(none pinned)") : silo.fingerprint) + "\n  got      " + fp +
               "\nIf the silo was legitimately reinstalled, re-add it with 'bup silo add'.";
        conn_close(c);
        return false;
    }
    if (!hello(c, silo, silo_name, err)) {
        conn_close(c);
        return false;
    }
    return true;
}

void silo_disconnect(Conn* c)
{
    conn_queue(c, MSG_BYE, std::string());
    Frame f;
    conn_recv(c, &f, 5000);
    conn_close(c);
}

bool silo_probe_fingerprint(const std::string& host, uint16_t port, std::string* fingerprint, std::string* err)
{
    SSL_CTX* ctx = tls_client_ctx(err);
    if (!ctx) return false;
    int fd = tcp_connect(host, port, CONNECT_TIMEOUT_MS, err);
    bool ok = false;
    if (fd >= 0) {
        Conn c;
        if (conn_start(&c, fd, ctx, false, CONNECT_TIMEOUT_MS)) {
            *fingerprint = conn_peer_fingerprint(&c);
            ok = !fingerprint->empty();
        } else {
            *err = c.err;
        }
        conn_close(&c);
    }
    SSL_CTX_free(ctx);
    return ok;
}

// ---- hashing worker -----------------------------------------------------------

struct HashJob {
    uint32_t req_id;
    size_t dir;
    std::vector<size_t> idx;
};

struct HashDone {
    HashesMsg msg;
    std::vector<size_t> idx;     // entry index per msg item
    std::vector<size_t> failed;  // entries that could not be hashed
    size_t dir;
};

struct Hasher {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<HashJob> jobs;
    std::deque<HashDone> done;
    int busy = 0;
    bool stop = false;
    const std::atomic<bool>* cancel = nullptr;
    const ScanResult* scan = nullptr;
    HashCache* cache = nullptr;
    std::thread th;

    bool idle()
    {
        std::lock_guard<std::mutex> lk(mu);
        return jobs.empty() && done.empty() && busy == 0;
    }
};

static void hasher_main(Hasher* h)
{
    for (;;) {
        HashJob job;
        {
            std::unique_lock<std::mutex> lk(h->mu);
            h->cv.wait(lk, [&] { return h->stop || !h->jobs.empty(); });
            if (h->stop) return;
            job = h->jobs.front();
            h->jobs.pop_front();
            h->busy++;
        }
        const DirJob& dj = h->scan->dirs[job.dir];
        HashDone d;
        d.dir = job.dir;
        d.msg.req_id = job.req_id;
        d.msg.dir = wire_path(dj.dir);
        for (size_t i : job.idx) {
            const LocalEntry& e = dj.entries[i];
            if (h->cancel && *h->cancel) {
                d.failed.push_back(i);
                continue;
            }
            HashItem it;
            it.name = e.w.name;
            it.size = e.w.size;
            it.mtime_ns = e.w.mtime_ns;
            it.btime_ns = e.w.btime_ns;
            if (!h->cache->get(e.local_path, e.w.size, e.w.mtime_ns, &it.sha)) {
                uint64_t got = 0;
                if (!sha256_file(e.local_path, &it.sha, &got, e.follow) || got != e.w.size) {
                    d.failed.push_back(i);  // vanished or changed since the scan
                    continue;
                }
                h->cache->put(e.local_path, e.w.size, e.w.mtime_ns, it.sha);
            }
            d.msg.items.push_back(it);
            d.idx.push_back(i);
        }
        std::lock_guard<std::mutex> lk(h->mu);
        h->done.push_back(std::move(d));
        h->busy--;
    }
}

// ---- backup session -----------------------------------------------------------

struct CurrentUpload {
    bool active = false;
    uint32_t id = 0;
    size_t dir = 0, idx = 0;
    int fd = -1;
    uint64_t sent = 0;
    uint64_t expected = 0;
    int64_t mtime_ns = 0;
    Sha256Hasher hasher;
    double started = 0, last_report = 0;
};

// The state of backing up one tree over a connection.
struct Session {
    explicit Session(Conn& c) : conn(c) {}
    const SiloEntry* silo;
    const ScanResult* scan;
    Printer* out;
    BackupStats* st;
    std::string prefix;
    Conn& conn;
    Hasher hasher;

    size_t next_dir = 0;
    uint32_t next_req = 1;
    std::map<uint32_t, size_t> dirs_in_flight;
    std::map<uint32_t, HashDone> hashes_in_flight;
    std::deque<std::pair<size_t, size_t>> upload_queue;  // files sent with UPLOAD_BEGIN/DATA/END
    std::deque<std::pair<size_t, size_t>> small_queue;   // files sent in UPLOAD_SMALL
    struct InFlight {
        size_t dir, idx;
        uint64_t bytes;
        bool large;  // sent with UPLOAD_BEGIN (counted in sizes_pending)
    };
    std::map<uint32_t, InFlight> uploads_in_flight;  // sent, not yet confirmed
    uint64_t unacked_bytes = 0;
    CurrentUpload cur;
    std::string fatal;
    const std::atomic<bool>* cancel = nullptr;

    // Same-content files inside one backup run: when the silo asks for a file
    // whose size matches an upload already under way, wait for that upload
    // and then offer the hash instead, so identical copies are sent once.
    std::map<uint64_t, int> sizes_pending;  // uploads queued/in flight per size
    std::set<uint64_t> sizes_seen;
    std::deque<std::pair<size_t, size_t>> deferred;
};

static const LocalEntry& entry(Session* s, size_t dir, size_t idx) { return s->scan->dirs[dir].entries[idx]; }

static void report(Session* s, const char* what, const LocalEntry& e, const std::string& extra = "")
{
    s->out->line(s->prefix, "%-10s %s%s", what, native_path(e.local_path).c_str(), extra.c_str());
}

static void queue_upload(Session* s, size_t dir, size_t idx)
{
    uint64_t size = entry(s, dir, idx).w.size;
    s->sizes_seen.insert(size);
    s->sizes_pending[size]++;
    s->upload_queue.push_back({dir, idx});
}

static bool is_small(const LocalEntry& e) { return e.w.size < BUP_SMALL_FILE_MAX; }

// May another upload start? At least one is always allowed, however large.
static bool window_open(Session* s)
{
    return s->uploads_in_flight.empty() ||
           (s->uploads_in_flight.size() < MAX_UNACKED_UPLOADS && s->unacked_bytes < MAX_UNACKED_BYTES);
}

static void upload_settled(Session* s, const LocalEntry& e)
{
    auto it = s->sizes_pending.find(e.w.size);
    if (it != s->sizes_pending.end() && --it->second <= 0) s->sizes_pending.erase(it);
}

static void submit_hash_job(Session* s, const HashJob& job)
{
    std::lock_guard<std::mutex> lk(s->hasher.mu);
    s->hasher.jobs.push_back(job);
    s->hasher.cv.notify_one();
}

// Turns deferred possible-duplicates into hash requests once no upload of
// the same size is pending any more.
static void release_deferred(Session* s)
{
    std::map<size_t, HashJob> jobs;
    for (auto it = s->deferred.begin(); it != s->deferred.end();) {
        if (s->sizes_pending.count(entry(s, it->first, it->second).w.size)) {
            ++it;
            continue;
        }
        HashJob& j = jobs[it->first];
        j.dir = it->first;
        j.idx.push_back(it->second);
        it = s->deferred.erase(it);
    }
    for (auto& kv : jobs) {
        kv.second.req_id = s->next_req++;
        submit_hash_job(s, kv.second);
    }
}

static void handle_dir_result(Session* s, const DirResultMsg& r)
{
    auto it = s->dirs_in_flight.find(r.req_id);
    if (it == s->dirs_in_flight.end()) {
        s->fatal = "silo answered an unknown request";
        return;
    }
    size_t dir = it->second;
    s->dirs_in_flight.erase(it);
    const DirJob& dj = s->scan->dirs[dir];
    if (r.actions.size() != dj.entries.size()) {
        s->fatal = "silo answered with a wrong number of entries";
        return;
    }
    if (r.archived) {
        s->st->archived += r.archived;
        s->out->line(s->prefix, "%-10s %u entr%s in %s (deleted locally, kept as versions on the silo)", "archived",
                     r.archived, r.archived == 1 ? "y" : "ies", native_path(dj.dir).c_str());
    }
    HashJob job{s->next_req++, dir, {}};
    for (size_t i = 0; i < r.actions.size(); i++) {
        const LocalEntry& e = dj.entries[i];
        switch (r.actions[i]) {
        case ACT_UNCHANGED:
            if (e.w.type != ENT_DIR) {
                s->st->unchanged++;
                if (s->out->show_unchanged) report(s, "unchanged", e);
            }
            break;
        case ACT_NEED_HASH: job.idx.push_back(i); break;
        case ACT_NEED_UPLOAD:
            // The silo deduplicates small files itself when it stores them.
            if (is_small(e)) s->small_queue.push_back({dir, i});
            else if (s->sizes_seen.count(e.w.size)) s->deferred.push_back({dir, i});
            else queue_upload(s, dir, i);
            break;
        case ACT_UPDATED:
            s->st->updated++;
            report(s, "symlink", e, " -> " + native_path(e.w.target));
            break;
        case ACT_DIR: break;
        default:
            s->st->failed++;
            report(s, "REJECTED", e, " (silo refused this entry)");
        }
    }
    if (!job.idx.empty()) submit_hash_job(s, job);
}

static void handle_hash_result(Session* s, const HashResultMsg& r)
{
    auto it = s->hashes_in_flight.find(r.req_id);
    if (it == s->hashes_in_flight.end() || r.actions.size() != it->second.idx.size()) {
        s->fatal = "silo answered an unknown hash request";
        return;
    }
    HashDone& d = it->second;
    for (size_t k = 0; k < r.actions.size(); k++) {
        const LocalEntry& e = entry(s, d.dir, d.idx[k]);
        switch (r.actions[k]) {
        case ACT_UPDATED:
            s->st->unchanged++;
            if (s->out->show_unchanged) report(s, "unchanged", e, " (content identical, timestamps updated)");
            break;
        case ACT_LINKED:
            s->st->linked++;
            report(s, "dedup", e, " (identical content already on silo, not re-sent)");
            break;
        case ACT_NEED_UPLOAD:
            if (is_small(e)) s->small_queue.push_back({d.dir, d.idx[k]});
            else queue_upload(s, d.dir, d.idx[k]);
            break;
        default:
            s->st->failed++;
            report(s, "REJECTED", e, " (silo refused this file)");
        }
    }
    s->hashes_in_flight.erase(it);
}

static void handle_upload_result(Session* s, const UploadResult& r)
{
    auto it = s->uploads_in_flight.find(r.upload_id);
    if (it == s->uploads_in_flight.end()) {
        s->fatal = "silo answered an unknown upload";
        return;
    }
    Session::InFlight f = it->second;
    s->uploads_in_flight.erase(it);
    s->unacked_bytes -= f.bytes;
    const LocalEntry& e = entry(s, f.dir, f.idx);
    if (f.large) upload_settled(s, e);
    if (!r.ok) {
        s->st->failed++;
        report(s, "FAILED", e, " (" + r.message + ")");
        return;
    }
    switch (r.action) {
    case ACT_LINKED:
        s->st->linked++;
        report(s, "dedup", e, " (identical content already on silo, not stored again)");
        break;
    case ACT_UPDATED:
        s->st->unchanged++;
        if (s->out->show_unchanged) report(s, "unchanged", e, " (content identical, timestamps updated)");
        break;
    default:
        s->st->uploaded++;
        s->st->bytes_uploaded += f.bytes;
        report(s, "uploaded", e, " (" + human_bytes(f.bytes) + ")");
    }
}

// Reads a whole small file. Returns 1 with the content, 0 if the file has
// grown to BUP_SMALL_FILE_MAX or more since the scan (send it the normal
// way), -1 with *why on error.
static int read_small(const LocalEntry& e, std::string* data, int64_t* mtime_ns, bool* changed, std::string* why)
{
    int fd = os_open_read(e.local_path, e.follow);
    if (fd < 0) {
        *why = errno_str();
        return -1;
    }
    FileInfo fi;
    if (!os_fstat(fd, &fi) || fi.kind != FK_FILE) {
        *why = "not a regular file any more";
        os_close(fd);
        return -1;
    }
    if (fi.size >= BUP_SMALL_FILE_MAX) {
        os_close(fd);
        return 0;
    }
    data->resize(BUP_SMALL_FILE_MAX);
    size_t got = 0;
    int64_t n = 0;
    while (got < data->size() && (n = os_read(fd, &(*data)[got], data->size() - got)) > 0) got += (size_t)n;
    if (n < 0) *why = errno_str();
    FileInfo after;
    *changed = os_fstat(fd, &after) && after.mtime_ns != fi.mtime_ns;
    os_close(fd);
    if (n < 0) return -1;
    if (got >= BUP_SMALL_FILE_MAX) return 0;  // grew while being read
    data->resize(got);
    *mtime_ns = fi.mtime_ns;
    return 1;
}

// Sends queued small files, a directory's worth per UPLOAD_SMALL message.
static void send_small_batches(Session* s)
{
    while (!s->small_queue.empty() && window_open(s) && conn_pending_output(&s->conn) < MAX_OUTPUT_BACKLOG) {
        size_t dir = s->small_queue.front().first;
        UploadSmallMsg m;
        m.dir = wire_path(s->scan->dirs[dir].dir);
        size_t bytes = 0;
        while (!s->small_queue.empty() && s->small_queue.front().first == dir && m.files.size() < SMALL_BATCH_FILES &&
               bytes < SMALL_BATCH_BYTES && s->uploads_in_flight.size() < MAX_UNACKED_UPLOADS) {
            size_t idx = s->small_queue.front().second;
            s->small_queue.pop_front();
            const LocalEntry& e = entry(s, dir, idx);
            SmallFile f;
            bool changed = false;
            std::string why;
            int r = read_small(e, &f.data, &f.mtime_ns, &changed, &why);
            if (r == 0) {
                queue_upload(s, dir, idx);
                continue;
            }
            if (r < 0) {
                s->st->failed++;
                report(s, "FAILED", e, " (cannot read: " + why + ")");
                continue;
            }
            if (changed) report(s, "note", e, " changed while uploading; the next backup will catch up");
            f.upload_id = s->next_req++;
            f.name = e.w.name;
            f.btime_ns = e.w.btime_ns;
            bytes += f.data.size();
            s->uploads_in_flight[f.upload_id] = Session::InFlight{dir, idx, f.data.size(), false};
            s->unacked_bytes += f.data.size();
            m.files.push_back(std::move(f));
        }
        if (!m.files.empty()) conn_queue(&s->conn, MSG_UPLOAD_SMALL, encode(m));
    }
}

static void start_upload(Session* s)
{
    while (!s->upload_queue.empty()) {
        auto [dir, idx] = s->upload_queue.front();
        s->upload_queue.pop_front();
        const LocalEntry& e = entry(s, dir, idx);
        int fd = os_open_read(e.local_path, e.follow);
        FileInfo fi;
        if (fd < 0 || !os_fstat(fd, &fi) || fi.kind != FK_FILE) {
            std::string why = errno_str();
            if (fd >= 0) os_close(fd);
            upload_settled(s, e);
            s->st->failed++;
            report(s, "FAILED", e, " (cannot read: " + why + ")");
            continue;
        }
        CurrentUpload& u = s->cur;
        u.active = true;
        u.id = s->next_req++;
        u.dir = dir;
        u.idx = idx;
        u.fd = fd;
        u.sent = 0;
        u.expected = fi.size;
        u.mtime_ns = fi.mtime_ns;
        u.hasher.finish();
        u.started = u.last_report = monotonic_seconds();
        UploadBeginMsg b;
        b.upload_id = u.id;
        b.dir = wire_path(s->scan->dirs[dir].dir);
        b.name = e.w.name;
        b.size = u.expected;
        b.mtime_ns = u.mtime_ns;
        b.btime_ns = e.w.btime_ns;
        conn_queue(&s->conn, MSG_UPLOAD_BEGIN, encode(b));
        return;
    }
}

static void continue_upload(Session* s)
{
    static thread_local char buf[BUP_UPLOAD_CHUNK];
    CurrentUpload& u = s->cur;
    while (u.active && conn_pending_output(&s->conn) < MAX_OUTPUT_BACKLOG) {
        int64_t n = os_read(u.fd, buf, sizeof buf);
        if (n > 0) {
            u.hasher.update(buf, (size_t)n);
            u.sent += (uint64_t)n;
            conn_queue(&s->conn, MSG_UPLOAD_DATA, encode_upload_data(u.id, buf, (size_t)n));
            double now = monotonic_seconds();
            if (u.expected >= (16u << 20) && now - u.last_report >= 2.0) {
                u.last_report = now;
                const LocalEntry& e = entry(s, u.dir, u.idx);
                s->out->line(s->prefix, "%-10s %s %3d%% of %s (%s/s)", "uploading", native_path(e.local_path).c_str(),
                             (int)(100.0 * u.sent / u.expected), human_bytes(u.expected).c_str(),
                             human_bytes((uint64_t)(u.sent / (now - u.started + 1e-9))).c_str());
            }
            continue;
        }
        UploadEndMsg end;
        end.upload_id = u.id;
        end.size = u.sent;
        end.sha = u.hasher.finish();
        end.mtime_ns = u.mtime_ns;
        end.aborted = n < 0 ? 1 : 0;
        FileInfo fi;
        if (n == 0 && os_fstat(u.fd, &fi) && fi.mtime_ns != u.mtime_ns)
            report(s, "note", entry(s, u.dir, u.idx), " changed while uploading; the next backup will catch up");
        os_close(u.fd);
        u.fd = -1;
        u.active = false;
        conn_queue(&s->conn, MSG_UPLOAD_END, encode(end));
        s->uploads_in_flight[u.id] = Session::InFlight{u.dir, u.idx, u.sent, true};
        s->unacked_bytes += u.sent;
    }
}

static bool all_done(Session* s)
{
    return s->next_dir == s->scan->dirs.size() && s->dirs_in_flight.empty() && s->hashes_in_flight.empty() &&
           s->deferred.empty() && s->upload_queue.empty() && s->small_queue.empty() && !s->cur.active &&
           s->uploads_in_flight.empty() && s->hasher.idle();
}

static void run_loop(Session* s)
{
    double last_activity = monotonic_seconds();
    uint64_t last_bytes = 0;
    while (s->fatal.empty() && !all_done(s)) {
        // 1. Keep a window of directory listings in flight.
        while (s->dirs_in_flight.size() < MAX_DIRS_IN_FLIGHT && s->next_dir < s->scan->dirs.size() &&
               conn_pending_output(&s->conn) < MAX_OUTPUT_BACKLOG) {
            const DirJob& dj = s->scan->dirs[s->next_dir];
            DirListMsg m;
            m.req_id = s->next_req++;
            m.dir = wire_path(dj.dir);
            m.dir_mtime_ns = dj.mtime_ns;
            for (const LocalEntry& e : dj.entries) m.entries.push_back(e.w);
            conn_queue(&s->conn, MSG_DIR_LIST, encode(m));
            s->dirs_in_flight[m.req_id] = s->next_dir++;
        }
        // 2. Forward finished hash batches.
        bool hashing;
        {
            std::lock_guard<std::mutex> lk(s->hasher.mu);
            while (!s->hasher.done.empty()) {
                HashDone d = std::move(s->hasher.done.front());
                s->hasher.done.pop_front();
                for (size_t i : d.failed) {
                    s->st->failed++;
                    report(s, "FAILED", entry(s, d.dir, i), " (changed or vanished during backup)");
                }
                if (d.msg.items.empty()) continue;
                conn_queue(&s->conn, MSG_HASHES, encode(d.msg));
                uint32_t id = d.msg.req_id;
                s->hashes_in_flight[id] = std::move(d);
            }
            hashing = !s->hasher.jobs.empty() || s->hasher.busy > 0;
        }
        release_deferred(s);
        // 3. Send content: small files in batches, larger ones streamed one at
        // a time, as many as the window of unconfirmed uploads allows.
        send_small_batches(s);
        continue_upload(s);
        while (!s->cur.active && !s->upload_queue.empty() && window_open(s) &&
               conn_pending_output(&s->conn) < MAX_OUTPUT_BACKLOG) {
            start_upload(s);
            continue_upload(s);
        }

        // 4. Network I/O.
        bool io_ok = conn_pump(&s->conn, hashing ? 10 : 200);
        Frame f;
        bool bad = false;
        while (s->fatal.empty() && conn_pop(&s->conn, &f, &bad)) {
            switch (f.type) {
            case MSG_DIR_RESULT: {
                DirResultMsg r;
                if (!decode(f.payload, &r)) s->fatal = "malformed DIR_RESULT";
                else handle_dir_result(s, r);
                break;
            }
            case MSG_HASH_RESULT: {
                HashResultMsg r;
                if (!decode(f.payload, &r)) s->fatal = "malformed HASH_RESULT";
                else handle_hash_result(s, r);
                break;
            }
            case MSG_UPLOAD_RESULTS: {
                UploadResultsMsg r;
                if (!decode(f.payload, &r)) {
                    s->fatal = "malformed UPLOAD_RESULTS";
                    break;
                }
                for (const UploadResult& u : r.results) {
                    handle_upload_result(s, u);
                    if (!s->fatal.empty()) break;
                }
                break;
            }
            case MSG_ERROR: {
                ErrorMsg e;
                decode(f.payload, &e);
                s->fatal = "silo error: " + e.message;
                break;
            }
            default: s->fatal = std::string("unexpected message ") + msg_type_name(f.type);
            }
        }
        if (bad) s->fatal = s->conn.err;
        // Frames received before a disconnect (e.g. an ERROR) were handled above.
        if (!io_ok && s->fatal.empty()) s->fatal = s->conn.err;
        if (s->cancel && *s->cancel && s->fatal.empty()) s->fatal = "backup cancelled";

        uint64_t bytes = s->conn.bytes_sent + s->conn.bytes_received;
        if (bytes != last_bytes || hashing) {
            last_bytes = bytes;
            last_activity = monotonic_seconds();
        } else if (monotonic_seconds() - last_activity > STALL_TIMEOUT_S) {
            s->fatal = "silo stopped responding";
        }
    }
    if (s->cur.active) {
        os_close(s->cur.fd);
        s->cur.active = false;
    }
}

static void link_drop(SiloLink* link)
{
    conn_close(&link->conn);
    link->conn = Conn();
    link->open = false;
}

// Asks the silo to complete everything sent so far and waits for the answer.
static bool link_sync(SiloLink* link, int timeout_ms)
{
    conn_queue(&link->conn, MSG_SYNC, std::string());
    Frame f;
    return conn_recv(&link->conn, &f, timeout_ms) && f.type == MSG_SYNC_OK;
}

// Makes sure the link has a working connection.
static bool link_open(SiloLink* link, Printer* out, const std::string& prefix, std::string* err)
{
    const SiloEntry& silo = *link->silo;
    if (link->open) {
        // The connection was idle while other silos finished and this tree was
        // scanned. The silo may have closed it (idle timeout, restart) or the
        // network may have dropped it silently, so try it first.
        if (link_sync(link, REUSE_CHECK_TIMEOUT_MS)) return true;
        LOGI("silo %s: idle connection lost (%s), reconnecting", silo.name.c_str(), link->conn.err.c_str());
        link_drop(link);
    }
    if (!link->ctx) link->ctx = tls_client_ctx(err);
    if (!link->ctx) return false;
    std::string silo_name;
    if (!silo_connect(silo, link->ctx, &link->conn, &silo_name, err)) {
        link_drop(link);
        return false;
    }
    link->open = true;
    out->line(prefix, "connected to silo '%s' at %s:%u", silo_name.c_str(), silo.host.c_str(), silo.port);
    return true;
}

void silo_link_close(SiloLink* link)
{
    if (link->open) {
        silo_disconnect(&link->conn);
        link_drop(link);
    }
    if (link->ctx) SSL_CTX_free(link->ctx);
    link->ctx = nullptr;
}

void backup_to_silo(SiloLink* link, const ScanResult& scan, HashCache* cache, Printer* out, BackupStats* st,
                    const std::atomic<bool>* cancel)
{
    const SiloEntry& silo = *link->silo;
    *st = BackupStats();
    st->started_ns = now_ns();
    st->started = st->started_ns / 1000000000LL;
    st->files = scan.files;
    std::string prefix = "[" + silo.name + "] ";
    std::string err;
    LOGI("backup of %s to silo %s (%s:%u)", scan.top.c_str(), silo.name.c_str(), silo.host.c_str(), silo.port);
    if (!link_open(link, out, prefix, &err)) {
        st->error = err;
        st->finished = now_seconds();
        LOGE("silo %s: %s", silo.name.c_str(), err.c_str());
        return;
    }
    uint64_t wire_before = link->conn.bytes_sent + link->conn.bytes_received;
    Session* s = new Session(link->conn);
    s->silo = &silo;
    s->scan = &scan;
    s->out = out;
    s->st = st;
    s->prefix = prefix;
    s->cancel = cancel;

    s->hasher.scan = &scan;
    s->hasher.cache = cache;
    s->hasher.cancel = cancel;
    s->hasher.th = std::thread(hasher_main, &s->hasher);

    run_loop(s);

    {
        std::lock_guard<std::mutex> lk(s->hasher.mu);
        s->hasher.stop = true;
        s->hasher.cv.notify_all();
    }
    s->hasher.th.join();

    // The tree counts as backed up only after the silo confirmed this.
    if (s->fatal.empty() && !link_sync(link, SYNC_TIMEOUT_MS)) s->fatal = "silo did not confirm the end of the backup";
    st->bytes_on_wire = link->conn.bytes_sent + link->conn.bytes_received - wire_before;
    st->ok = s->fatal.empty() && st->failed == 0;
    if (!s->fatal.empty()) st->error = s->fatal;
    else if (st->failed) st->error = std::to_string(st->failed) + " file(s) could not be backed up";
    st->finished = now_seconds();
    LOGI("silo %s finished: ok=%d %s", silo.name.c_str(), st->ok, st->error.c_str());
    // After a failure, requests may still be under way: the next tree needs a
    // new connection.
    if (!s->fatal.empty()) link_drop(link);
    delete s;
}
