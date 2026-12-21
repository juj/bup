#include "common/net.h"
#include "common/log.h"
#include "common/tls.h"
#include "common/util.h"
#include "common/wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

static void set_nonblocking(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void tune_socket(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
}

static std::string addr_to_string(const struct sockaddr* sa)
{
    char host[NI_MAXHOST], serv[NI_MAXSERV];
    socklen_t len = sa->sa_family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    if (getnameinfo(sa, len, host, sizeof host, serv, sizeof serv, NI_NUMERICHOST | NI_NUMERICSERV) != 0)
        return "?";
    return std::string(host) + ":" + serv;
}

int tcp_listen(const std::string& bind_addr, uint16_t port, std::string* err)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    struct addrinfo* res = nullptr;
    std::string portstr = std::to_string(port);
    const char* node = bind_addr.empty() ? nullptr : bind_addr.c_str();
    int rc = getaddrinfo(node, portstr.c_str(), &hints, &res);
    if (rc != 0) {
        *err = gai_strerror(rc);
        return -1;
    }
    // Prefer IPv6 (dual-stack) when binding to all interfaces.
    struct addrinfo* order[2] = {nullptr, nullptr};
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET6 && !order[0]) order[0] = ai;
        if (ai->ai_family == AF_INET && !order[1]) order[1] = ai;
    }
    int fd = -1;
    for (struct addrinfo* ai : order) {
        if (!ai) continue;
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;
        int one = 1, zero = 0;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (ai->ai_family == AF_INET6) setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 64) == 0) break;
        *err = errno_str();
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) set_nonblocking(fd);
    return fd;
}

int tcp_accept(int listen_fd, std::string* peer)
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof ss;
    int fd = accept4(listen_fd, (struct sockaddr*)&ss, &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return -1;
    tune_socket(fd);
    if (peer) *peer = addr_to_string((struct sockaddr*)&ss);
    return fd;
}

uint16_t socket_local_port(int fd)
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof ss;
    if (getsockname(fd, (struct sockaddr*)&ss, &len) != 0) return 0;
    if (ss.ss_family == AF_INET6) return ntohs(((struct sockaddr_in6*)&ss)->sin6_port);
    return ntohs(((struct sockaddr_in*)&ss)->sin_port);
}

int tcp_connect(const std::string& host, uint16_t port, int timeout_ms, std::string* err)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    std::string portstr = std::to_string(port);
    int rc = getaddrinfo(host.c_str(), portstr.c_str(), &hints, &res);
    if (rc != 0) {
        *err = std::string("cannot resolve ") + host + ": " + gai_strerror(rc);
        return -1;
    }
    int fd = -1;
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        if (errno == EINPROGRESS) {
            struct pollfd p = {fd, POLLOUT, 0};
            int pr;
            do pr = poll(&p, 1, timeout_ms);
            while (pr < 0 && errno == EINTR);
            int soerr = 0;
            socklen_t sl = sizeof soerr;
            if (pr == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) break;
            *err = pr == 0 ? "connection timed out" : strerror(soerr ? soerr : errno);
        } else {
            *err = errno_str();
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) tune_socket(fd);
    else *err = "cannot connect to " + host + ":" + portstr + ": " + *err;
    return fd;
}

static bool wait_fd(int fd, short events, int timeout_ms)
{
    struct pollfd p = {fd, events, 0};
    int r;
    do r = poll(&p, 1, timeout_ms);
    while (r < 0 && errno == EINTR);
    return r > 0;
}

bool conn_start(Conn* c, int fd, SSL_CTX* ctx, bool is_server, int timeout_ms)
{
    c->fd = fd;
    c->ssl = SSL_new(ctx);
    if (!c->ssl) {
        c->err = openssl_error_string();
        return false;
    }
    SSL_set_fd(c->ssl, fd);
    double deadline = monotonic_seconds() + timeout_ms / 1000.0;
    for (;;) {
        ERR_clear_error();
        int r = is_server ? SSL_accept(c->ssl) : SSL_connect(c->ssl);
        if (r == 1) return true;
        int e = SSL_get_error(c->ssl, r);
        short ev;
        if (e == SSL_ERROR_WANT_READ) ev = POLLIN;
        else if (e == SSL_ERROR_WANT_WRITE) ev = POLLOUT;
        else {
            c->err = "TLS handshake failed: " + openssl_error_string();
            return false;
        }
        int left = (int)((deadline - monotonic_seconds()) * 1000);
        if (left <= 0 || !wait_fd(fd, ev, left)) {
            c->err = "TLS handshake timed out";
            return false;
        }
    }
}

void conn_close(Conn* c)
{
    if (c->ssl) {
        if (!c->eof && c->err.empty()) SSL_shutdown(c->ssl);
        SSL_free(c->ssl);
    }
    if (c->fd >= 0) close(c->fd);
    c->ssl = nullptr;
    c->fd = -1;
}

std::string conn_peer_fingerprint(Conn* c)
{
    X509* cert = SSL_get1_peer_certificate(c->ssl);
    std::string fp = cert_fingerprint(cert);
    X509_free(cert);
    return fp;
}

void conn_queue(Conn* c, uint8_t type, const std::string& payload)
{
    // Compact the buffer once the written prefix dominates.
    if (c->outpos > 0 && c->outpos >= c->outbuf.size() / 2) {
        c->outbuf.erase(0, c->outpos);
        c->outpos = 0;
    }
    uint32_t len = (uint32_t)payload.size();
    char hdr[5] = {(char)(len >> 24), (char)(len >> 16), (char)(len >> 8), (char)len, (char)type};
    c->outbuf.append(hdr, 5);
    c->outbuf.append(payload);
}

