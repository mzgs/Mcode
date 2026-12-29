#ifndef MCODE_UI_H
#define MCODE_UI_H

#include "app_chrome.h"
#include "mcode_agent.h"
#include "mcode_cli_updates.h"
#include "mcode_editor.h"
#include "mcode_files.h"
#include "mcode_git.h"
#include "mcode_proc.h"
#include "mcode_remote.h"
#include "mcode_store.h"
#include "mcode_thread.h"
#include <cui/cui_vterm.h>
#include <stdbool.h>

enum {
    MCODE_MAX_DISCOVERED_REPOS = 32,
    MCODE_NAV_HISTORY_MAX = 64,
    MCODE_IMAGE_CACHE_MAX = 64,
    MCODE_MAX_INSPECTOR_TABS = 12,
    MCODE_MAX_SAVED_WORKSPACES = 64,
    MCODE_MAX_PROJECT_TERM_TABS = 8,
    MCODE_MAX_TERM_TABS = 64,
    MCODE_MAX_GIT_BRANCHES = 64,
    MCODE_MAX_GIT_STASHES = 32,
    MCODE_MAX_GIT_COMMITS = 40,
    MCODE_MAX_GIT_WORKTREES = 32,
    MCODE_MAX_SEARCH_HITS = 200,
    /* shortcut: bound one test to eight parallel runs, raise the cap for larger comparisons. */
    MCODE_MAX_PROVIDER_TEST_RUNS = 8,
};

typedef struct {
    char path[MCODE_PATH_MAX];
    cui_texture tex;
    int width;
    int height;
    int64_t file_size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    uint64_t last_used_frame;
    double checked_mono;
    bool occupied;
    bool failed;
} mcode_image_cache_entry;

typedef struct mcode_remote_image_loader mcode_remote_image_loader;
typedef struct mcode_worker_image_loader mcode_worker_image_loader;

typedef struct {
    mcode_image_cache_entry *entries;
    int entry_cap;
    cui_texture *retired_tex;
    int retired_count;
    int retired_cap;
    uint64_t retired_flushed_frame;
    mcode_remote_image_loader *remote_loader;
    mcode_worker_image_loader *worker_loader;
    char remote_cache_dir[MCODE_PATH_MAX];
} mcode_image_cache;

typedef enum {
    MCODE_PROJ_DIALOG_OPEN = 0,
    MCODE_PROJ_DIALOG_CREATE,
    MCODE_PROJ_DIALOG_CLONE,
    MCODE_PROJ_DIALOG_GITHUB,
} mcode_project_dialog_mode;

typedef enum {
    MCODE_GITHUB_IDLE = 0,
    MCODE_GITHUB_LOADING,
    MCODE_GITHUB_NO_TOKEN,
    MCODE_GITHUB_READY,
    MCODE_GITHUB_ERROR,
} mcode_github_state;

typedef struct mcode_github_fetch mcode_github_fetch;

typedef enum {
    MCODE_TAB_DIFF = 0,
    MCODE_TAB_FILE,
    MCODE_TAB_COMMIT,
} mcode_tab_kind;

typedef struct {
    int id;
    mcode_tab_kind kind;
    char title[128];
    char workdir[MCODE_PATH_MAX];
    char rel_path[512];
    bool staged;

    /* Editable file text (MCODE_TAB_FILE) or commit patch (MCODE_TAB_COMMIT) */
    char *text;
    size_t buf_cap;
    bool dirty;
    bool is_binary;
    bool truncated;
    bool full_loaded;
    int64_t file_size;
    int64_t disk_mtime_sec;
    int64_t disk_mtime_nsec;
    int64_t disk_size;
    uint64_t disk_hash;
    bool has_disk_stat;
    bool has_disk_hash;
    bool disk_changed;
    bool disk_deleted;
    int reload_gen;
    int pending_goto_line;
    int editor_cursor;
    int editor_anchor;
    int editor_line;

    /* Image preview & visual before/after image diff */
    cui_image_view img_view;
    cui_image_view img_old_view;
    char img_path[MCODE_PATH_MAX];
    char img_old_path[MCODE_PATH_MAX];
    char img_loaded_key[128];
    int img_diff_gen;

    /* Diff state (MCODE_TAB_DIFF) */
    char *diff_old;
    char *diff_new;
    char diff_status[4];
    bool diff_untracked;
    bool diff_conflicted;
    int diff_added;
    int diff_removed;
    int diff_change_idx;
    int diff_change_count;

    /* Commit state (MCODE_TAB_COMMIT) */
    char commit_hash[48];

    /* Remote workspace backing (when remote.worker_id[0] != '\0') */
    mcode_remote_ws_ref remote;
    bool remote_loading;
    bool remote_saving;
    char remote_req_id[32];
    char remote_save_req_id[32];
} mcode_inspector_tab;

