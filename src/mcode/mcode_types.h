#ifndef MCODE_TYPES_H
#define MCODE_TYPES_H

#include <cui/cui.h>
#include "settings.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    MCODE_ID_MAX = 64,
    MCODE_NAME_MAX = 160,
    MCODE_PATH_MAX = 1024,
    MCODE_BRANCH_MAX = 128,
    MCODE_CMD_MAX = 512,
    MCODE_SESSION_MAX = 192,
    MCODE_MAX_QUICK_ACTIONS = 16,
    MCODE_SNIPPET_NAME_MAX = 64,
    MCODE_SNIPPET_BODY_MAX = 2048,
    MCODE_COMPOSER_MAX = 131072,
    MCODE_MAX_PROMPT_IMAGES = 20,
};

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} mcode_str;

void mcode_str_init(mcode_str *s);
void mcode_str_free(mcode_str *s);
void mcode_str_clear(mcode_str *s);
bool mcode_str_append(mcode_str *s, const char *data, size_t n);
bool mcode_str_append_cstr(mcode_str *s, const char *cstr);
bool mcode_str_set(mcode_str *s, const char *cstr);
/* Ensure s->data has at least min_cap bytes (NUL-terminated) for in-place editing. */
char *mcode_str_reserve(mcode_str *s, size_t min_cap);
/* Sync s->len after in-place modification of s->data. */
void mcode_str_sync_len(mcode_str *s);
const char *mcode_str_cstr(const mcode_str *s);

typedef struct {
    char **items;
    int count;
    int cap;
} mcode_image_list;

void mcode_image_list_init(mcode_image_list *list);
void mcode_image_list_free(mcode_image_list *list);
void mcode_image_list_clear(mcode_image_list *list);
bool mcode_image_list_add(mcode_image_list *list, const char *path);
bool mcode_image_list_remove(mcode_image_list *list, int index);
bool mcode_image_list_copy(mcode_image_list *dst, const mcode_image_list *src);
bool mcode_image_list_append_from(mcode_image_list *dst, const char *const *paths, int count);

typedef struct {
    char name[64];
    char command[MCODE_CMD_MAX];
} mcode_quick_action;

typedef struct {
    char id[MCODE_ID_MAX];
    char project_id[MCODE_ID_MAX]; /* "" = Global, else project ID */
    char name[MCODE_SNIPPET_NAME_MAX];
    char body[MCODE_SNIPPET_BODY_MAX];
} mcode_prompt_snippet;

typedef struct {
    char id[MCODE_ID_MAX];
    char name[MCODE_NAME_MAX];
    char path[MCODE_PATH_MAX];
    char default_branch[MCODE_BRANCH_MAX];
    char remote_url[512];
    bool is_git_repo;
    bool collapsed;
    mcode_quick_action actions[MCODE_MAX_QUICK_ACTIONS];
    int action_count;
    char custom_instructions[2048];
    char env_vars[2048];
    char mcp_config_path[MCODE_PATH_MAX];

    /* Local Android release AAB signing config (persisted in local SQLite, never synced remotely).
     * shortcut: keystore passwords are stored in local mcode.db; move to OS keychain if shared-account hardening is needed. */
    char android_sign_store_path[MCODE_PATH_MAX];
    char android_sign_store_pass[128];
    char android_sign_key_alias[128];
    char android_sign_key_pass[128];

    /* SQLite pagination & sidebar UI tracking (not persisted) */
    int total_open_threads;
    int64_t open_cursor_pos;
    char open_cursor_id[MCODE_ID_MAX];
    bool open_cursor_exhausted;
    bool show_all_threads;

    /* Remote worker mirror metadata (not persisted in local SQLite) */
    char remote_worker_id[MCODE_ID_MAX];
    char remote_worker_name[96];
    char remote_project_id[MCODE_ID_MAX];
    bool remote_config_dirty;
    char remote_config_pending_req[32];
} mcode_project;

typedef enum {
    MCODE_BLOCK_TEXT = 0,
    MCODE_BLOCK_REASONING,
    MCODE_BLOCK_TOOL,
    MCODE_BLOCK_ERROR,
    MCODE_BLOCK_STEER,
    MCODE_BLOCK_IMAGE,
    MCODE_BLOCK_PLAN,
    MCODE_BLOCK_NOTICE,
} mcode_block_kind;

