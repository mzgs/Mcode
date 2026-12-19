#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_net.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#define MCODE_POLL WSAPoll
typedef struct pollfd mcode_pollfd;
static int sock_last_err(void) { return WSAGetLastError(); }
static bool sock_is_wouldblock(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
static bool sock_is_eintr(int e) { return e == WSAEINTR; }
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#define MCODE_POLL poll
typedef struct pollfd mcode_pollfd;
static int sock_last_err(void) { return errno; }
static bool sock_is_wouldblock(int e) { return e == EWOULDBLOCK || e == EAGAIN || e == EINPROGRESS; }
static bool sock_is_eintr(int e) { return e == EINTR; }
#endif

static void set_err(char *err, size_t cap, const char *msg) {
    if (err && cap > 0) snprintf(err, cap, "%s", msg ? msg : "");
}

bool mcode_net_init(void) {
#ifdef _WIN32
    static bool initialized = false;
    if (!initialized) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        initialized = true;
    }
    return true;
#else
    signal(SIGPIPE, SIG_IGN);
    return true;
#endif
}

static bool set_nonblocking(mcode_sock fd, bool nb) {
#ifdef _WIN32
    u_long mode = nb ? 1 : 0;
    return ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    if (nb) flags |= O_NONBLOCK;
    else flags &= ~O_NONBLOCK;
    return fcntl(fd, F_SETFL, flags) == 0;
#endif
}

static void configure_socket(mcode_sock fd) {
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, (const char *)&one, sizeof one);
#if defined(TCP_KEEPALIVE)
    int idle = 15;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, (const char *)&idle, sizeof idle);
#elif defined(TCP_KEEPIDLE)
    int idle = 15;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, (const char *)&idle, sizeof idle);
#endif
#ifdef TCP_KEEPINTVL
    int intvl = 5;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, (const char *)&intvl, sizeof intvl);
#endif
#ifdef TCP_KEEPCNT
    int cnt = 3;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, (const char *)&cnt, sizeof cnt);
#endif
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&one, sizeof one);
#endif
}

bool mcode_net_parse_addr(const char *addr, char *host_out, size_t host_cap, int *port_out) {
    if (!addr || !host_out || host_cap < 2) return false;
    while (*addr && isspace((unsigned char)*addr)) ++addr;
    /* Strip optional scheme like mcode:// or tcp:// or wss:// */
    const char *scheme = strstr(addr, "://");
    if (scheme) addr = scheme + 3;

    size_t len = strlen(addr);
    while (len > 0 && (isspace((unsigned char)addr[len - 1]) || addr[len - 1] == '/')) --len;
    if (len == 0) return false;

    char copy[512];
    if (len >= sizeof copy) return false;
    memcpy(copy, addr, len);
    copy[len] = '\0';

    /* Strip any path/fragment/query suffix */
    for (char *p = copy; *p; ++p) {
        if (*p == '/' || *p == '?' || *p == '#') { *p = '\0'; break; }
    }
    if (!copy[0]) return false;

    int port = MCODE_RELAY_DEFAULT_PORT;
    const char *host = copy;

    if (copy[0] == '[') {
        char *rb = strchr(copy, ']');
        if (!rb || rb == copy + 1) return false;
        *rb = '\0';
        host = copy + 1;
        if (rb[1] == ':') {
            char *end = NULL;
            long p = strtol(rb + 2, &end, 10);
            if (!end || *end != '\0' || p < 1 || p > 65535) return false;
            port = (int)p;
        } else if (rb[1] != '\0') {
            return false;
        }
    } else {
        char *colon = strrchr(copy, ':');
        if (colon && strchr(copy, ':') == colon) {
            *colon = '\0';
            char *end = NULL;
            long p = strtol(colon + 1, &end, 10);
            if (!end || *end != '\0' || p < 1 || p > 65535) return false;
            port = (int)p;
        }
    }
    if (!host[0] || strlen(host) >= host_cap) return false;
    snprintf(host_out, host_cap, "%s", host);
    if (port_out) *port_out = port;
    return true;
}

