#include "silo/server.h"
#include "common/log.h"
#include "common/net.h"
#include "common/tls.h"
#include "common/util.h"
#include "common/wire.h"
#include "silo/silo_config.h"
#include "silo/store.h"

#include <stdarg.h>
#include <stdio.h>

#include <openssl/ssl.h>

#include <mutex>
#include <thread>
#include <utility>
#include <vector>

static std::mutex g_out_mutex;

static void say(const char* fmt, ...) BUP_PRINTF(1, 2);
static void say(const char* fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_out_mutex);
    printf("%s %s\n", format_local_time(now_seconds()).c_str(), buf);
    fflush(stdout);
    LOGI("%s", buf);
}

struct ServerShared {
    SiloStore* store;
    SSL_CTX* ctx;
    std::string config_path;
    std::string silo_name;
    int idle_timeout_ms;
    std::atomic<bool>* stop;
    std::atomic<int> active{0};
};

struct Upload {
    bool active = false;
    uint32_t id = 0;
    std::string reldir;
    UploadBeginMsg begin;
    std::string tmp_path;
    int fd = -1;
    uint64_t received = 0;
    bool write_failed = false;
    Sha256Hasher hasher;
};

static void send_error(Conn* c, uint32_t code, const std::string& msg)
{
    ErrorMsg e;
    e.code = code;
    e.message = msg;
    conn_queue(c, MSG_ERROR, encode(e));
    conn_flush(c, 5000);
}

static void upload_discard(Upload* u)
{
    if (u->fd >= 0) os_close(u->fd);
    if (!u->tmp_path.empty()) os_unlink(u->tmp_path);
    u->fd = -1;
    u->tmp_path.clear();
    u->active = false;
}

enum RecvResult { RECV_FRAME, RECV_RESULTS, RECV_FAILED };

// Waits for the next frame. Returns RECV_RESULTS early when the commit
// thread has upload results for this session to send. Gives up after
// idle_ms without any traffic (not counting time spent waiting for commits)
// or when the server is shutting down.
static RecvResult session_recv(Conn* c, Frame* f, int idle_ms, std::atomic<bool>* stop, CommitSink* sink)
{
    double last = monotonic_seconds();
    uint64_t seen = c->bytes_received + c->bytes_sent;
    for (;;) {
        bool bad;
        if (conn_pop(c, f, &bad)) return RECV_FRAME;
        if (bad) return RECV_FAILED;
        if (*stop) {
            c->err = "silo shutting down";
            return RECV_FAILED;
        }
        size_t pending;
        {
            std::lock_guard<std::mutex> lk(sink->mu);
            if (!sink->done.empty()) return RECV_RESULTS;
            pending = sink->pending;
        }
        // While commits are outstanding, look for their results often.
        if (!conn_pump(c, pending ? 5 : 500)) return RECV_FAILED;
        uint64_t now_seen = c->bytes_received + c->bytes_sent;
        if (now_seen != seen || pending) {
            seen = now_seen;
            last = monotonic_seconds();
        } else if ((monotonic_seconds() - last) * 1000 > idle_ms) {
            c->err = "idle timeout";
            return RECV_FAILED;
        }
    }
}

// Queues the upload results that are ready as one UPLOAD_RESULTS message.
static void send_results(Conn* c, CommitSink* sink, std::vector<UploadResult>* ready)
{
    {
        std::lock_guard<std::mutex> lk(sink->mu);
        for (UploadResult& r : sink->done) ready->push_back(std::move(r));
        sink->done.clear();
    }
    if (ready->empty()) return;
    UploadResultsMsg m;
    m.results.swap(*ready);
    conn_queue(c, MSG_UPLOAD_RESULTS, encode(m));
}

static UploadResult failed_upload(uint32_t id, const std::string& why)
{
    UploadResult r;
    r.upload_id = id;
    r.message = why;
    return r;
}

