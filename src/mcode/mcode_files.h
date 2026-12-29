#ifndef MCODE_FILES_H
#define MCODE_FILES_H

#include "mcode_types.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char name[256];
    char rel_path[512];
    int parent_idx;
    int first_child;
    int next_sibling;
    int depth;
    bool is_dir;
    bool expanded;
    bool children_loaded;
    bool git_ignored;
    bool has_changed_descendant;
    bool selected;
    char git_status; /* 0, 'M', 'A', 'D', 'R', 'U' */
} mcode_fs_node;

typedef struct {
    char name[256];
    bool is_dir;
} mcode_dir_entry;

typedef struct {
    char rel_path[512];
    mcode_dir_entry *entries;
    int entry_count;
} mcode_dir_listing;

typedef struct {
    char root_path[MCODE_PATH_MAX];
    char remote_worker_id[MCODE_ID_MAX];
    bool is_remote;
    bool is_git_repo;

    mcode_fs_node *nodes;
    int count;
    int cap;
    int first_root;

    /* Git-ignored relative paths (trailing '/' stripped) from `git status --ignored=matching`. */
    char (*ignored_paths)[512];
    int ignored_count;
    int ignored_cap;

    /* Cached latest git diff files snapshot for re-applying status when lazy-expanding folders. */
    mcode_diff_file *git_files;
    int git_file_count;

    /* Relative path of the anchor item for Shift+click range selection. */
    char anchor_path[512];
} mcode_file_tree;

void mcode_file_tree_init(mcode_file_tree *tree);
void mcode_file_tree_free(mcode_file_tree *tree);
void mcode_file_tree_clear(mcode_file_tree *tree);

/* Load or refresh the tree rooted at `root_path`. Preserves expanded directories
 * when refreshing the same root_path. */
void mcode_file_tree_refresh(mcode_file_tree *tree, const char *root_path, bool is_git_repo,
                             const mcode_diff_file *git_files, int git_file_count);

/* Refresh a remote file tree from server-supplied directory listings and ignored/git metadata.
 * Preserves selection and anchor when refreshing the same remote root. */
void mcode_file_tree_refresh_remote(mcode_file_tree *tree, const char *root_path,
                                    const char *worker_id, bool is_git_repo,
                                    const mcode_diff_file *git_files, int git_file_count,
                                    const char (*ignored_paths)[512], int ignored_count,
                                    const mcode_dir_listing *dirs, int dir_count);

/* Populate children of a lazy-expanded directory in a remote file tree. */
bool mcode_file_tree_apply_dir(mcode_file_tree *tree, const char *rel_dir,
                               const mcode_dir_entry *entries, int entry_count);

/* Find a node index by relative path, or -1 if not present. */
int mcode_file_tree_find_node(const mcode_file_tree *tree, const char *rel_path);

/* List sorted direct children of `<root_path>/<rel_dir>` (or `<root_path>` when rel_dir is empty).
 * Skips `.`, `..`, and `.git`, and rejects unsafe/escaping paths. Caller frees *out_entries. */
int mcode_fs_list_dir(const char *root_path, const char *rel_dir,
                      mcode_dir_entry **out_entries);

/* List git-ignored relative paths (trailing '/' stripped). Caller frees *out_paths. */
int mcode_fs_list_ignored(const char *root_path, bool is_git_repo,
                          char (**out_paths)[512]);

/* Toggle expand/collapse on a directory node (lazy-loads children on first expand). */
bool mcode_file_tree_toggle(mcode_file_tree *tree, int node_idx);

/* Collapse all expanded directories in the tree. */
void mcode_file_tree_collapse_all(mcode_file_tree *tree);

/* Collect visible node indices in display order (returns count written, up to cap). */
int mcode_file_tree_collect_visible(const mcode_file_tree *tree, int *out, int cap);

/* Multi-select helpers (operate on visible nodes in display order). */
int mcode_file_tree_selected_count(const mcode_file_tree *tree);
void mcode_file_tree_clear_selection(mcode_file_tree *tree);
void mcode_file_tree_select_only(mcode_file_tree *tree, int node_idx);
void mcode_file_tree_toggle_select(mcode_file_tree *tree, int node_idx);
void mcode_file_tree_select_range(mcode_file_tree *tree, int node_idx, bool additive);
void mcode_file_tree_select_all_visible(mcode_file_tree *tree);

/* Validate that `rel` is a safe relative path inside a workspace (rejects absolute, drive, `.`, `..`). */
bool mcode_rel_path_is_safe(const char *rel);

/* Recursively create `path` and any missing parent directories. */
bool mcode_mkdir_p(const char *path);