mcode_sock mcode_net_listen(const char *bind_host, int port, int *out_actual_port,
                            char *err, size_t err_cap) {
    if (!mcode_net_init()) {
        set_err(err, err_cap, "Network initialization failed.");
        return MCODE_SOCK_INVALID;
    }
    if (port < 0 || port > 65535) {
        set_err(err, err_cap, "Invalid port.");
        return MCODE_SOCK_INVALID;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    char port_str[16];
    snprintf(port_str, sizeof port_str, "%d", port);
    const char *node = (bind_host && bind_host[0] && strcmp(bind_host, "*") != 0) ? bind_host : NULL;

    struct addrinfo *res = NULL;
    int rc = getaddrinfo(node, port_str, &hints, &res);
    if (rc != 0 || !res) {
        set_err(err, err_cap, "Could not resolve bind address.");
        return MCODE_SOCK_INVALID;
    }

    mcode_sock fd = MCODE_SOCK_INVALID;
    /* Prefer IPv4 when node is NULL so 0.0.0.0 works reliably on IPv4-only VPS hosts */
    for (int pass = 0; pass < 2 && fd == MCODE_SOCK_INVALID; ++pass) {
        for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
            if (pass == 0 && node == NULL && ai->ai_family != AF_INET) continue;
            mcode_sock s = (mcode_sock)socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            if (s == MCODE_SOCK_INVALID) continue;
            int one = 1;
            (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
            if (bind(s, ai->ai_addr, (socklen_t)ai->ai_addrlen) == 0 && listen(s, 64) == 0) {
                fd = s;
                break;
            }
            mcode_net_close(s);
        }
    }
    freeaddrinfo(res);

    if (fd == MCODE_SOCK_INVALID) {
        set_err(err, err_cap, "Failed to bind or listen on requested address/port.");
        return MCODE_SOCK_INVALID;
    }

    if (out_actual_port) {
        struct sockaddr_storage ss;
        socklen_t slen = sizeof ss;
        if (getsockname(fd, (struct sockaddr *)&ss, &slen) == 0) {
            if (ss.ss_family == AF_INET) {
                *out_actual_port = (int)ntohs(((struct sockaddr_in *)&ss)->sin_port);
            } else if (ss.ss_family == AF_INET6) {
                *out_actual_port = (int)ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
            }
        }
    }
    return fd;
}

mcode_sock mcode_net_accept(mcode_sock listen_fd, int timeout_ms, bool *out_fatal) {
    if (out_fatal) *out_fatal = false;
    if (listen_fd == MCODE_SOCK_INVALID) {
        if (out_fatal) *out_fatal = true;
        return MCODE_SOCK_INVALID;
    }
    mcode_pollfd pfd;
    memset(&pfd, 0, sizeof pfd);
#ifdef _WIN32
    pfd.fd = (SOCKET)listen_fd;
#else
    pfd.fd = listen_fd;
#endif
    pfd.events = POLLIN;
    int r = MCODE_POLL(&pfd, 1, timeout_ms);
    if (r == 0) return MCODE_SOCK_INVALID;
    if (r < 0) {
        int e = sock_last_err();
        if (sock_is_eintr(e)) return MCODE_SOCK_INVALID;
        if (out_fatal) *out_fatal = true;
        return MCODE_SOCK_INVALID;
    }
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        if (out_fatal) *out_fatal = true;
        return MCODE_SOCK_INVALID;
    }
    mcode_sock cfd = (mcode_sock)accept(listen_fd, NULL, NULL);
    if (cfd != MCODE_SOCK_INVALID) {
        configure_socket(cfd);
    }
    return cfd;
}

