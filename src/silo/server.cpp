#include "silo/server.h"
#include "common/log.h"
#include "common/net.h"
#include "common/tls.h"
#include "common/util.h"
#include "common/wire.h"
#include "silo/silo_config.h"
#include "silo/store.h"

#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>

#include <openssl/ssl.h>

#include <mutex>
#include <thread>
#include <utility>
#include <vector>

static std::mutex g_out_mutex;

static void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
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
    if (u->fd >= 0) close(u->fd);
    if (!u->tmp_path.empty()) unlink(u->tmp_path.c_str());
    u->fd = -1;
    u->tmp_path.clear();
    u->active = false;
}

static bool write_all(int fd, const char* p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= (size_t)w;
    }
    return true;
}

// Waits for the next frame; gives up after idle_ms without any traffic or
// when the server is shutting down.
static bool session_recv(Conn* c, Frame* f, int idle_ms, std::atomic<bool>* stop)
{
    double last = monotonic_seconds();
    uint64_t seen = c->bytes_received + c->bytes_sent;
    for (;;) {
        bool bad;
        if (conn_pop(c, f, &bad)) return true;
        if (bad) return false;
        if (*stop) {
            c->err = "silo shutting down";
            return false;
        }
        if (!conn_pump(c, 500)) return false;
        uint64_t now_seen = c->bytes_received + c->bytes_sent;
        if (now_seen != seen) {
            seen = now_seen;
            last = monotonic_seconds();
        } else if ((monotonic_seconds() - last) * 1000 > idle_ms) {
            c->err = "idle timeout";
            return false;
        }
    }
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
    if (h.os != OS_LINUX) {
        send_error(c, ERR_OS, "this silo runs on Linux and accepts only Linux clients");
        return "";
    }
    // Re-read the account list on every login so 'bup_silo adduser' takes
    // effect without a restart.
    SiloConfig cfg;
    std::string err;
    bool ok = load_silo_config(sh->config_path, &cfg, &err) && valid_account_name(h.username) &&
              silo_check_password(cfg, h.username, h.password);
    if (!ok) {
        say("%s: login failed for account '%s'", c->peer.c_str(), h.username.c_str());
        sleep(1);  // slow down password guessing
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
    uint64_t n_dirs = 0, n_uploads = 0, upload_bytes = 0;
    bool clean_exit = false;
    std::string fatal;
    double started = monotonic_seconds();

    while (!*sh->stop) {
        Frame f;
        if (!session_recv(&c, &f, sh->idle_timeout_ms, sh->stop)) {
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
            if (!up.write_failed && !write_all(up.fd, f.payload.data() + off, len)) {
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
            UploadResultMsg r;
            r.upload_id = up.id;
            Sha256 got = up.hasher.finish();
            if (m.aborted) {
                r.message = "client aborted the upload";
            } else if (up.write_failed) {
                r.message = "silo could not write the file (disk full?)";
            } else if (got != m.sha || up.received != m.size) {
                r.message = "checksum mismatch";
            } else {
                if (up.fd >= 0) {
                    fsync(up.fd);
                    close(up.fd);
                    up.fd = -1;
                }
                std::string err;
                if (store_commit_upload(store, up.reldir, up.begin.name, up.tmp_path, up.received, got, m.mtime_ns,
                                        up.begin.btime_ns, &r.action, &err)) {
                    r.ok = 1;
                    n_uploads++;
                    upload_bytes += up.received;
                } else {
                    r.message = err;
                }
                up.tmp_path.clear();  // owned by the store now
            }
            upload_discard(&up);
            conn_queue(&c, MSG_UPLOAD_RESULT, encode(r));
            break;
        }
        case MSG_BYE:
            store_apply_dir_mtimes(store, dir_mtimes);
            dir_mtimes.clear();
            store_sync(store);
            conn_queue(&c, MSG_BYE_OK, std::string());
            conn_flush(&c, 30000);
            clean_exit = true;
            break;
        default:
            bad = true;
        }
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
        fprintf(stderr, "bup_silo: %s\n", err.c_str());
        return 1;
    }
    if (access(cfg.cert.c_str(), R_OK) != 0 || access(cfg.key.c_str(), R_OK) != 0) {
        say("generating TLS certificate %s", cfg.cert.c_str());
        make_dirs(path_dirname(cfg.cert), 0700);
        if (!generate_self_signed_cert(cfg.cert, cfg.key, cfg.name, &err)) {
            fprintf(stderr, "bup_silo: %s\n", err.c_str());
            return 1;
        }
    }
    SSL_CTX* ctx = tls_server_ctx(cfg.cert, cfg.key, &err);
    if (!ctx) {
        fprintf(stderr, "bup_silo: %s\n", err.c_str());
        return 1;
    }
    SiloStore* store = new SiloStore();
    if (!store_open(store, cfg.root, &err)) {
        fprintf(stderr, "bup_silo: %s\n", err.c_str());
        SSL_CTX_free(ctx);
        delete store;
        return 1;
    }
    uint16_t port = opt.port_override >= 0 ? (uint16_t)opt.port_override : cfg.port;
    int lfd = tcp_listen(cfg.bind, port, &err);
    if (lfd < 0) {
        fprintf(stderr, "bup_silo: cannot listen on port %u: %s\n", port, err.c_str());
        store_close(store);
        SSL_CTX_free(ctx);
        delete store;
        return 1;
    }
    port = socket_local_port(lfd);
    if (!opt.port_file.empty()) write_file_atomic(opt.port_file, std::to_string(port) + "\n");
    say("silo '%s' serving %s on port %u (protocol v%u)", cfg.name.c_str(), cfg.root.c_str(), port,
        BUP_PROTOCOL_VERSION);
    say("certificate fingerprint %s", cert_file_fingerprint(cfg.cert).c_str());
    if (store->compression) say("btrfs transparent compression enabled on %s", cfg.root.c_str());

    ServerShared sh;
    sh.store = store;
    sh.ctx = ctx;
    sh.config_path = opt.config_path;
    sh.silo_name = cfg.name;
    sh.idle_timeout_ms = opt.idle_timeout_ms;
    sh.stop = stop;

    while (!*stop) {
        struct pollfd p = {lfd, POLLIN, 0};
        int r = poll(&p, 1, 500);
        if (r <= 0) continue;
        std::string peer;
        int fd = tcp_accept(lfd, &peer);
        if (fd < 0) continue;
        if (sh.active >= opt.max_sessions) {
            LOGW("%s: too many sessions, refusing", peer.c_str());
            close(fd);
            continue;
        }
        sh.active++;
        std::thread(run_session, &sh, fd, peer).detach();
    }
    close(lfd);
    say("shutting down, waiting for %d session(s)", sh.active.load());
    for (int i = 0; i < 300 && sh.active > 0; i++) usleep(100000);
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
