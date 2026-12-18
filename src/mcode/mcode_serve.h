#ifndef MCODE_SERVE_H
#define MCODE_SERVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char relay_addr[256];
    char auth_key[128];
    char key_file[1024];
    char worker_name[96];
    char worker_id[64];
    char settings_path[1024];
    char db_path[1024];
    char home_override[1024]; /* Optional: override home dir for auth.json tests */
    bool skip_update_check;   /* Optional: disable auto network CLI and app update checks */
    int keepalive_idle_ms;    /* Optional: override ping idle threshold in ms (0 = default) */
    int keepalive_timeout_ms; /* Optional: override pong deadline in ms (0 = default) */
    bool verbose;
    int relaunch_argc;        /* Captured CLI args for in-place restart after self-update */
    char **relaunch_argv;
} mcode_serve_opts;

typedef struct mcode_serve mcode_serve;

/* Pure scheduling helper: true when a daily app update check should run now. */
bool mcode_serve_app_update_due(int64_t last_checked_epoch, int64_t now_epoch,
                                double now_mono, double retry_after_mono);

/* Inspect argc/argv for `--serve`. Returns true if `--serve` mode was requested
 * (in which case main() should run mcode_serve_run() and exit without opening a GUI). */
bool mcode_serve_parse_cli(int argc, char **argv, mcode_serve_opts *out,
                           bool *out_help, char *err, size_t err_cap);

/* Start the headless worker in a background thread (used by CLI and integration tests). */
mcode_serve *mcode_serve_start(const mcode_serve_opts *opts, char *err, size_t err_cap);

/* True when currently authenticated and connected to the relay server. */
bool mcode_serve_is_connected(const mcode_serve *srv);

/* Human-readable reason an app update would currently wait, or NULL if idle. */
const char *mcode_serve_update_busy_reason(const mcode_serve *srv);

/* Number of currently active remote terminal PTY slots on the worker. */
int mcode_serve_active_term_count(const mcode_serve *srv);

/* Stop all active runs, save state, disconnect from relay, and free resources. */
void mcode_serve_stop(mcode_serve *srv);

/* Blocking CLI entry point for `mcode --serve ...` (handles SIGINT/SIGTERM). */
int mcode_serve_run(const mcode_serve_opts *opts);

#endif /* MCODE_SERVE_H */