// Returns the account name on success, "" on failure (error already sent).
static std::string handshake_hello(ServerShared* sh, Conn* c)
{
    Frame f;
    if (!conn_recv(c, &f, 30000)) return "";
    HelloMsg h;
    if (f.type != MSG_HELLO || !decode(f.payload, &h) || h.magic != BUP_MAGIC) {
        send_error(c, ERR_PROTOCOL, "not a bup client");
        return "";
    }
    if (h.protocol != BUP_PROTOCOL_VERSION) {
        send_error(c, ERR_VERSION,
                   "protocol version mismatch: silo speaks version " + std::to_string(BUP_PROTOCOL_VERSION) +
                       ", client speaks version " + std::to_string(h.protocol) + "; upgrade the " +
                       (h.protocol < BUP_PROTOCOL_VERSION ? "client" : "silo"));
        say("%s: rejected client with protocol version %u", c->peer.c_str(), h.protocol);
        return "";
    }
    if (h.case_sensitive && !sh->store->case_sensitive) {
        send_error(c, ERR_CASE_SENSITIVITY,
                   "This silo runs on a case insensitive filesystem and this client has a case sensitive filesystem.");
        say("%s: rejected client with a case sensitive filesystem", c->peer.c_str());
        return "";
    }
    // Re-read the account list on every login so 'bups adduser' takes
    // effect without a restart.
    SiloConfig cfg;
    std::string err;
    bool ok = load_silo_config(sh->config_path, &cfg, &err) && valid_account_name(h.username) &&
              silo_check_password(cfg, h.username, h.password);
    if (!ok) {
        say("%s: login failed for account '%s'", c->peer.c_str(), h.username.c_str());
        os_sleep_ms(1000);  // slow down password guessing
        send_error(c, ERR_AUTH, "login failed: unknown account or wrong password");
        return "";
    }
    HelloOkMsg ok_msg;
    ok_msg.silo_name = sh->silo_name;
    ok_msg.software_version = BUP_VERSION_STRING;
    conn_queue(c, MSG_HELLO_OK, encode(ok_msg));
    return h.username;
}