typedef struct {
    int id; /* Stable workspace ID for CUI scroll containers */
    char project_id[MCODE_ID_MAX];
    char workdir[MCODE_PATH_MAX];
    char remote_worker_id[MCODE_ID_MAX];
    char remote_project_id[MCODE_ID_MAX];
    char last_thread_id[MCODE_ID_MAX];
    uint64_t last_active_seq;

    mcode_inspector_tab tabs[MCODE_MAX_INSPECTOR_TABS];
    int tab_count;
    int active_tab; /* -1 = Chat, 0..tab_count-1 = inspector tab */

    mcode_file_tree file_tree;
    char sidebar_commit_msg[512];
    bool staged_expanded;
    char git_selected_path[512];
    bool git_selected_staged;

    bool project_search_show_replace;
    bool project_search_show_filters;
    int project_search_selected;
    char project_search_root[MCODE_PATH_MAX];
    mcode_remote_ws_ref project_search_remote;
    char project_search_query[160];
    char project_search_replace[160];
    char project_search_include[160];
    char project_search_exclude[160];
    char project_search_last_query[160];
    bool project_search_last_case;
    bool project_search_last_regex;
    char project_search_err[192];
    char project_search_status[160];
    bool project_search_case;
    bool project_search_regex;
    mcode_search_hit *project_search_hits;
    int project_search_hit_count;
} mcode_workspace_state;

typedef struct {
    int id;
    cui_vterm_session *session;
    char cwd[MCODE_PATH_MAX];
    char label[64];
    char project_id[MCODE_ID_MAX];
    bool is_custom_cmd;
    uint64_t last_active_seq;

    /* Remote terminal backing (when is_remote == true) */
    bool is_remote;
    mcode_remote_ws_ref remote;
    char remote_req_id[32];
    char remote_term_id[32];
    bool remote_connecting;
    bool remote_ready;
    bool remote_exited;
    int remote_exit_code;
    bool remote_feeding;
    int remote_last_cols;
    int remote_last_rows;
    char remote_error[192];
    void *remote_cb_ctx;
    mcode_str remote_pending_in;

    char *pending_cmd;
    double pending_cmd_at;
} mcode_term_tab;

typedef enum {
    MCODE_FS_MODAL_NEW_FILE = 0,
    MCODE_FS_MODAL_NEW_FOLDER,
    MCODE_FS_MODAL_RENAME,
} mcode_fs_modal_kind;

typedef enum {
    MCODE_FILE_CTX_NONE = 0,
    MCODE_FILE_CTX_TREE,
    MCODE_FILE_CTX_CHANGE,
    MCODE_FILE_CTX_FILES_HDR,
    MCODE_FILE_CTX_CHAT,
    MCODE_FILE_CTX_EDITOR,
    MCODE_FILE_CTX_TERM,
    MCODE_FILE_CTX_TAB,
    MCODE_FILE_CTX_LOGCAT,
} mcode_file_ctx_kind;

typedef enum {
    MCODE_COMMIT_GEN_NONE = 0,
    MCODE_COMMIT_GEN_SIDEBAR,
    MCODE_COMMIT_GEN_DIALOG,
} mcode_commit_gen_target;

typedef enum {
    MCODE_POST_COMMIT_NONE = 0,
    MCODE_POST_COMMIT_PUSH,
    MCODE_POST_COMMIT_SYNC,
} mcode_post_commit_action;

typedef enum {
    MCODE_DISCARD_ALL = 0,
    MCODE_DISCARD_FILE,
    MCODE_DISCARD_STASH,
} mcode_discard_kind;

typedef enum {
    MCODE_UNSAVED_NONE = 0,
    MCODE_UNSAVED_CLOSE_TAB,
    MCODE_UNSAVED_CLOSE_ALL_TABS,
    MCODE_UNSAVED_CLOSE_OTHER_TABS,
    MCODE_UNSAVED_QUIT,
} mcode_unsaved_action;

