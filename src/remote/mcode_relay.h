#ifndef MCODE_RELAY_H
#define MCODE_RELAY_H

#include <stdbool.h>
#include <stddef.h>

typedef struct mcode_relay mcode_relay;

/* Start a relay server on `bind_host:port` (port=0 chooses an ephemeral port).
 * `auth_key` must be non-empty. If `verbose` is true, logs peer connect/disconnect to stderr. */
mcode_relay *mcode_relay_start(const char *bind_host, int port,
                               const char *auth_key, bool verbose,
                               int *out_actual_port,
                               char *err, size_t err_cap);

/* Stop accepting connections, disconnect all peers, and free resources. */
void mcode_relay_stop(mcode_relay *relay);

/* Live peer counts (thread-safe). */
int mcode_relay_worker_count(mcode_relay *relay);
int mcode_relay_client_count(mcode_relay *relay);

#endif /* MCODE_RELAY_H */
