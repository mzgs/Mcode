#ifndef MCODE_REMOTE_H
#define MCODE_REMOTE_H

#include "mcode_files.h"
#include "mcode_git.h"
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

typedef enum {
    MCODE_REMOTE_APP_UPDATE_IDLE = 0,
    MCODE_REMOTE_APP_UPDATE_CHECKING,
    MCODE_REMOTE_APP_UPDATE_UPDATING,
    MCODE_REMOTE_APP_UPDATE_QUEUED,
    MCODE_REMOTE_APP_UPDATE_RESTARTING,
    MCODE_REMOTE_APP_UPDATE_UP_TO_DATE,
    MCODE_REMOTE_APP_UPDATE_ERROR,
} mcode_remote_app_update_state;

typedef struct {
    char id[MCODE_ID_MAX];
    char name[96];
    char os[32];
    char hostname[96];
    char app_version[32];
    bool clis[APP_AGENT_COUNT];
    bool cli_installing[APP_AGENT_COUNT];
    bool cli_updating[APP_AGENT_COUNT];
    bool cli_update_available[APP_AGENT_COUNT];
    char cli_version[APP_AGENT_COUNT][32];
    char cli_latest[APP_AGENT_COUNT][32];
    int8_t cli_auth[APP_AGENT_COUNT]; /* -1 unknown, 0 signed out, 1 signed in */
    int8_t github_auth; /* -1 unknown, 0 not configured, 1 configured */
    char github_user[64];
    char default_project_dir[MCODE_PATH_MAX];
    bool online;
    bool state_synced;
    double offline_since_mono;
    bool supports_workspace_rpc;
    bool supports_terminal_rpc;
    bool supports_image_rpc;
    bool supports_prompt_image_rpc;
    bool supports_project_config_rpc;
    bool supports_app_update_rpc;
    bool supports_queue_rpc;
    bool can_self_update;
    mcode_remote_app_update_state app_update_state;
    char app_update_target[64];
    char app_update_error[192];
    bool has_projects_order;
    uint64_t projects_order_hash;
    bool collapsed;
} mcode_remote_worker;

typedef struct {
    char worker_id[MCODE_ID_MAX];
    char project_id[MCODE_ID_MAX]; /* remote project_id on worker */
    char thread_id[MCODE_ID_MAX];  /* optional remote thread_id on worker */
} mcode_remote_ws_ref;

static inline bool mcode_remote_ws_is_set(const mcode_remote_ws_ref *ws) {
    return ws && ws->worker_id[0] != '\0' && ws->project_id[0] != '\0';
}

static inline bool mcode_remote_ws_eq(const mcode_remote_ws_ref *a, const mcode_remote_ws_ref *b) {
    if (!a || !b) return false;
    return strcmp(a->worker_id, b->worker_id) == 0 &&
           strcmp(a->project_id, b->project_id) == 0 &&
           strcmp(a->thread_id, b->thread_id) == 0;
}

typedef enum {
    MCODE_REM_WS_NONE = 0,
    MCODE_REM_WS_STATUS,
    MCODE_REM_WS_LIST_DIR,
    MCODE_REM_WS_FILE_READ,
    MCODE_REM_WS_IMAGE_READ,
    MCODE_REM_WS_FILE_WRITE,
    MCODE_REM_WS_FS_OP,
    MCODE_REM_WS_LIST_FILES,
    MCODE_REM_WS_SEARCH,
    MCODE_REM_WS_REPLACE,
    MCODE_REM_WS_GIT_DIFF,
    MCODE_REM_WS_GIT_ACTION,
    MCODE_REM_WS_GIT_OP_DONE,
    MCODE_REM_WS_GIT_TOOLS,
    MCODE_REM_WS_GIT_SHOW_COMMIT,
    MCODE_REM_WS_GIT_COMMIT_CTX,
    MCODE_REM_WS_GIT_CREATE_PR,
    MCODE_REM_WS_ERROR,
    MCODE_REM_WS_TURN_FINISHED,
    MCODE_REM_WS_TERM_OPENED,
    MCODE_REM_WS_TERM_OUTPUT,
    MCODE_REM_WS_TERM_EXIT,
} mcode_remote_ws_event_kind;

