#ifndef MCODE_SERVE_H
#define MCODE_SERVE_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char relay_addr[256];
    char auth_key[128];
    char key_file[1024];
    char worker_name[96];
    char worker_id[64];
    char settings_path[1024];
    char db_path[1024];
    char home_override[1024]; /* Optional: override home dir for auth.json tests */
    bool skip_update_check;   /* Optional: disable auto network CLI update checks in tests */
    bool verbose;
} mcode_serve_opts;

typedef struct mcode_serve mcode_serve;

/* Inspect argc/argv for `--serve`. Returns true if `--serve` mode was requested
 * (in which case main() should run mcode_serve_run() and exit without opening a GUI). */
bool mcode_serve_parse_cli(int argc, char **argv, mcode_serve_opts *out,
                           bool *out_help, char *err, size_t err_cap);

/* Start the headless worker in a background thread (used by CLI and integration tests). */
mcode_serve *mcode_serve_start(const mcode_serve_opts *opts, char *err, size_t err_cap);

/* True when currently authenticated and connected to the relay server. */
bool mcode_serve_is_connected(const mcode_serve *srv);

/* Stop all active runs, save state, disconnect from relay, and free resources. */
void mcode_serve_stop(mcode_serve *srv);

/* Blocking CLI entry point for `mcode --serve ...` (handles SIGINT/SIGTERM). */
int mcode_serve_run(const mcode_serve_opts *opts);

#endif /* MCODE_SERVE_H */