mcode_sock mcode_net_connect(const char *host, int port, int timeout_ms,
                             char *err, size_t err_cap) {
    if (!mcode_net_init()) {
        set_err(err, err_cap, "Network initialization failed.");
        return MCODE_SOCK_INVALID;
    }
    if (!host || !host[0] || port < 1 || port > 65535) {
        set_err(err, err_cap, "Invalid relay host or port.");
        return MCODE_SOCK_INVALID;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[16];
    snprintf(port_str, sizeof port_str, "%d", port);

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        set_err(err, err_cap, "Could not resolve relay host.");
        return MCODE_SOCK_INVALID;
    }

    mcode_sock fd = MCODE_SOCK_INVALID;
    for (struct addrinfo *ai = res; ai && fd == MCODE_SOCK_INVALID; ai = ai->ai_next) {
        mcode_sock s = (mcode_sock)socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == MCODE_SOCK_INVALID) continue;
        configure_socket(s);
        if (!set_nonblocking(s, true)) {
            mcode_net_close(s);
            continue;
        }
        int rc = connect(s, ai->ai_addr, (socklen_t)ai->ai_addrlen);
        if (rc == 0) {
            (void)set_nonblocking(s, false);
            fd = s;
            break;
        }
        int e = sock_last_err();
        if (sock_is_wouldblock(e)) {
            mcode_pollfd pfd;
            memset(&pfd, 0, sizeof pfd);
#ifdef _WIN32
            pfd.fd = (SOCKET)s;
#else
            pfd.fd = s;
#endif
            pfd.events = POLLOUT;
            int pr = MCODE_POLL(&pfd, 1, timeout_ms > 0 ? timeout_ms : 5000);
            if (pr > 0 && !(pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                int so_err = 0;
                socklen_t slen = sizeof so_err;
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&so_err, &slen) == 0 && so_err == 0) {
                    (void)set_nonblocking(s, false);
                    fd = s;
                    break;
                }
            }
        }
        mcode_net_close(s);
    }
    freeaddrinfo(res);

    if (fd == MCODE_SOCK_INVALID) {
        set_err(err, err_cap, "Could not connect to relay server.");
    }
    return fd;
}

void mcode_net_shutdown(mcode_sock fd) {
    if (fd == MCODE_SOCK_INVALID) return;
#ifdef _WIN32
    (void)shutdown((SOCKET)fd, SD_BOTH);
#else
    (void)shutdown(fd, SHUT_RDWR);
#endif
}

void mcode_net_close(mcode_sock fd) {
    if (fd == MCODE_SOCK_INVALID) return;
#ifdef _WIN32
    closesocket((SOCKET)fd);
#else
    close(fd);
#endif
}

/* =========================================================================
 * Low-level exact read/write helpers with timeout
 * ========================================================================= */

static int poll_fd(mcode_sock fd, short events, int timeout_ms) {
    mcode_pollfd pfd;
    memset(&pfd, 0, sizeof pfd);
#ifdef _WIN32
    pfd.fd = (SOCKET)fd;
#else
    pfd.fd = fd;
#endif
    pfd.events = events;
    for (;;) {
        int r = MCODE_POLL(&pfd, 1, timeout_ms);
        if (r < 0 && sock_is_eintr(sock_last_err())) continue;
        if (r <= 0) return r;
        if (pfd.revents & POLLNVAL) return -1;
        return 1;
    }
}

static bool write_all(mcode_sock fd, const void *buf, size_t len, int timeout_ms) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        if (timeout_ms >= 0) {
            int pr = poll_fd(fd, POLLOUT, timeout_ms);
            if (pr <= 0) return false;
        }
        size_t chunk = len - sent;
#ifdef _WIN32
        if (chunk > 0x7fffffffu) chunk = 0x7fffffffu;
        int n = send((SOCKET)fd, (const char *)(p + sent), (int)chunk, 0);
#elif defined(MSG_NOSIGNAL)
        ssize_t n = send(fd, p + sent, chunk, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, p + sent, chunk, 0);
#endif
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && sock_is_eintr(sock_last_err())) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