typedef struct {
    mcode_remote_ws_event_kind kind;
    mcode_remote_ws_ref ws;
    char req_id[32];
    bool ok;
    char error[256];
    char message[256];

    /* WS_STATUS */
    bool is_git_repo;
    mcode_diff_file *files;
    int file_count;
    int total_added;
    int total_removed;
    mcode_git_sync_status sync;
    char (*ignored_paths)[512];
    int ignored_count;
    mcode_dir_listing *dirs;
    int dir_count;

    /* LIST_DIR / FILE_READ / FILE_WRITE / FS_OP / GIT_DIFF / GIT_ACTION */
    char rel_path[512];
    char new_path[512];
    char op[32];
    mcode_dir_entry *entries;
    int entry_count;

    char *text;
    size_t text_len;
    bool is_binary;
    bool truncated;
    bool conflict;
    bool deleted;
    int64_t file_size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int chunk_index;
    int chunk_count;
    bool not_modified;

    char (*deleted_paths)[512];
    int deleted_count;
    int failed_count;

    /* LIST_FILES */
    char (*paths)[512];
    int path_count;

    /* SEARCH / REPLACE */
    char query[160];
    mcode_search_hit *hits;
    int hit_count;
    mcode_replace_result replace_res;

    /* GIT_DIFF */
    bool staged;
    char *old_text;
    char *new_text;

    /* GIT_ACTION / GIT_OP_DONE */
    bool started_op;
    mcode_git_op_kind op_kind;

    /* GIT_TOOLS */
    mcode_git_branch *branches;
    int branch_count;
    mcode_git_stash_entry *stashes;
    int stash_count;
    mcode_git_commit *commits;
    int commit_count;
    mcode_git_worktree *worktrees;
    int worktree_count;

    /* GIT_SHOW_COMMIT */
    char commit_hash[48];
    char *patch;

    /* GIT_COMMIT_CTX */
    char *context;
    bool staged_only;

    /* GIT_CREATE_PR */
    char url[1024];
    bool created_via_api;

    /* TERM_OPENED / TERM_OUTPUT / TERM_EXIT (output payload in text / text_len) */
    char term_id[32];
    char term_cwd[MCODE_PATH_MAX];
    int term_exit_code;
} mcode_remote_ws_event;

