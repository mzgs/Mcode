#ifndef MCODE_REMOTE_H
#define MCODE_REMOTE_H

#include "mcode_store.h"
#include "mcode_types.h"
#include <stdbool.h>
#include <stddef.h>

enum {
    MCODE_MAX_REMOTE_WORKERS = 16,
};

typedef enum {
    MCODE_REMOTE_OFF = 0,
    MCODE_REMOTE_CONNECTING,
    MCODE_REMOTE_CONNECTED,
    MCODE_REMOTE_ERROR,
} mcode_remote_status;

typedef struct {
    char id[MCODE_ID_MAX];
    char name[96];
    char os[32];
    char hostname[96];
    bool clis[APP_AGENT_COUNT];
    char default_project_dir[MCODE_PATH_MAX];
    bool online;
    bool state_synced;
} mcode_remote_worker;

typedef struct mcode_remote_client mcode_remote_client;

mcode_remote_client *mcode_remote_create(void);
void mcode_remote_destroy(mcode_remote_client *rc);

/* Apply desired connection config (enabled, relay_url, auth_key).
 * Safe to call every frame or on settings save — only reconnects when config changes. */
void mcode_remote_configure(mcode_remote_client *rc, bool enabled,
                            const char *relay_url, const char *auth_key);

/* Force an immediate reconnect attempt using the current config. */
void mcode_remote_reconnect(mcode_remote_client *rc);

/* Poll incoming relay messages on the UI thread and reconcile remote mirrors in `store`.
 * Returns true if any UI-visible state changed.
 * If a remote error arrived, writes it to `err_out`.
 * If a newly created remote thread should be selected, writes its local mirror ID to `select_thread_out`. */
bool mcode_remote_poll(mcode_remote_client *rc, mcode_store *store,
                       char *err_out, size_t err_cap,
                       char *select_thread_out, size_t select_thread_cap);

mcode_remote_status mcode_remote_get_status(const mcode_remote_client *rc,
                                            char *err_out, size_t err_cap);
int mcode_remote_worker_count(const mcode_remote_client *rc);
const mcode_remote_worker *mcode_remote_worker_at(const mcode_remote_client *rc, int idx);
const mcode_remote_worker *mcode_remote_find_worker(const mcode_remote_client *rc,
                                                    const char *worker_id);

/* Remote RPC actions */
bool mcode_remote_add_project(mcode_remote_client *rc, const char *worker_id,
                              const char *path, const char *name);
bool mcode_remote_remove_project(mcode_remote_client *rc, const char *worker_id,
                                 const char *remote_project_id);
bool mcode_remote_create_thread(mcode_remote_client *rc, const char *worker_id,
                                const char *remote_project_id, const char *title,
                                app_agent_kind agent, const char *model,
                                mcode_permission_mode perm_mode);
bool mcode_remote_fetch_thread(mcode_remote_client *rc, const char *worker_id,
                               const char *remote_thread_id);
bool mcode_remote_delete_thread(mcode_remote_client *rc, const char *worker_id,
                                const char *remote_thread_id);
bool mcode_remote_start_turn(mcode_remote_client *rc, const mcode_thread *thread,
                             const char *prompt);
bool mcode_remote_steer_turn(mcode_remote_client *rc, const mcode_thread *thread,
                             const char *prompt);
bool mcode_remote_stop_turn(mcode_remote_client *rc, const mcode_thread *thread);
bool mcode_remote_approve(mcode_remote_client *rc, const mcode_thread *thread,
                          mcode_approval_decision decision);
bool mcode_remote_question(mcode_remote_client *rc, const mcode_thread *thread, bool submit);

#endif /* MCODE_REMOTE_H */
