// Non-blocking TCP + TLS framed connections.
//
// Sockets are always non-blocking. All waiting happens in poll() with a
// timeout, so a stalled peer can never hang a client or a silo worker.
// Outgoing frames are queued in a buffer and written whenever the socket is
// writable; incoming bytes are parsed into frames as they arrive. This lets
// the client keep several requests in flight while it streams upload data.
#pragma once

#include <stdint.h>

#include <string>

typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;

struct Frame {
    uint8_t type = 0;
    std::string payload;
};

struct Conn {
    int fd = -1;
    SSL* ssl = nullptr;
    std::string inbuf;
    size_t inpos = 0;
    std::string outbuf;
    size_t outpos = 0;
    bool read_wants_write = false;
    bool write_wants_read = false;
    bool eof = false;
    std::string err;
    std::string peer;  // "host:port" for logging
    uint64_t bytes_sent = 0;
    uint64_t bytes_received = 0;
};

// Listening socket on all interfaces (IPv6 dual-stack where available) or
// on `bind_addr`. Returns -1 and sets *err on failure.
int tcp_listen(const std::string& bind_addr, uint16_t port, std::string* err);
// Accepts a connection (non-blocking listen fd). Returns -1 if none pending.
int tcp_accept(int listen_fd, std::string* peer);
// Connects with a timeout. Returns the non-blocking fd or -1.
int tcp_connect(const std::string& host, uint16_t port, int timeout_ms, std::string* err);
uint16_t socket_local_port(int fd);
bool socket_wait_readable(int fd, int timeout_ms);
void socket_close(int fd);

// Wraps `fd` in TLS and performs the handshake within `timeout_ms`.
bool conn_start(Conn* c, int fd, SSL_CTX* ctx, bool is_server, int timeout_ms);
void conn_close(Conn* c);

// SHA256 fingerprint of the peer certificate ("SHA256:..."), client side.
std::string conn_peer_fingerprint(Conn* c);

void conn_queue(Conn* c, uint8_t type, const std::string& payload);
size_t conn_pending_output(const Conn* c);

// Does one round of I/O: writes queued output, reads available input, and if
// neither made progress waits up to timeout_ms for the socket. Returns false
// on error or EOF (see c->err).
bool conn_pump(Conn* c, int timeout_ms);

// Pops one complete frame from the input buffer, if available. Sets c->err
// and returns false with *bad = true for oversized frames.
bool conn_pop(Conn* c, Frame* f, bool* bad);

// Pumps until all queued output is written or timeout expires.
bool conn_flush(Conn* c, int timeout_ms);

// Waits until a frame is available (or error/timeout after `timeout_ms` of no progress).
bool conn_recv(Conn* c, Frame* f, int timeout_ms);
