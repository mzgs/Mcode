#ifndef MCODE_NET_H
#define MCODE_NET_H

#include "mcode_crypto.h"
#include "mcode_thread.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    MCODE_RELAY_DEFAULT_PORT = 7420,
    MCODE_NET_MAX_FRAME = 4 * 1024 * 1024, /* 4 MiB hard cap per frame */
};

#ifdef _WIN32
typedef uintptr_t mcode_sock;
#define MCODE_SOCK_INVALID ((mcode_sock)(~(uintptr_t)0))
#else
typedef int mcode_sock;
#define MCODE_SOCK_INVALID (-1)
#endif

/* Initialize OS networking once (safe to call repeatedly). */
bool mcode_net_init(void);

/* Parse "host:port", "host", "[ipv6]:port", or "mcode://host:port" into host + port.
 * Defaults to MCODE_RELAY_DEFAULT_PORT when port is omitted. */
bool mcode_net_parse_addr(const char *addr, char *host_out, size_t host_cap, int *port_out);

/* Bind and listen on `bind_host:port` (NULL/"" binds all interfaces; port=0 picks ephemeral). */
mcode_sock mcode_net_listen(const char *bind_host, int port, int *out_actual_port,
                            char *err, size_t err_cap);

/* Wait up to `timeout_ms` for an incoming connection. Returns MCODE_SOCK_INVALID on timeout/error. */
mcode_sock mcode_net_accept(mcode_sock listen_fd, int timeout_ms, bool *out_fatal);

/* Connect to `host:port` with a connect timeout in ms. */
mcode_sock mcode_net_connect(const char *host, int port, int timeout_ms,
                             char *err, size_t err_cap);

void mcode_net_shutdown(mcode_sock fd);
void mcode_net_close(mcode_sock fd);

/* Authenticated, ChaCha20-Poly1305 encrypted framed TCP connection. */
typedef struct {
    mcode_sock fd;
    bool open;
    bool mu_init;
    mcode_mutex tx_mu;
    uint8_t tx_key[MCODE_KEY_BYTES];
    uint8_t rx_key[MCODE_KEY_BYTES];
    uint64_t tx_seq;
    uint64_t rx_seq;
} mcode_conn;

/* Perform authenticated encrypted handshake over `fd`.
 * Takes ownership of `fd` on success; on failure, closes `fd` and returns false. */
bool mcode_conn_handshake_client(mcode_sock fd, const char *auth_key, int timeout_ms,
                                 mcode_conn *out, char *err, size_t err_cap);
bool mcode_conn_handshake_server(mcode_sock fd, const char *auth_key, int timeout_ms,
                                 mcode_conn *out, char *err, size_t err_cap);

/* Encrypt and send one framed message (thread-safe). */
bool mcode_conn_send(mcode_conn *c, const void *data, size_t len);

/* Receive and decrypt one framed message.
 * Returns  1 on success (*out_buf is heap-allocated and NUL-terminated, caller frees),
 *          0 on timeout (no data available within timeout_ms),
 *         -1 on EOF, I/O error, or authentication failure. */
int mcode_conn_recv(mcode_conn *c, int timeout_ms, char **out_buf, size_t *out_len);

/* Abort I/O and close socket (safe to call from another thread to wake recv). */
void mcode_conn_abort(mcode_conn *c);

/* Close socket, wipe keys, and destroy mutex. */
void mcode_conn_destroy(mcode_conn *c);

#endif /* MCODE_NET_H */
