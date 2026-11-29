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
    char git_status; /* 0, 'M', 'A', 'D', 'R', 'U' */
} mcode_fs_node;

typedef struct {
    char root_path[MCODE_PATH_MAX];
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
} mcode_file_tree;

void mcode_file_tree_init(mcode_file_tree *tree);
void mcode_file_tree_free(mcode_file_tree *tree);
void mcode_file_tree_clear(mcode_file_tree *tree);

/* Load or refresh the tree rooted at `root_path`. Preserves expanded directories
 * when refreshing the same root_path. */
void mcode_file_tree_refresh(mcode_file_tree *tree, const char *root_path, bool is_git_repo,
                             const mcode_diff_file *git_files, int git_file_count);

/* Toggle expand/collapse on a directory node (lazy-loads children on first expand). */
bool mcode_file_tree_toggle(mcode_file_tree *tree, int node_idx);

/* Collapse all expanded directories in the tree. */
void mcode_file_tree_collapse_all(mcode_file_tree *tree);

/* Validate that `rel` is a safe relative path inside a workspace (rejects absolute, drive, `.`, `..`). */
bool mcode_rel_path_is_safe(const char *rel);

/* Recursively create `path` and any missing parent directories. */
bool mcode_mkdir_p(const char *path);

/* Stat a regular project file (size + mtime). Returns false if missing or not a regular file. */
bool mcode_file_stat(const char *root_path, const char *rel_path,
                     int64_t *out_size, int64_t *out_mtime_sec, int64_t *out_mtime_nsec);

/* Read a project file for preview/viewing (capped at max_bytes, default 512KB).
 * Caller owns *out_buf (freed with free()). *out_cap receives allocated buffer size (>= len + 1). */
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

/* Search text across project files (uses rg -> git grep -> C fallback). */
int mcode_project_search_text(const char *root_path, bool is_git_repo,
                              const char *query, bool case_sensitive,
                              mcode_search_hit *out, int max_hits);

#endif
