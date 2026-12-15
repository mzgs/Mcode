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
    bool cli_installing[APP_AGENT_COUNT];
    bool cli_updating[APP_AGENT_COUNT];
    bool cli_update_available[APP_AGENT_COUNT];
    char cli_version[APP_AGENT_COUNT][32];
    char cli_latest[APP_AGENT_COUNT][32];
    int8_t cli_auth[APP_AGENT_COUNT]; /* -1 unknown, 0 signed out, 1 signed in */
    bool gh_installed;
    bool gh_installing;
    int8_t gh_auth; /* -1 unknown, 0 signed out, 1 signed in */
    char gh_user[64];
    char default_project_dir[MCODE_PATH_MAX];
    bool online;
    bool state_synced;
} mcode_remote_worker;

typedef struct {
    bool active;
    bool is_github;
    char worker_id[MCODE_ID_MAX];
    char worker_name[96];
    app_agent_kind agent;
    char url[1024];
    char code[32];
    bool needs_code;
    bool waiting_url;
    bool done;
    bool ok;
    char message[192];
} mcode_remote_auth_prompt;

typedef struct {
    bool active;
    char worker_id[MCODE_ID_MAX];
    char target[192];
    char status[256];
    bool done;
    bool ok;
    char error[256];
} mcode_remote_clone_state;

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
bool mcode_remote_create_project(mcode_remote_client *rc, const char *worker_id,
                                 const char *parent_dir, const char *name,
                                 bool init_git);
bool mcode_remote_clone_project(mcode_remote_client *rc, const char *worker_id,
                                const char *url, const char *full_name,
                                const char *parent_dir, const char *folder_name);
bool mcode_remote_cancel_clone(mcode_remote_client *rc, const char *worker_id);
const mcode_remote_clone_state *mcode_remote_clone_state_get(const mcode_remote_client *rc);
void mcode_remote_clone_state_clear(mcode_remote_client *rc);
bool mcode_remote_rename_project(mcode_remote_client *rc, const char *worker_id,
                                 const char *remote_project_id, const char *name);
bool mcode_remote_remove_project(mcode_remote_client *rc, const char *worker_id,
                                 const char *remote_project_id);
bool mcode_remote_create_thread(mcode_remote_client *rc, const char *worker_id,
                                const char *remote_project_id, const char *title,
                                app_agent_kind agent, const char *model,
                                mcode_permission_mode perm_mode);
bool mcode_remote_create_thread_and_start(mcode_remote_client *rc,
                                          const mcode_project *proj,
                                          const mcode_thread *draft,
                                          const char *prompt);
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

/* Remote CLI installation, updates & authentication */
bool mcode_remote_install_cli(mcode_remote_client *rc, const char *worker_id, app_agent_kind agent);
bool mcode_remote_update_cli(mcode_remote_client *rc, const char *worker_id, app_agent_kind agent);
bool mcode_remote_check_cli_updates(mcode_remote_client *rc, const char *worker_id);
bool mcode_remote_sync_codex_auth(mcode_remote_client *rc, const char *worker_id,
                                  const char *home_override, char *err_out, size_t err_cap);
bool mcode_remote_sync_agy_auth(mcode_remote_client *rc, const char *worker_id,
                                const char *encoded_override, char *err_out, size_t err_cap);
bool mcode_remote_set_claude_token(mcode_remote_client *rc, const char *worker_id, const char *token);
bool mcode_remote_start_login(mcode_remote_client *rc, const char *worker_id, app_agent_kind agent);
bool mcode_remote_submit_login_code(mcode_remote_client *rc, const char *worker_id, const char *code);
bool mcode_remote_cancel_login(mcode_remote_client *rc, const char *worker_id);

/* Remote GitHub CLI install & auth */
bool mcode_remote_install_gh(mcode_remote_client *rc, const char *worker_id);
bool mcode_remote_sync_github_auth(mcode_remote_client *rc, const char *worker_id,
                                   const char *token_override, char *err_out, size_t err_cap);
bool mcode_remote_start_github_login(mcode_remote_client *rc, const char *worker_id);
bool mcode_remote_cancel_github_login(mcode_remote_client *rc, const char *worker_id);

const mcode_remote_auth_prompt *mcode_remote_auth_prompt_get(const mcode_remote_client *rc);
void mcode_remote_auth_prompt_clear(mcode_remote_client *rc);
bool mcode_remote_take_notice(mcode_remote_client *rc, char *msg_out, size_t msg_cap,
                              cui_tone *tone_out);

#endif /* MCODE_REMOTE_H */