/* Returns 1 on full read, 0 on timeout before first byte (when allow_initial_timeout), -1 on error/EOF. */
static int read_exact(mcode_sock fd, uint8_t *buf, size_t len,
                      int first_timeout_ms, int cont_timeout_ms, bool allow_initial_timeout) {
    size_t got = 0;
    while (got < len) {
        int tmo = (got == 0) ? first_timeout_ms : cont_timeout_ms;
        int pr = poll_fd(fd, POLLIN, tmo);
        if (pr == 0) {
            if (got == 0 && allow_initial_timeout) return 0;
            return -1;
        }
        if (pr < 0) return -1;
        size_t chunk = len - got;
#ifdef _WIN32
        if (chunk > 0x7fffffffu) chunk = 0x7fffffffu;
        int n = recv((SOCKET)fd, (char *)(buf + got), (int)chunk, 0);
#else
        ssize_t n = recv(fd, buf + got, chunk, 0);
#endif
        if (n > 0) {
            got += (size_t)n;
        } else if (n < 0 && sock_is_eintr(sock_last_err())) {
            continue;
        } else {
            return -1;
        }
    }
    return 1;
}

/* =========================================================================
 * PSK-Authenticated Handshake + ChaCha20-Poly1305 Framed Transport
 * shortcut: uses PSK-derived per-session AEAD keys rather than ephemeral X25519;
 *           upgrade to Noise_PSK (X25519 + PSK) if post-compromise forward secrecy is needed.
 * ========================================================================= */

static void derive_hmac_label(const uint8_t master[32], const char *label,
                              const uint8_t *n1, size_t n1_len,
                              const uint8_t *n2, size_t n2_len,
                              uint8_t out[32]) {
    uint8_t msg[128];
    size_t l = strlen(label);
    size_t pos = 0;
    memcpy(msg + pos, label, l); pos += l;
    if (n1 && n1_len) { memcpy(msg + pos, n1, n1_len); pos += n1_len; }
    if (n2 && n2_len) { memcpy(msg + pos, n2, n2_len); pos += n2_len; }
    mcode_hmac_sha256(master, 32, msg, pos, out);
    memset(msg, 0, sizeof msg);
}

static void make_nonce(uint64_t seq, uint8_t nonce[MCODE_NONCE_BYTES]) {
    nonce[0] = 0; nonce[1] = 0; nonce[2] = 0; nonce[3] = 0;
    for (int i = 0; i < 8; ++i) nonce[4 + i] = (uint8_t)(seq >> (8 * i));
}

bool mcode_conn_handshake_client(mcode_sock fd, const char *auth_key, int timeout_ms,
                                 mcode_conn *out, char *err, size_t err_cap) {
    if (fd == MCODE_SOCK_INVALID || !out) return false;
    memset(out, 0, sizeof *out);
    out->fd = MCODE_SOCK_INVALID;

    uint8_t master[32];
    if (!mcode_relay_derive_master_key(auth_key, master)) {
        mcode_net_close(fd);
        set_err(err, err_cap, "Relay auth key is empty.");
        return false;
    }

    uint8_t c_nonce[32];
    if (!mcode_random_bytes(c_nonce, sizeof c_nonce)) {
        memset(master, 0, sizeof master);
        mcode_net_close(fd);
        set_err(err, err_cap, "Failed to generate random nonce.");
        return false;
    }

    uint8_t c_hello[64];
    memcpy(c_hello, c_nonce, 32);
    derive_hmac_label(master, "mcode-relay-v1-c2s", c_nonce, 32, NULL, 0, c_hello + 32);

    int tmo = timeout_ms > 0 ? timeout_ms : 5000;
    if (!write_all(fd, c_hello, sizeof c_hello, tmo)) {
        memset(master, 0, sizeof master);
        mcode_net_close(fd);
        set_err(err, err_cap, "Failed to send handshake to relay.");
        return false;
    }

    uint8_t s_hello[64];
    if (read_exact(fd, s_hello, sizeof s_hello, tmo, tmo, false) != 1) {
        memset(master, 0, sizeof master);
        mcode_net_close(fd);
        set_err(err, err_cap, "Relay rejected connection (check auth key).");
        return false;
    }

    uint8_t expected[32];
    derive_hmac_label(master, "mcode-relay-v1-s2c", c_nonce, 32, s_hello, 32, expected);
    bool ok = mcode_ct_equal(expected, s_hello + 32, 32);
    memset(expected, 0, sizeof expected);
    if (!ok) {
        memset(master, 0, sizeof master);
        mcode_net_close(fd);
        set_err(err, err_cap, "Relay server authentication failed.");
        return false;
    }

    derive_hmac_label(master, "mcode-relay-v1-key-c2s", c_nonce, 32, s_hello, 32, out->tx_key);
    derive_hmac_label(master, "mcode-relay-v1-key-s2c", c_nonce, 32, s_hello, 32, out->rx_key);
    memset(master, 0, sizeof master);

    out->fd = fd;
    out->open = true;
    out->tx_seq = 0;
    out->rx_seq = 0;
    mcode_mutex_init(&out->tx_mu);
    out->mu_init = true;
    return true;
}