size_t conn_pending_output(const Conn* c) { return c->outbuf.size() - c->outpos; }

// Returns 1 on progress, 0 on would-block, -1 on error.
static int try_write(Conn* c)
{
    c->write_wants_read = false;
    int progress = 0;
    while (c->outpos < c->outbuf.size()) {
        size_t chunk = c->outbuf.size() - c->outpos;
        if (chunk > (1u << 20)) chunk = 1u << 20;
        ERR_clear_error();
        int n = SSL_write(c->ssl, c->outbuf.data() + c->outpos, (int)chunk);
        if (n > 0) {
            c->outpos += (size_t)n;
            c->bytes_sent += (uint64_t)n;
            progress = 1;
            continue;
        }
        int e = SSL_get_error(c->ssl, n);
        if (e == SSL_ERROR_WANT_WRITE) break;
        if (e == SSL_ERROR_WANT_READ) {
            c->write_wants_read = true;
            break;
        }
        c->err = e == SSL_ERROR_SYSCALL ? "connection lost (" + errno_str() + ")" : "TLS write: " + openssl_error_string();
        return -1;
    }
    if (c->outpos == c->outbuf.size()) {
        c->outbuf.clear();
        c->outpos = 0;
    }
    return progress;
}

static int try_read(Conn* c)
{
    c->read_wants_write = false;
    int progress = 0;
    char buf[1 << 16];
    // Bound one read round so a fast sender cannot starve our writes.
    for (int rounds = 0; rounds < 64; rounds++) {
        ERR_clear_error();
        int n = SSL_read(c->ssl, buf, sizeof buf);
        if (n > 0) {
            if (c->inpos > 0 && c->inpos == c->inbuf.size()) {
                c->inbuf.clear();
                c->inpos = 0;
            }
            c->inbuf.append(buf, (size_t)n);
            c->bytes_received += (uint64_t)n;
            progress = 1;
            continue;
        }
        int e = SSL_get_error(c->ssl, n);
        if (e == SSL_ERROR_WANT_READ) break;
        if (e == SSL_ERROR_WANT_WRITE) {
            c->read_wants_write = true;
            break;
        }
        if (e == SSL_ERROR_ZERO_RETURN) {
            c->eof = true;
            c->err = "connection closed by peer";
            return progress ? 1 : -1;
        }
        c->err = e == SSL_ERROR_SYSCALL ? "connection lost" : "TLS read: " + openssl_error_string();
        c->eof = true;
        return progress ? 1 : -1;
    }
    return progress;
}

bool conn_pump(Conn* c, int timeout_ms)
{
    if (c->eof) return false;
    for (int attempt = 0; attempt < 2; attempt++) {
        int w = try_write(c);
        if (w < 0) return false;
        int r = try_read(c);
        if (r < 0) return false;
        if (w > 0 || r > 0 || attempt == 1) return true;
        short ev = POLLIN;
        if (conn_pending_output(c) > 0 && !c->write_wants_read) ev |= POLLOUT;
        if (c->read_wants_write) ev |= POLLOUT;
        // Data may already be buffered inside OpenSSL.
        if (SSL_pending(c->ssl) > 0) continue;
        struct pollfd p = {c->fd, ev, 0};
        int pr;
        do pr = poll(&p, 1, timeout_ms);
        while (pr < 0 && errno == EINTR);
        if (pr == 0) return true;  // timeout, no error
        if (pr < 0) {
            c->err = errno_str();
            return false;
        }
    }
    return true;
}

bool conn_pop(Conn* c, Frame* f, bool* bad)
{
    *bad = false;
    size_t avail = c->inbuf.size() - c->inpos;
    if (avail < 5) return false;
    const uint8_t* p = (const uint8_t*)c->inbuf.data() + c->inpos;
    uint32_t len = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    if (len > BUP_MAX_FRAME) {
        *bad = true;
        c->err = "oversized frame";
        return false;
    }
    if (avail < 5 + (size_t)len) return false;
    f->type = p[4];
    f->payload.assign(c->inbuf, c->inpos + 5, len);
    c->inpos += 5 + len;
    if (c->inpos == c->inbuf.size()) {
        c->inbuf.clear();
        c->inpos = 0;
    } else if (c->inpos > (1u << 20) && c->inpos > c->inbuf.size() / 2) {
        c->inbuf.erase(0, c->inpos);
        c->inpos = 0;
    }
    return true;
}

bool conn_flush(Conn* c, int timeout_ms)
{
    double deadline = monotonic_seconds() + timeout_ms / 1000.0;
    while (conn_pending_output(c) > 0) {
        int left = (int)((deadline - monotonic_seconds()) * 1000);
        if (left <= 0) {
            c->err = "timed out sending data";
            return false;
        }
        if (!conn_pump(c, left > 1000 ? 1000 : left)) return false;
    }
    return true;
}

bool conn_recv(Conn* c, Frame* f, int timeout_ms)
{
    double deadline = monotonic_seconds() + timeout_ms / 1000.0;
    for (;;) {
        bool bad;
        if (conn_pop(c, f, &bad)) return true;
        if (bad) return false;
        int left = (int)((deadline - monotonic_seconds()) * 1000);
        if (left <= 0) {
            c->err = "timed out waiting for peer";
            return false;
        }
        size_t before = c->bytes_received + c->bytes_sent;
        if (!conn_pump(c, left > 1000 ? 1000 : left)) return false;
        if (c->bytes_received + c->bytes_sent != before) deadline = monotonic_seconds() + timeout_ms / 1000.0;
    }
}