typedef struct {
    mcode_block_kind kind;
    mcode_str text;

    /* Reasoning fields */
    bool thinking;

    /* Tool call fields */
    char tool_id[128];
    char tool_name[96];
    char tool_detail[256];
    mcode_str input;
    mcode_str output;
    cui_task_status status;

    /* Image block fields */
    char image_path[MCODE_PATH_MAX];
    /* Attached images for inline steer blocks (MCODE_BLOCK_STEER) */
    mcode_image_list images;

    /* Notice block fields */
    cui_tone notice_tone;

    double started_mono;
    float duration_sec;
    bool optimistic;
} mcode_block;

enum {
    MCODE_MAX_PLAN_STEPS = 32,
    MCODE_MAX_QUESTIONS = 6,
    MCODE_MAX_QUESTION_OPTIONS = 8,
};

typedef struct {
    char title[256];
    char detail[256];
    cui_task_status status;
} mcode_plan_step;

typedef struct {
    mcode_str prompt;
    mcode_image_list prompt_images;
    int64_t created_at;
    double started_mono;
    float duration_sec;
    bool running;
    bool failed;
    bool steered;
    bool optimistic;
    int vote;
    int64_t input_tokens;
    int64_t output_tokens;
    int64_t cached_tokens;
    int64_t context_tokens;
    int64_t context_window;
    double cost_usd;

    mcode_block *blocks;
    int block_count;
    int block_cap;

    /* Structured live task/plan checklist (Codex turn/plan/updated, Claude TodoWrite, ACP plan) */
    mcode_plan_step *plan_steps;
    int plan_step_count;
    char plan_title[160];

    /* Optional Git tree hash captured before this turn for file checkpoint/rewind */
    char checkpoint_tree[65];
    /* Optional provider-assigned turn ID (e.g. Codex turn/started id for native fork/revert) */
    char provider_turn_id[128];
} mcode_turn;

enum {
    MCODE_MAX_QUOTA_GROUPS = 4,
    MCODE_MAX_RESET_CREDITS = 8,
};

typedef struct {
    bool available;
    int used_percent;          /* 0..100 */
    int64_t window_mins;       /* e.g. 300 (5h), 10080 (7d) */
    int64_t resets_at;         /* Unix epoch seconds, 0 if unknown */
} mcode_rate_window;

typedef struct {
    char name[64];             /* e.g. "Gemini Models", "Claude and GPT models" */
    mcode_rate_window primary;   /* rolling short window (e.g. 5h) */
    mcode_rate_window secondary; /* rolling weekly window (e.g. 7d) */
} mcode_quota_group;

typedef struct {
    char id[128];              /* Opaque backend identifier */
    char reset_type[32];       /* e.g. "codexRateLimits" */
    char status[24];           /* e.g. "available", "redeeming", "redeemed" */
    int64_t granted_at;        /* Unix epoch seconds, 0 if unknown */
    int64_t expires_at;        /* Unix epoch seconds, 0 if none/unknown */
    char title[96];            /* e.g. "Full reset (Weekly + 5 hr)" */
    char description[256];     /* Backend-provided display description */
} mcode_reset_credit;

typedef struct {
    bool available;
    bool loading;
    bool auth_checked;
    bool logged_in;
    char auth_method[32];      /* e.g. "claude.ai", "api_key", "none" */
    char plan[48];             /* e.g. "plus", "pro", "team", "enterprise" */
    mcode_rate_window primary;   /* rolling short window (e.g. 5h) */
    mcode_rate_window secondary; /* rolling weekly window (e.g. 7d) */
    mcode_quota_group groups[MCODE_MAX_QUOTA_GROUPS];
    int group_count;
    bool reset_credits_checked;
    int64_t reset_credits_available;
    mcode_reset_credit reset_credits[MCODE_MAX_RESET_CREDITS];
    int reset_credit_count;
    bool has_credits;
    bool unlimited_credits;
    char credits_balance[32];
    int64_t account_today_tokens;
    int64_t account_lifetime_tokens;
    double account_cost_usd;
    int current_streak_days;
    double updated_mono;
    int64_t updated_epoch;
    char error[160];
} mcode_provider_quota;

typedef struct {
    char path[512];
    char status[4];
    int added;
    int removed;
    bool untracked;
    bool staged;
    bool unstaged;
    bool conflicted;
} mcode_diff_file;

typedef enum {
    MCODE_THREAD_ACTIVE = 0,
    MCODE_THREAD_SNOOZED,
    MCODE_THREAD_SETTLED,
} mcode_thread_state;

typedef enum {
    MCODE_SPEED_DEFAULT = 0,
    MCODE_SPEED_STANDARD,
    MCODE_SPEED_FAST,
} mcode_speed_mode;

