#ifndef MCODE_STORE_H
#define MCODE_STORE_H

#include "mcode_types.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct sqlite3;

enum {
    MCODE_THREADS_PAGE_SIZE = 50,
    MCODE_SEARCH_THREAD_MAX = 200,
    MCODE_MAX_LOADED_TURN_THREADS = 32,
};

typedef struct {
    int64_t input_tokens;
    int64_t output_tokens;
    int64_t cached_tokens;
    double cost_usd;
    double duration_sec;
    int turns;
    int threads;
} mcode_usage_row;

typedef struct {
    mcode_usage_row total;
    mcode_usage_row by_agent[APP_AGENT_COUNT];
} mcode_usage_scope_totals;

typedef struct {
    mcode_usage_scope_totals scopes[3]; /* 0 = Today, 1 = 7d, 2 = All */
} mcode_usage_totals;

typedef struct {
    mcode_project *projects;
    int project_count;
    int project_cap;

    mcode_thread *threads;
    int thread_count;
    int thread_cap;

    mcode_prompt_snippet *snippets;
    int snippet_count;
    int snippet_cap;

    char selected_project_id[MCODE_ID_MAX]; /* "" = All Projects */
    char selected_thread_id[MCODE_ID_MAX];
    char default_project_dir[MCODE_PATH_MAX];

    /* Persisted UI layout state */
    float sidebar_ratio;
    float diff_ratio;
    float right_split_ratio;
    float terminal_ratio;
    bool show_sidebar;
    bool show_diff_panel;
    bool show_terminal_panel;
    bool diff_inline_mode;
    bool settled_expanded;
    bool changes_expanded;
    bool files_expanded;

    /* Open SQLite handle, pagination state, and deletion tombstones */
    struct sqlite3 *db;
    char db_path[MCODE_PATH_MAX];
    int64_t next_thread_pos;
    int total_settled_threads;
    int64_t settled_cursor_pos;
    char settled_cursor_id[MCODE_ID_MAX];
    bool settled_cursor_exhausted;
    uint64_t revision;
    uint64_t turn_access_seq;

    char (*deleted_thread_ids)[MCODE_ID_MAX];
    int deleted_thread_count;
    int deleted_thread_cap;

    char (*deleted_project_ids)[MCODE_ID_MAX];
    int deleted_project_count;
    int deleted_project_cap;

    /* Persisted sidebar collapse state for remote workers and remote projects */
    char (*collapsed_remote_workers)[MCODE_ID_MAX];
    int collapsed_remote_worker_count;
    int collapsed_remote_worker_cap;

    char (*collapsed_remote_projects)[MCODE_ID_MAX];
    int collapsed_remote_project_count;
    int collapsed_remote_project_cap;
} mcode_store;

void mcode_store_init(mcode_store *store);
void mcode_store_free(mcode_store *store);

/* Persisted collapse state for remote machines (worker_id) and remote projects (rem:<wid>:<pid>). */
bool mcode_store_is_remote_worker_collapsed(const mcode_store *store, const char *worker_id);
bool mcode_store_set_remote_worker_collapsed(mcode_store *store, const char *worker_id, bool collapsed);
bool mcode_store_is_remote_project_collapsed(const mcode_store *store, const char *local_project_id);
bool mcode_store_set_remote_project_collapsed(mcode_store *store, const char *local_project_id, bool collapsed);

/* Project & thread lookup / mutations */
mcode_project *mcode_store_find_project(mcode_store *store, const char *id);
mcode_project *mcode_store_find_project_by_path(mcode_store *store, const char *path);
mcode_project *mcode_store_add_project(mcode_store *store, const char *path, const char *name);
mcode_project *mcode_store_move_project_to_top(mcode_store *store, const char *id);
bool mcode_store_remove_project(mcode_store *store, const char *id);

mcode_thread *mcode_store_find_thread(mcode_store *store, const char *id);
mcode_thread *mcode_store_find_or_load_thread(mcode_store *store, const char *id);
/* Load the comparison's run headers. This can move pointers into store->threads. */
bool mcode_store_load_comparison_runs(mcode_store *store, const char *comparison_id);
mcode_thread *mcode_store_selected_thread(mcode_store *store);
mcode_thread *mcode_store_add_thread(mcode_store *store, const mcode_project *proj,
                                     const char *title, app_agent_kind agent,
                                     const char *model, bool auto_approve,
                                     const char *workdir, const char *branch);
bool mcode_store_remove_thread(mcode_store *store, const char *id);

/* Lazily load a thread's turns from SQLite if not yet hydrated in memory. */
bool mcode_store_ensure_turns_loaded(mcode_store *store, mcode_thread *thread);

/* Pagination helpers for sidebar lists backed by SQLite. */
int mcode_store_project_unloaded_open_count(const mcode_store *store, const char *project_id);
int mcode_store_unloaded_settled_count(const mcode_store *store);
int mcode_store_load_more_project_threads(mcode_store *store, const char *project_id, int page_size);
int mcode_store_load_more_settled_threads(mcode_store *store, int page_size);

/* Full-text thread search via SQLite FTS5 (+ unsaved in-memory fallback).
 * Hydrates matching thread headers into store->threads[] (without loading turns)
 * and writes up to `max_out` matching thread IDs into `out_ids`. Matches in
 * comparison runs use the first run's ID so each comparison appears once. */
int mcode_store_search_threads(mcode_store *store, const char *query,
                               char (*out_ids)[MCODE_ID_MAX], int max_out);

/* Aggregate Today / 7d / All usage stats across SQLite + unsaved dirty threads. */
bool mcode_store_query_usage_totals(mcode_store *store, int64_t today_start,
                                    int64_t week_start, mcode_usage_totals *out);

/* SQLite persistence to <settings_dir>/mcode.db (WAL mode).
 * Loads only the initial page of thread headers per project/settled plus the
 * selected thread's turns. */
bool mcode_store_load(mcode_store *store, const char *path);
bool mcode_store_save(mcode_store *store, const char *path);

/* Fork an existing thread (up to `max_turns`, or all turns when < 0). */
mcode_thread *mcode_store_fork_thread(mcode_store *store, const mcode_thread *src,
                                      int max_turns, const char *title_override);
/* Truncate a thread's turns to `keep_turns` (for edit/rewind). */
bool mcode_store_truncate_turns(mcode_thread *thread, int keep_turns);
/* Export a thread transcript to Markdown (caller frees returned buffer). */
char *mcode_store_export_thread_markdown(const mcode_thread *thread, const mcode_project *proj);

/* Global (project_id == "" or NULL) and per-project reusable prompt snippets. */
mcode_prompt_snippet *mcode_store_add_snippet(mcode_store *store, const char *project_id,
                                              const char *name, const char *body);
mcode_prompt_snippet *mcode_store_find_snippet(mcode_store *store, const char *id);
bool mcode_store_update_snippet(mcode_store *store, const char *id, const char *project_id,
                                const char *name, const char *body);
bool mcode_store_remove_snippet(mcode_store *store, const char *id);

#endif