typedef struct {
    int id;
    int agent;
    char model[APP_MODEL_NAME_MAX];
    char effort[APP_EFFORT_NAME_MAX];
    bool custom_model;
} mcode_provider_test_run;

typedef struct {
    char workdir[MCODE_PATH_MAX];
    char source[512];
    cui_id row;
    cui_vec2 origin;
    int click_mods;
    bool active;
    bool cancelled;
    int target; /* Current frame only. -1 is the project root, -2 means no target. */
} mcode_file_drag;

typedef struct mcode_provider_test_setup mcode_provider_test_setup;
typedef struct mcode_android_ui mcode_android_ui;
typedef struct mcode_ios_ui mcode_ios_ui;

typedef struct {
    app_chrome *chrome;
    mcode_store store;
    char state_path[MCODE_PATH_MAX];
    bool state_dirty;
    double state_dirty_since;
    bool stream_dirty;
    double last_state_save_mono;
    int state_save_fail_count;
    double state_save_retry_after;
    bool remote_config_dirty;
    double remote_config_dirty_since;

    mcode_cli_status cli_status;
    double cli_checked_at;
    app_external_editor detected_editor;
    mcode_cli_updates cli_updates;
    mcode_cli_install_plan cli_install_plans[APP_AGENT_COUNT];
    bool cli_install_plans_ready;
    double cli_updates_checked_at;
    double cli_updates_local_recheck_at;
    bool cli_updates_open_requested;
    bool cli_updates_manual_check_pending;
    mcode_model_catalog models;
    mcode_command_catalog commands;
    int skill_tab;
    struct mcode_skill_scan *skill_scan;
    char skill_filter[128];
    bool skill_delete_open;
    char skill_delete_path[MCODE_PATH_MAX];
    mcode_usage_tracker usage;
    double usage_checked_at;
    int usage_tab;   /* 0 = Limits, 1 = Activity */
    int usage_scope; /* 0 = Today, 1 = 7d, 2 = All */
    bool usage_resets_expanded;
    bool usage_open_requested;
    bool attention_open_requested;

    /* Model picker popover state */
    char model_search[128];
    char text_gen_model_search[128];
    app_agent_kind text_gen_browse_agent;

    /* Cached real provider icon textures (Claude, Codex, Antigravity) */
    cui_texture provider_icons[APP_AGENT_COUNT];
    bool provider_icons_loaded;

    /* Shared LRU texture cache for local PNG/JPEG image previews */
    mcode_image_cache image_cache;

    /* Image preview lightbox modal state */
    bool image_lightbox_open;
    int image_lightbox_snap_frames;
    char image_lightbox_path[MCODE_PATH_MAX];
    mcode_remote_ws_ref image_lightbox_remote;
    char image_lightbox_remote_path[MCODE_PATH_MAX];
    char image_lightbox_title[256];
    cui_image_view image_lightbox_view;

    /* File Explorer quick preview modal state (Space key) */
    bool quick_preview_open;
    bool quick_preview_is_binary;
    bool quick_preview_truncated;
    bool quick_preview_remote_loading;
    bool quick_preview_find_focused;
    int quick_preview_snap_frames;
    int quick_preview_gen;
    uint64_t quick_preview_opened_frame;
    cui_id quick_preview_restore_focus;
    char quick_preview_workdir[MCODE_PATH_MAX];
    char quick_preview_rel_path[512];
    mcode_remote_ws_ref quick_preview_remote;
    char quick_preview_remote_req[32];
    char quick_preview_img_path[MCODE_PATH_MAX];
    cui_image_view quick_preview_img_view;
    char *quick_preview_text;
    size_t quick_preview_cap;
    int64_t quick_preview_file_size;
    char quick_preview_err[256];

    /* Sidebar search & filter (backed by SQLite FTS5 cache) */
    char thread_search[128];
    char thread_search_cached_query[128];
    uint64_t thread_search_cached_rev;
    char (*thread_search_hits)[MCODE_ID_MAX];
    int thread_search_hit_count;
    int thread_search_hit_cap;

    /* Cached SQLite usage activity totals */
    mcode_usage_totals usage_totals_cache;
    uint64_t usage_totals_rev;
    int64_t usage_totals_day;
    double usage_totals_mono;
    bool usage_totals_valid;

    /* Thread navigation history (top bar Back / Forward) */
    char nav_history[MCODE_NAV_HISTORY_MAX][MCODE_ID_MAX];
    int nav_count;
    int nav_index;

    /* Active chat transcript scroll tracking (prevents GC/switch resets) */
    char last_chat_scroll_thread_id[MCODE_ID_MAX];
    uint64_t last_chat_scroll_frame;
    float last_chat_view_w;

    /* Integrated titlebar double-click tracking */
    double titlebar_last_click_at;

    /* Add / Create / Clone Project dialog state */
    bool project_dialog_open;
    bool project_dialog_want_focus;
    int project_dialog_mode;
    char new_proj_name[MCODE_NAME_MAX];
    char new_proj_parent[MCODE_PATH_MAX];
    bool new_proj_init_git;
    char clone_url[512];
    char clone_folder[MCODE_NAME_MAX];
    bool clone_folder_edited;
    char project_dialog_err[256];

    /* Async git clone state */
    mcode_proc *clone_proc;
    mcode_mutex clone_mu;
    char clone_dest[MCODE_PATH_MAX];
    char clone_status[256];
    char clone_last_error[256];
    bool clone_finished;
    bool clone_killed;
    int clone_exit_code;

    /* Discovered local Git repositories */
    mcode_discovered_repo discovered_repos[MCODE_MAX_DISCOVERED_REPOS];
    int discovered_repo_count;
    char discovered_filter[96];

    /* GitHub tab (token-authenticated REST API + repository list) state */
    mcode_github_state github_state;
    mcode_github_fetch *github_fetch;
    char github_token_applied[APP_GITHUB_TOKEN_MAX];
    char github_username[96];
    char github_err[256];
    char github_filter[96];
    char github_cloning_repo[192];
    mcode_github_repo *github_repos;
    int github_repo_count;
    int github_repo_cap;

    /* Rename Project dialog state */
    bool rename_project_open;
    char rename_project_id[MCODE_ID_MAX];
    char rename_project_buf[MCODE_NAME_MAX];

    /* Rename Thread dialog state */
    bool rename_thread_open;
    bool rename_thread_want_focus;
    char rename_thread_id[MCODE_ID_MAX];
    char rename_thread_buf[MCODE_NAME_MAX];

    /* New Thread (Custom Options) dialog state */
    bool new_thread_open;
    int new_thread_project_idx;
    int new_thread_agent;
    char new_thread_title[MCODE_NAME_MAX];
    char new_thread_model[APP_MODEL_NAME_MAX];
    bool new_thread_custom_model;
    mcode_permission_mode new_thread_perm_mode;
    bool new_thread_use_worktree;
    char new_thread_worktree_branch[MCODE_BRANCH_MAX];

    bool provider_test_open;
    bool provider_test_focus_task;
    bool provider_test_showed_error;
    char provider_test_project_id[MCODE_ID_MAX];
    char provider_test_task[MCODE_COMPOSER_MAX];
    char provider_test_error[256];
    mcode_provider_test_run provider_test_runs[MCODE_MAX_PROVIDER_TEST_RUNS];
    int provider_test_count;
    int provider_test_next_id;
    cui_id provider_test_last_focus;
    mcode_provider_test_setup *provider_test_setup;

    /* Git Tools modal (Branches, Stashes, History, Worktrees) */
    bool git_tools_open;
    int git_tools_tab;
    char git_tools_workdir[MCODE_PATH_MAX];
    mcode_remote_ws_ref git_tools_remote;
    bool git_tools_loading;
    char git_tools_req[32];
    mcode_git_branch git_branches[MCODE_MAX_GIT_BRANCHES];
    int git_branch_count;
    char new_branch_name[MCODE_BRANCH_MAX];
    mcode_git_stash_entry git_stashes[MCODE_MAX_GIT_STASHES];
    int git_stash_count;
    char new_stash_msg[160];
    bool new_stash_untracked;
    mcode_git_commit git_commits[MCODE_MAX_GIT_COMMITS];
    int git_commit_count;
    mcode_git_worktree git_worktrees[MCODE_MAX_GIT_WORKTREES];
    int git_worktree_count;
    char git_tools_err[256];

    /* File Explorer CRUD modal */
    bool fs_modal_open;
    bool fs_modal_want_focus;
    mcode_fs_modal_kind fs_modal_kind;
    char fs_modal_workdir[MCODE_PATH_MAX];
    mcode_remote_ws_ref fs_modal_remote;
    bool fs_modal_busy;
    char fs_modal_req[32];
    char fs_modal_target[512];
    char fs_modal_input[512];
    char fs_modal_err[256];

    /* Quick Open (Cmd+P) & Project Text Search & cached project file index */
    char (*cached_project_files)[512];
    int cached_project_file_count;
    char cached_project_files_root[MCODE_PATH_MAX];
    mcode_remote_ws_ref cached_project_files_remote;
    bool cached_project_files_loading;
    char cached_project_files_req[32];

    bool quick_open_open;
    bool quick_open_pop_synced;
    bool quick_open_want_focus;
    bool quick_open_scroll_pending;
    char quick_open_query[160];
    int quick_open_selected;
    int quick_open_prev_mcount;

    bool project_search_open;
    bool project_search_active;
    bool emulator_open;
    bool emulator_active;
    bool emulator_auto_opened;
    char android_project_checked_path[MCODE_PATH_MAX];
    char android_tab_synced_path[MCODE_PATH_MAX];
    int android_project_kind; /* mcode_android_project_kind */
    char android_release_aab_path[MCODE_PATH_MAX];
    mcode_android_ui *android_ui;
    bool ios_open;
    bool ios_active;
    bool ios_auto_opened;
    char ios_project_checked_path[MCODE_PATH_MAX];
    char ios_tab_synced_path[MCODE_PATH_MAX];
    int ios_project_kind; /* mcode_ios_project_kind */
    mcode_ios_ui *ios_ui;
    bool project_search_want_focus;
    bool project_search_show_replace;
    bool project_search_show_filters;
    bool project_search_scroll_pending;
    int project_search_selected;
    cui_id project_search_restore_focus;
    char project_search_root[MCODE_PATH_MAX];
    mcode_remote_ws_ref project_search_remote;
    bool project_search_loading;
    char project_search_req[32];
    char project_search_query[160];
    char project_search_replace[160];
    char project_search_include[160];
    char project_search_exclude[160];
    char project_search_last_query[160];
    bool project_search_last_case;
    bool project_search_last_regex;
    char project_search_err[192];
    char project_search_status[160];
    bool project_search_case;
    bool project_search_regex;
    bool project_search_confirm_replace;
    mcode_search_hit project_search_hits[MCODE_MAX_SEARCH_HITS];
    int project_search_hit_count;

    /* Find in Chat & composer autocomplete */
    bool chat_find_open;
    bool chat_find_want_focus;
    bool chat_find_scroll_pending;
    int chat_find_scroll_turn;
    char chat_find_query[128];
    int chat_find_match_idx;
    int chat_autocomplete_idx;
    int chat_autocomplete_scroll;
    bool chat_autocomplete_open;
    char chat_autocomplete_dismissed[128];
    char chat_autocomplete_last_query[128];
    bool composer_cursor_to_end;
    char last_composer_thread_id[MCODE_ID_MAX];

    /* Commit / PR dialog state */
    bool git_dialog_open;
    bool git_dialog_is_pr;
    char commit_msg[512];
    char pr_title[160];
    char pr_body[2048];
    bool remote_commit_active;
    bool remote_commit_from_dialog;
    bool remote_commit_dialog_push;
    bool remote_commit_waiting_status;
    mcode_remote_ws_ref remote_commit_ws;
    char remote_commit_req[32];

    /* Discard / Drop confirmation dialog state */
    bool discard_dialog_open;
    mcode_discard_kind discard_dialog_kind;
    char discard_dialog_workdir[MCODE_PATH_MAX];
    mcode_remote_ws_ref discard_dialog_remote;
    char discard_dialog_target[512];
    bool discard_dialog_untracked;
    int discard_dialog_tracked_count;
    int discard_dialog_untracked_count;
    int discard_dialog_staged_count;

    /* Unsaved editor changes confirmation dialog state */
    bool unsaved_dialog_open;
    mcode_unsaved_action unsaved_action;
    int unsaved_tab_id;
    mcode_unsaved_action pending_unsaved_action;
    int pending_unsaved_tab_id;

    /* Right sidebar (Source Control + Project Files Tree) & Center Multi-Tab Inspector */
    mcode_file_tree file_tree;
    mcode_file_drag file_drag;
    char git_workdir[MCODE_PATH_MAX];
    mcode_remote_ws_ref git_remote;
    bool git_remote_loading;
    bool git_remote_loaded;
    char git_remote_status_req[32];
    double last_remote_ws_poll_at;
    bool remote_git_op_active;
    mcode_git_op_kind remote_git_op_kind;
    mcode_remote_ws_ref remote_git_op_ws;
    char remote_git_op_req[32];
    bool remote_git_op_was_commit_followup;
    bool remote_git_op_from_refresh;
    bool remote_pr_busy;
    char remote_pr_req[32];
    mcode_diff_file *git_files;
    int git_file_count;
    int git_total_added;
    int git_total_removed;
    int git_selected_idx;
    mcode_git_sync_status git_sync;
    mcode_git_op *git_op;
    bool git_op_was_commit_followup;
    bool git_op_from_refresh;
    bool git_op_commit_from_dialog;
    mcode_post_commit_action git_op_commit_followup;
    char git_op_commit_project_id[MCODE_ID_MAX];
    bool staged_expanded;
    uint64_t last_focus_generation;
    double last_focus_refresh_at;
    struct app_fs_watch *fs_watch;
    char fs_watch_root[MCODE_PATH_MAX];
    mcode_mutex fs_watch_mu;
    uint64_t fs_watch_dirty_seq;
    uint64_t fs_watch_handled_seq;
    double fs_watch_last_event_mono;
    double last_fs_refresh_at;
    void *fs_watch_native_win;
    const char *fs_watch_backend;
    bool fs_watch_can_wake;
    char sidebar_commit_msg[512];
    bool sidebar_commit_want_focus;
    mcode_commit_msg_run *commit_gen_run;
    mcode_pr_desc_run *pr_gen_run;
    char pr_gen_workdir[MCODE_PATH_MAX];
    mcode_one_shot_pool *one_shot_pool;
    mcode_commit_gen_target commit_gen_target;
    char commit_gen_workdir[MCODE_PATH_MAX];
    mcode_commit_gen_target commit_gen_focus_target;
    bool commit_gen_remote_pending;
    char commit_gen_remote_req[32];

    mcode_inspector_tab tabs[MCODE_MAX_INSPECTOR_TABS];
    int tab_count;
    int active_tab; /* -1 = Chat, 0..tab_count-1 = inspector tab */
    int tab_next_id;

    /* Per-workspace (project / worktree) preserved state across switches */
    int active_ws_id;
    char active_ws_project_id[MCODE_ID_MAX];
    char active_ws_workdir[MCODE_PATH_MAX];
    char active_ws_remote_worker_id[MCODE_ID_MAX];
    char active_ws_remote_project_id[MCODE_ID_MAX];
    char active_ws_thread_id[MCODE_ID_MAX];
    char pending_git_selected_path[512];
    bool pending_git_selected_staged;
    bool has_pending_git_selected;
    mcode_workspace_state *saved_workspaces;
    int saved_workspace_count;
    int saved_workspace_cap;
    int ws_next_id;
    uint64_t ws_active_seq;

    /* Compact mouse-positioned context menu for file browser, changes list & chat files */
    bool file_ctx_open;
    bool file_ctx_opened_this_frame;
    bool file_ctx_swallow_left;
    bool file_ctx_avoid_toast;
    mcode_file_ctx_kind file_ctx_kind;
    float file_ctx_x;
    float file_ctx_y;
    int file_ctx_index;
    int file_ctx_line;
    bool file_ctx_is_dir;
    bool file_ctx_is_image;
    bool file_ctx_is_expanded;
    bool file_ctx_is_staged;
    bool file_ctx_is_deleted;
    bool file_ctx_is_untracked;
    bool file_ctx_is_conflicted;
    char file_ctx_workdir[MCODE_PATH_MAX];
    mcode_remote_ws_ref file_ctx_remote;
    char file_ctx_rel_path[512];
    char file_ctx_full_path[MCODE_PATH_MAX];
    char file_ctx_remote_path[MCODE_PATH_MAX];
    char file_ctx_label[160];

    /* Project Quick Actions & Per-Project Agent Config dialog */
    bool actions_dialog_open;
    char actions_project_id[MCODE_ID_MAX];
    char qa_new_name[64];
    char qa_new_cmd[MCODE_CMD_MAX];

    /* Prompt Snippets management dialog & composer popover filter */
    bool snippets_dialog_open;
    bool snippets_want_focus;
    int snippets_scope; /* 0 = Global, 1 = Current Project */
    char snippets_edit_id[MCODE_ID_MAX];
    char snippets_name[MCODE_SNIPPET_NAME_MAX];
    char snippets_body[MCODE_SNIPPET_BODY_MAX];
    char snippets_pop_filter[96];

    /* Multi-tab integrated terminal (Better-C-UI cui::vterm) */
    mcode_term_tab terms[MCODE_MAX_TERM_TABS];
    int term_count;
    int active_term;
    int term_next_num;
    uint64_t term_active_seq;
    bool composer_want_focus;
    bool term_want_focus;
    bool term_search_open;
    bool term_search_want_focus;
    cui_id term_widget_id;
    cui_id term_find_id;
    char term_search_buf[128];
    char term_search_applied[128];

    /* Remote relay client & Add Remote Project / Auth modals */
    mcode_remote_client *remote;
    bool remote_proj_modal_open;
    bool remote_proj_want_focus;
    int remote_proj_mode; /* 0 = New Project, 1 = Open Folder, 2 = Clone URL, 3 = GitHub */
    bool remote_proj_init_git;
    char remote_proj_worker_id[MCODE_ID_MAX];
    char remote_proj_worker_name[96];
    char remote_proj_parent[MCODE_PATH_MAX];
    char remote_proj_new_name[MCODE_NAME_MAX];
    char remote_proj_path[MCODE_PATH_MAX];
    char remote_proj_name[MCODE_NAME_MAX];
    char remote_clone_url[384];
    char remote_clone_folder[MCODE_NAME_MAX];
    bool remote_clone_folder_edited;
    char remote_github_filter[128];
    char remote_proj_err[256];
    char remote_auth_code[512];
    bool remote_claude_modal_open;
    bool remote_claude_focus;
    char remote_claude_worker_id[MCODE_ID_MAX];
    char remote_claude_worker_name[96];
    char remote_claude_token[512];
} mcode_app;