typedef struct {
    bool active;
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

typedef enum {
    MCODE_WORKER_LINK_ONLINE = 0,
    MCODE_WORKER_LINK_GRACE,        /* briefly disconnected; avoid UI flicker */
    MCODE_WORKER_LINK_RECONNECTING, /* disconnected past grace window */
    MCODE_WORKER_LINK_OFFLINE,      /* disconnected longer; dismissible */
} mcode_worker_link_state;

/* Override keepalive ping idle threshold and pong deadline in ms (0 = default; used by tests). */
void mcode_remote_set_keepalive_ms(mcode_remote_client *rc, int idle_ms, int timeout_ms);

/* Override offline UI grace thresholds in ms (0 = default 3000/15000; < 0 = 0ms immediate, for tests). */
void mcode_remote_set_offline_grace_ms(mcode_remote_client *rc,
                                       int reconnecting_ms, int offline_ms);

/* UI-facing link state for a worker (smooths brief drops before showing Reconnecting/Offline). */
mcode_worker_link_state mcode_remote_worker_link(const mcode_remote_client *rc,
                                                 const mcode_remote_worker *w);

/* Dismiss an offline worker and remove its cached remote projects/threads from `store`. */
bool mcode_remote_dismiss_worker(mcode_remote_client *rc, mcode_store *store,
                                 const char *worker_id);

/* Expand or collapse a remote machine's sidebar section. */
bool mcode_remote_set_worker_collapsed(mcode_remote_client *rc, const char *worker_id,
                                       bool collapsed);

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
bool mcode_remote_update_project_config(mcode_remote_client *rc,
                                        const mcode_project *proj,
                                        char *req_id_out, size_t req_id_cap);
bool mcode_remote_remove_project(mcode_remote_client *rc, const char *worker_id,
                                 const char *remote_project_id);
bool mcode_remote_create_thread(mcode_remote_client *rc, const char *worker_id,
                                const char *remote_project_id, const char *title,
                                app_agent_kind agent, const char *model,
                                mcode_permission_mode perm_mode);
bool mcode_remote_create_thread_and_start(mcode_remote_client *rc,
                                          const mcode_project *proj,
                                          const mcode_thread *draft,
                                          const char *prompt,
                                          const char *const *images, int image_count,
                                          char *err_out, size_t err_cap);
bool mcode_remote_fetch_thread(mcode_remote_client *rc, const char *worker_id,
                               const char *remote_thread_id);
bool mcode_remote_delete_thread(mcode_remote_client *rc, const char *worker_id,
                                const char *remote_thread_id);
bool mcode_remote_start_turn(mcode_remote_client *rc, const mcode_thread *thread,
                             const char *prompt,
                             const char *const *images, int image_count,
                             char *req_id_out, size_t req_id_cap,
                             char *err_out, size_t err_cap);
bool mcode_remote_steer_turn(mcode_remote_client *rc, const mcode_thread *thread,
                             const char *prompt,
                             const char *const *images, int image_count,
                             char *req_id_out, size_t req_id_cap,
                             char *err_out, size_t err_cap);
void mcode_remote_begin_optimistic_turn(mcode_thread *thread,
                                        const char *prompt,
                                        const char *const *images, int image_count,
                                        const char *req_id);
void mcode_remote_begin_optimistic_steer(mcode_thread *thread,
                                         const char *prompt,
                                         const char *const *images, int image_count,
                                         const char *req_id);
bool mcode_remote_stop_turn(mcode_remote_client *rc, const mcode_thread *thread);
bool mcode_remote_approve(mcode_remote_client *rc, const mcode_thread *thread,
                          mcode_approval_decision decision);
bool mcode_remote_question(mcode_remote_client *rc, const mcode_thread *thread, bool submit);
bool mcode_remote_worker_supports_queue(const mcode_remote_client *rc, const char *worker_id);
bool mcode_remote_queue_push(mcode_remote_client *rc, const mcode_thread *thread,
                             const char *msg_id, const char *prompt,
                             const char *const *images, int image_count,
                             char *req_id_out, size_t req_id_cap,
                             char *err_out, size_t err_cap);
bool mcode_remote_queue_replace(mcode_remote_client *rc, const mcode_thread *thread,
                                const char *msg_id, const char *prompt,
                                const char *const *images, int image_count,
                                char *req_id_out, size_t req_id_cap,
                                char *err_out, size_t err_cap);
bool mcode_remote_queue_action(mcode_remote_client *rc, const mcode_thread *thread,
                               const char *action, const char *msg_id,
                               int delta, bool requeue,
                               char *req_id_out, size_t req_id_cap,
                               char *err_out, size_t err_cap);

/* Remote CLI installation, updates & authentication */
bool mcode_remote_install_cli(mcode_remote_client *rc, const char *worker_id, app_agent_kind agent);
bool mcode_remote_update_cli(mcode_remote_client *rc, const char *worker_id, app_agent_kind agent);
bool mcode_remote_check_cli_updates(mcode_remote_client *rc, const char *worker_id);
bool mcode_remote_update_worker(mcode_remote_client *rc, const char *worker_id);
int mcode_remote_update_all_workers(mcode_remote_client *rc,
                                    int *out_unsupported,
                                    int *out_already_busy);
bool mcode_remote_sync_codex_auth(mcode_remote_client *rc, const char *worker_id,
                                  const char *home_override, char *err_out, size_t err_cap);
bool mcode_remote_sync_agy_auth(mcode_remote_client *rc, const char *worker_id,
                                const char *encoded_override, char *err_out, size_t err_cap);
bool mcode_remote_set_claude_token(mcode_remote_client *rc, const char *worker_id, const char *token);
bool mcode_remote_start_login(mcode_remote_client *rc, const char *worker_id, app_agent_kind agent);
bool mcode_remote_submit_login_code(mcode_remote_client *rc, const char *worker_id, const char *code);
bool mcode_remote_cancel_login(mcode_remote_client *rc, const char *worker_id);

/* Remote GitHub token sync */
bool mcode_remote_sync_github_token(mcode_remote_client *rc, const char *worker_id,
                                    const char *token, char *err_out, size_t err_cap);

const mcode_remote_auth_prompt *mcode_remote_auth_prompt_get(const mcode_remote_client *rc);
void mcode_remote_auth_prompt_clear(mcode_remote_client *rc);
bool mcode_remote_take_notice(mcode_remote_client *rc, char *msg_out, size_t msg_cap,
                              cui_tone *tone_out);

/* Remote Workspace (Git & File Explorer) RPCs */
bool mcode_remote_take_ws_event(mcode_remote_client *rc, mcode_remote_ws_event *out);
void mcode_remote_ws_event_free(mcode_remote_ws_event *ev);

bool mcode_remote_ws_status(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            const char *const *expanded_dirs, int expanded_count,
                            char *req_id_out, size_t req_id_cap);
bool mcode_remote_fs_list_dir(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                              const char *rel_path, char *req_id_out, size_t req_id_cap);
bool mcode_remote_fs_read(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                          const char *rel_path, size_t max_bytes,
                          char *req_id_out, size_t req_id_cap);
bool mcode_remote_fs_read_image(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                                const char *path, const char *git_ref,
                                bool has_if_stat, int64_t if_size,
                                int64_t if_mtime_sec, int64_t if_mtime_nsec,
                                char *req_id_out, size_t req_id_cap);
bool mcode_remote_fs_write(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                           const char *rel_path, const char *text, size_t text_len,
                           bool force, bool has_expected_stat,
                           int64_t expected_size, int64_t expected_mtime_sec,
                           int64_t expected_mtime_nsec,
                           char *req_id_out, size_t req_id_cap);
bool mcode_remote_fs_create(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            const char *rel_path, bool is_dir,
                            char *req_id_out, size_t req_id_cap);
bool mcode_remote_fs_rename(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            const char *old_path, const char *new_path,
                            char *req_id_out, size_t req_id_cap);
bool mcode_remote_fs_delete(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            const char (*paths)[512], int path_count,
                            char *req_id_out, size_t req_id_cap);
bool mcode_remote_fs_list_files(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                                char *req_id_out, size_t req_id_cap);
bool mcode_remote_fs_search(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            const char *query, const mcode_search_opts *opts,
                            char *req_id_out, size_t req_id_cap);
bool mcode_remote_fs_replace(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                             const char *query, const char *replacement,
                             const mcode_search_opts *opts,
                             char *req_id_out, size_t req_id_cap);
bool mcode_remote_git_diff(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                           const mcode_diff_file *file,
                           char *req_id_out, size_t req_id_cap);
bool mcode_remote_git_action(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                             const char *action, const char *rel_path,
                             const char *arg1, const char *arg2,
                             bool flag1, bool flag2,
                             char *req_id_out, size_t req_id_cap);
bool mcode_remote_git_op(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                         mcode_git_op_kind kind,
                         char *req_id_out, size_t req_id_cap);
bool mcode_remote_git_tools(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            char *req_id_out, size_t req_id_cap);
bool mcode_remote_git_show_commit(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                                  const char *hash,
                                  char *req_id_out, size_t req_id_cap);
bool mcode_remote_git_commit_ctx(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                                 bool staged_only,
                                 char *req_id_out, size_t req_id_cap);
bool mcode_remote_git_create_pr(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                                const char *title, const char *body,
                                const char *commit_msg, bool staged_only,
                                char *req_id_out, size_t req_id_cap);

/* Remote Terminal PTY RPCs */
bool mcode_remote_term_open(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            int cols, int rows,
                            char *req_id_out, size_t req_id_cap);
bool mcode_remote_term_input(mcode_remote_client *rc, const char *worker_id,
                             const char *term_id, const char *data, size_t len);
bool mcode_remote_term_resize(mcode_remote_client *rc, const char *worker_id,
                              const char *term_id, int cols, int rows);
bool mcode_remote_term_close(mcode_remote_client *rc, const char *worker_id,
                             const char *term_id);

#endif /* MCODE_REMOTE_H */