bool mcode_conn_handshake_server(mcode_sock fd, const char *auth_key, int timeout_ms,
                                 mcode_conn *out, char *err, size_t err_cap) {
    if (fd == MCODE_SOCK_INVALID || !out) return false;
    memset(out, 0, sizeof *out);
    out->fd = MCODE_SOCK_INVALID;

    uint8_t master[32];
    if (!mcode_relay_derive_master_key(auth_key, master)) {
        mcode_net_close(fd);
        set_err(err, err_cap, "Relay auth key is empty.");
        return false;
    }

    int tmo = timeout_ms > 0 ? timeout_ms : 5000;
    uint8_t c_hello[64];
    if (read_exact(fd, c_hello, sizeof c_hello, tmo, tmo, false) != 1) {
        memset(master, 0, sizeof master);
        mcode_net_close(fd);
        set_err(err, err_cap, "Client handshake timed out.");
        return false;
    }

    uint8_t expected[32];
    derive_hmac_label(master, "mcode-relay-v1-c2s", c_hello, 32, NULL, 0, expected);
    bool ok = mcode_ct_equal(expected, c_hello + 32, 32);
    memset(expected, 0, sizeof expected);
    if (!ok) {
        memset(master, 0, sizeof master);
        mcode_net_close(fd);
        set_err(err, err_cap, "Invalid client auth key.");
        return false;
    }

    uint8_t s_nonce[32];
    if (!mcode_random_bytes(s_nonce, sizeof s_nonce)) {
        memset(master, 0, sizeof master);
        mcode_net_close(fd);
        set_err(err, err_cap, "Failed to generate server nonce.");
        return false;
    }

    uint8_t s_hello[64];
    memcpy(s_hello, s_nonce, 32);
    derive_hmac_label(master, "mcode-relay-v1-s2c", c_hello, 32, s_nonce, 32, s_hello + 32);
    if (!write_all(fd, s_hello, sizeof s_hello, tmo)) {
        memset(master, 0, sizeof master);
        mcode_net_close(fd);
        set_err(err, err_cap, "Failed to send server handshake.");
        return false;
    }

    derive_hmac_label(master, "mcode-relay-v1-key-c2s", c_hello, 32, s_nonce, 32, out->rx_key);
    derive_hmac_label(master, "mcode-relay-v1-key-s2c", c_hello, 32, s_nonce, 32, out->tx_key);
    memset(master, 0, sizeof master);

    out->fd = fd;
    out->open = true;
    out->tx_seq = 0;
    out->rx_seq = 0;
    mcode_mutex_init(&out->tx_mu);
    out->mu_init = true;
    return true;
}