void mcode_app_init(mcode_app *app, app_chrome *chrome);
void mcode_app_shutdown(mcode_app *app);
void mcode_app_frame(mcode_app *app, cui_ctx *ui);

/* Dynamic Command Palette provider */
void mcode_app_palette_provider(app_palette_builder *builder, void *user);

/* Top-level menu / shortcut actions */
void mcode_app_action_add_project(cui_ctx *ui, void *user);
void mcode_app_action_create_project(cui_ctx *ui, void *user);
void mcode_app_action_new_thread(cui_ctx *ui, void *user);
void mcode_app_action_toggle_sidebar(cui_ctx *ui, void *user);
void mcode_app_action_toggle_diff(cui_ctx *ui, void *user);
void mcode_app_action_toggle_android(cui_ctx *ui, void *user);
void mcode_app_action_toggle_ios(cui_ctx *ui, void *user);
void mcode_app_action_toggle_terminal(cui_ctx *ui, void *user);
void mcode_app_action_commit(cui_ctx *ui, void *user);
void mcode_app_action_create_pr(cui_ctx *ui, void *user);
void mcode_app_action_refresh_diff(cui_ctx *ui, void *user);
void mcode_app_action_project_actions(cui_ctx *ui, void *user);
void mcode_app_action_prompt_snippets(cui_ctx *ui, void *user);
void mcode_app_action_open_folder(cui_ctx *ui, void *user);
void mcode_app_action_open_in_editor(cui_ctx *ui, void *user);
void mcode_app_action_quick_open(cui_ctx *ui, void *user);
void mcode_app_action_project_search(cui_ctx *ui, void *user);
void mcode_app_action_git_tools(cui_ctx *ui, void *user);
void mcode_app_action_find_in_chat(cui_ctx *ui, void *user);
void mcode_app_action_fork_thread(cui_ctx *ui, void *user);
void mcode_app_action_export_markdown(cui_ctx *ui, void *user);
void mcode_app_action_close_tab(cui_ctx *ui, void *user);
void mcode_app_action_next_attention(cui_ctx *ui, void *user);

#endif