typedef app_permission_mode mcode_permission_mode;
#define MCODE_PERM_SUPERVISED   APP_PERM_SUPERVISED
#define MCODE_PERM_ACCEPT_EDITS APP_PERM_ACCEPT_EDITS
#define MCODE_PERM_FULL_ACCESS  APP_PERM_FULL_ACCESS
#define MCODE_PERM_PLAN         APP_PERM_PLAN

typedef enum {
    MCODE_APPROVAL_NONE = 0,
    MCODE_APPROVAL_ALLOW_ONCE,
    MCODE_APPROVAL_ALLOW_SESSION,
    MCODE_APPROVAL_DENY,
} mcode_approval_decision;

typedef struct {
    bool active;
    char title[160];
    char tool_name[96];
    char command[512];
    char reason[512];
    char details[2048];
    bool can_allow_session;
} mcode_pending_approval;

typedef enum {
    MCODE_QVAL_STRING = 0,
    MCODE_QVAL_BOOL,
    MCODE_QVAL_INT,
    MCODE_QVAL_NUMBER,
} mcode_question_value_kind;

typedef struct {
    char label[256];
    char value[128];
    char description[256];
} mcode_question_option;

typedef struct {
    char id[96];
    char other_id[96];
    char header[96];
    char question[512];
    mcode_question_option options[MCODE_MAX_QUESTION_OPTIONS];
    int option_count;
    bool multi_select;
    bool allow_other;
    bool is_secret;
    mcode_question_value_kind value_kind;
    uint32_t selected_mask;
    char other_text[512];
} mcode_question_item;

typedef struct {
    bool active;
    bool is_async; /* Non-blocking async question answered via steer or follow-up turn */
    mcode_question_item items[MCODE_MAX_QUESTIONS];
    int count;
} mcode_pending_question;

typedef struct {
    char id[MCODE_ID_MAX];
    mcode_str text;
    mcode_image_list images;
    int64_t created_at;
} mcode_queued_msg;

struct mcode_agent_run;
struct mcode_title_run;

typedef struct {
    char id[MCODE_ID_MAX];
    char project_id[MCODE_ID_MAX];
    char comparison_id[MCODE_ID_MAX]; /* First run's thread ID for a multi-provider test. */
    char title[MCODE_NAME_MAX];
    app_agent_kind agent;
    char model[APP_MODEL_NAME_MAX];
    char reasoning_effort[32];
    mcode_speed_mode speed_mode;
    mcode_permission_mode perm_mode;
    bool auto_approve;
    char workdir[MCODE_PATH_MAX];
    char branch[MCODE_BRANCH_MAX];
    bool is_worktree;
    char worktree_base[MCODE_PATH_MAX];
    char session_id[MCODE_SESSION_MAX];
    bool session_fork_pending;      /* Next turn natively forks session_id (Claude --fork-session / Codex thread/fork) */
    char fork_last_turn_id[128];    /* Optional Codex inclusive lastTurnId for partial thread/fork */
    char revert_before_turn_id[128];/* Optional Codex beforeTurnId for native thread/revert before next turn */
    mcode_thread_state state;
    int64_t created_at;
    int64_t updated_at;

    mcode_turn *turns;
    int turn_count;
    int turn_cap;
    bool turns_dirty;
    bool turns_loaded;
    int stored_turn_count;
    bool last_turn_failed;

    /* SQLite ordering & lazy hydration bookkeeping (runtime) */
    int64_t position;
    bool in_db;
    mcode_thread_state db_state;
    uint64_t saved_header_hash;
    uint64_t last_turn_access_seq;

    /* Queued follow-up messages (FIFO, persisted) */
    mcode_queued_msg *queued_msgs;
    int queued_count;
    int queued_cap;

    /* Live runtime state (not persisted) */
    bool is_draft;
    bool has_unread;
    char remote_worker_id[MCODE_ID_MAX];
    char remote_worker_name[96];
    char remote_thread_id[MCODE_ID_MAX];
    bool remote_running;
    bool remote_hydrated;
    bool remote_hydrating;
    bool remote_stale;
    bool remote_stream_dirty;
    double remote_hydrate_req_mono;
    char remote_pending_turn_req[32];
    int remote_pending_base_turns;
    char remote_pending_steer_req[32];
    int remote_pending_steer_base_blocks;
    char remote_pending_queue_req[32];
    int remote_queued_count;
    struct mcode_agent_run *active_run;
    struct mcode_title_run *title_run;
    char title_auto_fallback[MCODE_NAME_MAX];
    char status_text[160];
    double run_started_mono;
    mcode_pending_approval pending_approval;
    mcode_pending_question pending_question;
    bool queue_paused;
    bool stop_requested;
    bool steer_pending;
    mcode_str pending_steer;
    mcode_image_list pending_steer_images;

    mcode_diff_file *diff_files;
    int diff_file_count;
    int total_added;
    int total_removed;
    int selected_diff_file;

    mcode_str composer_draft;
    mcode_image_list composer_images;

    /* Persisted transcript scroll state */
    float scroll_y;
    bool has_scroll_y;
    bool scroll_at_bottom;

    /* Live transcript scroll control (not persisted) */
    int scroll_to_bottom_frames;
    bool scroll_ui_ready;
    bool scroll_restore_pending;
    int scroll_restore_frames;
    int scroll_restore_settled;
} mcode_thread;