bool mcode_conn_send(mcode_conn *c, const void *data, size_t len) {
    if (!c || !c->open || c->fd == MCODE_SOCK_INVALID || len > MCODE_NET_MAX_FRAME) return false;
    if (len > 0 && !data) return false;

    uint8_t *frame = (uint8_t *)malloc(4 + len + MCODE_TAG_BYTES);
    if (!frame) return false;

    frame[0] = (uint8_t)((len >> 24) & 0xffu);
    frame[1] = (uint8_t)((len >> 16) & 0xffu);
    frame[2] = (uint8_t)((len >> 8) & 0xffu);
    frame[3] = (uint8_t)(len & 0xffu);

    mcode_mutex_lock(&c->tx_mu);
    bool ok = false;
    if (c->open && c->fd != MCODE_SOCK_INVALID && c->tx_seq < UINT64_MAX) {
        uint8_t nonce[MCODE_NONCE_BYTES];
        make_nonce(c->tx_seq++, nonce);
        mcode_aead_encrypt(c->tx_key, nonce, frame, 4, data, len,
                           frame + 4, frame + 4 + len);
        ok = write_all(c->fd, frame, 4 + len + MCODE_TAG_BYTES, 15000);
        if (!ok) {
            c->open = false;
            mcode_net_shutdown(c->fd);
        }
    }
    mcode_mutex_unlock(&c->tx_mu);
    free(frame);
    return ok;
}

int mcode_conn_recv(mcode_conn *c, int timeout_ms, char **out_buf, size_t *out_len) {
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    if (!c || !c->open || c->fd == MCODE_SOCK_INVALID) return -1;

    uint8_t hdr[4];
    int r = read_exact(c->fd, hdr, 4, timeout_ms, 15000, true);
    if (r <= 0) return r;

    uint32_t plen = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
                    ((uint32_t)hdr[2] << 8)  |  (uint32_t)hdr[3];
    if (plen > MCODE_NET_MAX_FRAME) return -1;

    uint8_t *buf = (uint8_t *)malloc((size_t)plen + MCODE_TAG_BYTES + 1);
    if (!buf) return -1;

    if (read_exact(c->fd, buf, (size_t)plen + MCODE_TAG_BYTES, 15000, 15000, false) != 1) {
        free(buf);
        return -1;
    }

    if (c->rx_seq == UINT64_MAX) {
        free(buf);
        return -1;
    }
    uint8_t nonce[MCODE_NONCE_BYTES];
    make_nonce(c->rx_seq++, nonce);
    if (!mcode_aead_decrypt(c->rx_key, nonce, hdr, 4,
                            buf, (size_t)plen, buf + plen, buf)) {
        free(buf);
        return -1;
    }
    buf[plen] = '\0';
    if (out_buf) *out_buf = (char *)buf;
    else free(buf);
    if (out_len) *out_len = (size_t)plen;
    return 1;
}

void mcode_conn_abort(mcode_conn *c) {
    if (!c) return;
    if (c->mu_init) mcode_mutex_lock(&c->tx_mu);
    c->open = false;
    mcode_sock fd = c->fd;
    if (c->mu_init) mcode_mutex_unlock(&c->tx_mu);
    if (fd != MCODE_SOCK_INVALID) mcode_net_shutdown(fd);
}

void mcode_conn_destroy(mcode_conn *c) {
    if (!c) return;
    if (c->mu_init) mcode_mutex_lock(&c->tx_mu);
    c->open = false;
    mcode_sock fd = c->fd;
    c->fd = MCODE_SOCK_INVALID;
    if (c->mu_init) mcode_mutex_unlock(&c->tx_mu);
    if (fd != MCODE_SOCK_INVALID) {
        mcode_net_shutdown(fd);
        mcode_net_close(fd);
    }
    if (c->mu_init) {
        mcode_mutex_destroy(&c->tx_mu);
        c->mu_init = false;
    }
    memset(c->tx_key, 0, sizeof c->tx_key);
    memset(c->rx_key, 0, sizeof c->rx_key);
    c->tx_seq = 0;
    c->rx_seq = 0;
}