static void run_session(ServerShared* sh, int fd, std::string peer)
{
    Conn c;
    c.peer = peer;
    SiloStore* store = sh->store;
    LOGI("%s: connection accepted", peer.c_str());
    if (!conn_start(&c, fd, sh->ctx, true, 30000)) {
        LOGW("%s: %s", peer.c_str(), c.err.c_str());
        conn_close(&c);
        sh->active--;
        return;
    }
    std::string account = handshake_hello(sh, &c);
    if (account.empty()) {
        conn_close(&c);
        sh->active--;
        return;
    }
    say("%s: '%s' logged in", peer.c_str(), account.c_str());

    std::vector<std::pair<std::string, int64_t>> dir_mtimes;
    Upload up;
    // Uploads are confirmed after the commit thread stored them durably.
    std::shared_ptr<CommitSink> sink = std::make_shared<CommitSink>();
    std::vector<UploadResult> ready;  // results decided in this thread (failures)
    uint64_t n_dirs = 0, n_uploads = 0, upload_bytes = 0;
    bool clean_exit = false;
    std::string fatal;
    double started = monotonic_seconds();

    while (!*sh->stop) {
        send_results(&c, sink.get(), &ready);
        Frame f;
        RecvResult got = session_recv(&c, &f, sh->idle_timeout_ms, sh->stop, sink.get());
        if (got == RECV_RESULTS) continue;
        if (got == RECV_FAILED) {
            fatal = c.err;
            break;
        }
        LOGD("%s: <- %s (%zu bytes)", peer.c_str(), msg_type_name(f.type), f.payload.size());
        bool bad = false;
        switch (f.type) {
        case MSG_DIR_LIST: {
            DirListMsg m;
            std::string rel;
            if (!decode(f.payload, &m) || !store_map_dir(account, m.dir, &rel)) {
                bad = true;
                break;
            }
            DirResultMsg r;
            store_dir_list(store, rel, m, &r);
            dir_mtimes.push_back({rel, m.dir_mtime_ns});
            conn_queue(&c, MSG_DIR_RESULT, encode(r));
            n_dirs++;
            break;
        }
        case MSG_HASHES: {
            HashesMsg m;
            std::string rel;
            if (!decode(f.payload, &m) || !store_map_dir(account, m.dir, &rel)) {
                bad = true;
                break;
            }
            HashResultMsg r;
            store_hashes(store, rel, m, &r);
            conn_queue(&c, MSG_HASH_RESULT, encode(r));
            break;
        }
        case MSG_UPLOAD_BEGIN: {
            if (up.active) {
                bad = true;
                break;
            }
            if (!decode(f.payload, &up.begin) || !store_map_dir(account, up.begin.dir, &up.reldir)) {
                bad = true;
                break;
            }
            up.active = true;
            up.id = up.begin.upload_id;
            up.received = 0;
            up.write_failed = false;
            up.hasher.finish();  // reset
            up.tmp_path = store_new_tmp(store, &up.fd);
            if (up.tmp_path.empty()) {
                up.write_failed = true;
                LOGE("cannot create upload temp file: %s", errno_str().c_str());
            }
            break;
        }
        case MSG_UPLOAD_DATA: {
            uint32_t id;
            size_t off, len;
            if (!up.active || !decode_upload_data(f.payload, &id, &off, &len) || id != up.id) {
                bad = true;
                break;
            }
            up.hasher.update(f.payload.data() + off, len);
            up.received += len;
            if (!up.write_failed && !os_write_all(up.fd, f.payload.data() + off, len)) {
                up.write_failed = true;
                LOGE("write to %s failed: %s", up.tmp_path.c_str(), errno_str().c_str());
            }
            break;
        }
        case MSG_UPLOAD_END: {
            UploadEndMsg m;
            if (!up.active || !decode(f.payload, &m) || m.upload_id != up.id) {
                bad = true;
                break;
            }
            Sha256 got = up.hasher.finish();
            if (m.aborted) {
                ready.push_back(failed_upload(up.id, "client aborted the upload"));
            } else if (up.write_failed) {
                ready.push_back(failed_upload(up.id, "silo could not write the file (disk full?)"));
            } else if (got != m.sha || up.received != m.size) {
                ready.push_back(failed_upload(up.id, "checksum mismatch"));
            } else {
                os_close(up.fd);  // no fsync: the commit thread syncs whole batches
                up.fd = -1;
                PendingCommit pc;
                pc.sink = sink;
                pc.upload_id = up.id;
                pc.reldir = up.reldir;
                pc.name = up.begin.name;
                pc.tmp_path = up.tmp_path;
                pc.size = up.received;
                pc.sha = got;
                pc.mtime_ns = m.mtime_ns;
                pc.btime_ns = up.begin.btime_ns;
                store_queue_commit(store, std::move(pc));
                up.tmp_path.clear();  // owned by the store now
                n_uploads++;
                upload_bytes += up.received;
            }
            upload_discard(&up);
            break;
        }
        case MSG_UPLOAD_SMALL: {
            UploadSmallMsg m;
            std::string rel;
            if (!decode(f.payload, &m) || !store_map_dir(account, m.dir, &rel)) {
                bad = true;
                break;
            }
            for (SmallFile& sf : m.files) {
                PendingCommit pc;
                pc.sink = sink;
                pc.upload_id = sf.upload_id;
                pc.reldir = rel;
                pc.name = sf.name;
                pc.size = sf.data.size();
                pc.sha = sha256_bytes(sf.data.data(), sf.data.size());
                pc.mtime_ns = sf.mtime_ns;
                pc.btime_ns = sf.btime_ns;
                if (store_has_object(store, pc.sha, pc.size)) {
                    pc.data = std::move(sf.data);  // nothing to write; kept in case the object vanishes
                } else {
                    int fd;
                    std::string tmp = store_new_tmp(store, &fd);
                    bool ok = !tmp.empty() && os_write_all(fd, sf.data.data(), sf.data.size());
                    if (fd >= 0) os_close(fd);
                    if (!ok) {
                        LOGE("cannot write upload temp file: %s", errno_str().c_str());
                        if (!tmp.empty()) os_unlink(tmp);
                        ready.push_back(failed_upload(sf.upload_id, "silo could not write the file (disk full?)"));
                        continue;
                    }
                    pc.tmp_path = tmp;
                }
                upload_bytes += pc.size;
                n_uploads++;
                store_queue_commit(store, std::move(pc));
            }
            break;
        }
        case MSG_SYNC:
        case MSG_BYE:
            if (up.active) {
                bad = true;
                break;
            }
            // Everything this client sent must be stored before the answer.
            store_commit_soon(store);
            if (!store_wait_commits(store, sink.get(), 600000)) {
                fatal = "storing the uploads took too long";
                break;
            }
            send_results(&c, sink.get(), &ready);
            store_apply_dir_mtimes(store, dir_mtimes);
            dir_mtimes.clear();
            store_sync(store);
            if (f.type == MSG_SYNC) {
                conn_queue(&c, MSG_SYNC_OK, std::string());
                break;
            }
            conn_queue(&c, MSG_BYE_OK, std::string());
            conn_flush(&c, 30000);
            clean_exit = true;
            break;
        default:
            bad = true;
        }
        if (!fatal.empty() && !bad) break;
        if (bad) {
            fatal = std::string("malformed or unexpected ") + msg_type_name(f.type) + " message";
            send_error(&c, ERR_PROTOCOL, fatal);
            break;
        }
        if (clean_exit) break;
        // Keep the reply backlog bounded if the client reads slowly.
        if (conn_pending_output(&c) > (8u << 20) && !conn_flush(&c, sh->idle_timeout_ms)) {
            fatal = c.err;
            break;
        }
    }
    if (*sh->stop && !clean_exit) send_error(&c, ERR_INTERNAL, "silo is shutting down");
    upload_discard(&up);
    // Store what was received even though the client went away: the next
    // backup then need not send it again. Directory times go last, because
    // placing files changes them.
    store_commit_soon(store);
    store_wait_commits(store, sink.get(), 600000);
    if (!dir_mtimes.empty()) store_apply_dir_mtimes(store, dir_mtimes);
    store_sync(store);
    say("%s: '%s' %s after %.1fs: %llu dirs, %llu files received (%s)%s%s", peer.c_str(), account.c_str(),
        clean_exit ? "finished" : "disconnected", monotonic_seconds() - started, (unsigned long long)n_dirs,
        (unsigned long long)n_uploads, human_bytes(upload_bytes).c_str(), fatal.empty() ? "" : ": ", fatal.c_str());
    conn_close(&c);
    sh->active--;
}