/* Stat a regular project file (size + mtime). Returns false if missing or not a regular file. */
bool mcode_file_stat(const char *root_path, const char *rel_path,
                     int64_t *out_size, int64_t *out_mtime_sec, int64_t *out_mtime_nsec);

enum {
    MCODE_FS_DEFAULT_MAX_BYTES = 4 * 1024 * 1024,  /* 4 MB opened editable by default */
    MCODE_FS_FULL_MAX_BYTES    = 64 * 1024 * 1024, /* 64 MB max on explicit "Load Full File" */
};

/* Read a project file for viewing/editing (capped at max_bytes; 0 = MCODE_FS_DEFAULT_MAX_BYTES).
 * Caller owns *out_buf (freed with free()). *out_cap receives allocated buffer size (>= len + 1). */
bool mcode_file_read_preview_ex(const char *root_path, const char *rel_path,
                                size_t max_bytes,
                                char **out_buf, size_t *out_cap,
                                bool *out_is_binary, bool *out_truncated,
                                int64_t *out_file_size);
bool mcode_file_read_preview(const char *root_path, const char *rel_path,
                             char **out_buf, size_t *out_cap,
                             bool *out_is_binary, bool *out_truncated,
                             int64_t *out_file_size);

/* Atomically write UTF-8 text back to `<root_path>/<rel_path>`. */
bool mcode_file_write(const char *root_path, const char *rel_path,
                      const char *data, size_t len,
                      char *err, size_t err_cap);

/* File Explorer CRUD helpers (paths are relative to `root_path`). */
bool mcode_file_create(const char *root_path, const char *rel_path,
                       char *err, size_t err_cap);
bool mcode_dir_create(const char *root_path, const char *rel_path,
                      char *err, size_t err_cap);
bool mcode_file_rename(const char *root_path, const char *old_rel,
                       const char *new_rel, char *err, size_t err_cap);
bool mcode_file_is_symlink(const char *path);
bool mcode_file_delete(const char *root_path, const char *rel_path,
                       char *err, size_t err_cap);

/* List project files (relative paths) for Quick Open & @-mention autocomplete.
 * Caller frees *out_paths with free(). Returns number of files listed. */
int mcode_project_list_files(const char *root_path, bool is_git_repo,
                             char (**out_paths)[512], int max_files);

typedef struct {
    char rel_path[512];
    int line;
    int col;
    char snippet[256];
} mcode_search_hit;

typedef struct {
    bool case_sensitive;
    bool use_regex;
    const char *include_glob; /* Optional comma-separated include globs (leading '!' excludes) */
    const char *exclude_glob; /* Optional comma-separated exclude globs */
} mcode_search_opts;

typedef struct {
    int files_changed;
    int replacements;
    int files_skipped;
} mcode_replace_result;

/* Match a relative path against a single glob pattern (*, **, ?), or comma-separated include/exclude lists. */
bool mcode_glob_match(const char *pattern, const char *rel_path);
bool mcode_path_matches_globs(const char *rel_path, const char *include_glob, const char *exclude_glob);

/* Search text across project files (uses rg -> git grep -> C fallback).
 * Returns hit count (>= 0), or -1 on invalid regex (writing message to `err`). */
int mcode_project_search_text_ex(const char *root_path, bool is_git_repo,
                                 const char *query, const mcode_search_opts *opts,
                                 mcode_search_hit *out, int max_hits,
                                 char *err, size_t err_cap);
int mcode_project_search_text(const char *root_path, bool is_git_repo,
                              const char *query, bool case_sensitive,
                              mcode_search_hit *out, int max_hits);

/* Search and replace across matching project files (atomic writes, skips binaries and files > 4 MB).
 * In regex mode, supports $$, $0 / $&, and $1..$9 capture group substitutions. */
bool mcode_project_replace_text(const char *root_path, bool is_git_repo,
                                const char *query, const char *replacement,
                                const mcode_search_opts *opts,
                                mcode_replace_result *out_res,
                                char *err, size_t err_cap);

/* Shared image path URI parser (handles file://, %XX, cross-OS /C:/), magic check, and cache pruning. */
bool mcode_image_parse_path_candidate(const char *raw_link, char *out_path, size_t out_cap);
const char *mcode_image_ext_from_magic(const uint8_t *buf, size_t len, const char *path_opt);
bool mcode_image_bytes_have_magic(const uint8_t *buf, size_t len, const char *path_opt);
int mcode_images_prune_dir(const char *dir, size_t max_bytes, int64_t max_age_sec);

#endif