/* Monotonic clock in seconds. */
double mcode_now_mono(void);
/* Current Unix epoch timestamp in seconds. */
int64_t mcode_now_epoch(void);
/* Generate a short unique hex ID. */
void mcode_gen_id(char *out, size_t cap, const char *prefix);
/* Copy a filesystem path and strip redundant trailing slashes. */
void mcode_normalize_path(char *out, size_t cap, const char *path);
/* UTF-8 validation, boundary-safe truncation/copy, and U+FFFD sanitization. */
bool mcode_utf8_is_valid(const char *s, size_t len);
size_t mcode_utf8_truncate_len(const char *s, size_t max_bytes);
bool mcode_utf8_sanitize(mcode_str *out, const char *s, size_t len);
void mcode_utf8_copy(char *dst, size_t cap, const char *src);
/* Resolve user's home directory (HOME, with USERPROFILE fallback on Windows). */
const char *mcode_home_dir(void);

/* Helper constructors / destructors for turns and blocks. */
mcode_turn *mcode_thread_add_turn(mcode_thread *thread, const char *prompt);
mcode_block *mcode_turn_add_block(mcode_turn *turn, mcode_block_kind kind);
mcode_block *mcode_turn_find_tool(mcode_turn *turn, const char *tool_id);
void mcode_turn_finish_reasoning(mcode_turn *turn);
void mcode_turn_free(mcode_turn *turn);
void mcode_thread_free(mcode_thread *thread);
/* Copy text into thread->composer_draft, UTF-8-safely clamped to MCODE_COMPOSER_MAX - 1 bytes. */
bool mcode_thread_set_composer_draft(mcode_thread *thread, const char *text);
/* Derive a normalized slash-command trigger (e.g. "/review-diff") from a snippet name. */
bool mcode_snippet_slash_cmd(const char *name, char *out, size_t cap);

static inline bool mcode_project_is_remote(const mcode_project *p) {
    return p && p->remote_worker_id[0] != '\0';
}

static inline bool mcode_thread_is_remote(const mcode_thread *t) {
    return t && t->remote_worker_id[0] != '\0';
}

static inline bool mcode_thread_is_running(const mcode_thread *t) {
    return t && (t->active_run != NULL || t->remote_running);
}

static inline bool mcode_thread_is_comparison_child(const mcode_thread *t) {
    return t && t->comparison_id[0] && strcmp(t->id, t->comparison_id) != 0;
}

static inline int mcode_thread_turn_count(const mcode_thread *t) {
    if (!t) return 0;
    return t->turns_loaded ? t->turn_count : t->stored_turn_count;
}

static inline int mcode_thread_queued_count(const mcode_thread *t) {
    if (!t) return 0;
    if (mcode_thread_is_remote(t) && !t->remote_hydrated && t->queued_count == 0) {
        return t->remote_queued_count;
    }
    return t->queued_count;
}

static inline bool mcode_thread_last_failed(const mcode_thread *t) {
    if (!t) return false;
    if (t->turns_loaded) return t->turn_count > 0 && t->turns[t->turn_count - 1].failed;
    return t->last_turn_failed;
}

/* Per-thread follow-up message queue helpers (FIFO). */
mcode_queued_msg *mcode_thread_queue_push_ex(mcode_thread *thread, const char *text,
                                             const char *const *images, int image_count);
mcode_queued_msg *mcode_thread_queue_push_front_ex(mcode_thread *thread, const char *text,
                                                   const char *const *images, int image_count);
bool mcode_thread_queue_pop_front_ex(mcode_thread *thread, mcode_str *out_text,
                                     mcode_image_list *out_images);
bool mcode_thread_queue_remove(mcode_thread *thread, int index);
bool mcode_thread_queue_move(mcode_thread *thread, int from_idx, int to_idx);
void mcode_thread_queue_clear(mcode_thread *thread);

#endif