int run_server(const ServerOptions& opt, std::atomic<bool>* stop)
{
    SiloConfig cfg;
    std::string err;
    if (!load_silo_config(opt.config_path, &cfg, &err)) {
        fprintf(stderr, "bups: %s\n", err.c_str());
        return 1;
    }
    if (!os_exists(cfg.cert) || !os_exists(cfg.key)) {
        say("generating TLS certificate %s", native_path(cfg.cert).c_str());
        make_dirs(path_dirname(cfg.cert), 0700);
        if (!generate_self_signed_cert(cfg.cert, cfg.key, cfg.name, &err)) {
            fprintf(stderr, "bups: %s\n", err.c_str());
            return 1;
        }
    }
    SSL_CTX* ctx = tls_server_ctx(cfg.cert, cfg.key, &err);
    if (!ctx) {
        fprintf(stderr, "bups: %s\n", err.c_str());
        return 1;
    }
    SiloStore* store = new SiloStore();
    if (!store_open(store, cfg.root, &err)) {
        fprintf(stderr, "bups: %s\n", err.c_str());
        SSL_CTX_free(ctx);
        delete store;
        return 1;
    }
    uint16_t port = opt.port_override >= 0 ? (uint16_t)opt.port_override : cfg.port;
    int lfd = tcp_listen(cfg.bind, port, &err);
    if (lfd < 0) {
        fprintf(stderr, "bups: cannot listen on port %u: %s\n", port, err.c_str());
        store_close(store);
        SSL_CTX_free(ctx);
        delete store;
        return 1;
    }
    port = socket_local_port(lfd);
    if (!opt.port_file.empty()) write_file_atomic(opt.port_file, std::to_string(port) + "\n");
    say("silo '%s' serving %s on port %u (protocol v%u)", cfg.name.c_str(), native_path(cfg.root).c_str(), port,
        BUP_PROTOCOL_VERSION);
    say("certificate fingerprint %s", cert_file_fingerprint(cfg.cert).c_str());
    if (store->compression) say("%s transparent compression enabled on %s", store->compression, native_path(cfg.root).c_str());

    ServerShared sh;
    sh.store = store;
    sh.ctx = ctx;
    sh.config_path = opt.config_path;
    sh.silo_name = cfg.name;
    sh.idle_timeout_ms = opt.idle_timeout_ms;
    sh.stop = stop;

    while (!*stop) {
        if (!socket_wait_readable(lfd, 500)) continue;
        std::string peer;
        int fd = tcp_accept(lfd, &peer);
        if (fd < 0) continue;
        if (sh.active >= opt.max_sessions) {
            LOGW("%s: too many sessions, refusing", peer.c_str());
            socket_close(fd);
            continue;
        }
        sh.active++;
        std::thread(run_session, &sh, fd, peer).detach();
    }
    socket_close(lfd);
    say("shutting down, waiting for %d session(s)", sh.active.load());
    for (int i = 0; i < 300 && sh.active > 0; i++) os_sleep_ms(100);
    if (sh.active > 0) {
        // Sessions still blocked on I/O; leave them (the process exits).
        say("%d session(s) did not finish in time", sh.active.load());
        store_sync(store);
        return 0;
    }
    store_close(store);
    SSL_CTX_free(ctx);
    delete store;
    return 0;
}
