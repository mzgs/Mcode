#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

#include "mcode_files.h"
#include "mcode_proc.h"

#include <cui/cui.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <direct.h>
#include <windows.h>
#include <sys/stat.h>
#include <wchar.h>

static bool win32_u8_to_w(const char *s, wchar_t *wout, size_t wcap) {
    if (!s || !s[0] || !wout || wcap == 0) return false;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, wout, (int)wcap);
    if (n <= 0 || (size_t)n > wcap) return false;
    for (int i = 0; i < n; ++i) if (wout[i] == L'/') wout[i] = L'\\';
    return true;
}

static bool win32_w_to_u8(const wchar_t *ws, char *out, size_t cap) {
    if (!ws || !out || cap == 0) return false;
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, out, (int)cap, NULL, NULL);
    return n > 0 && (size_t)n <= cap;
}

static FILE *win32_fopen_u8(const char *path, const wchar_t *mode) {
    wchar_t wpath[MCODE_PATH_MAX + 560];
    if (!win32_u8_to_w(path, wpath, sizeof wpath / sizeof wpath[0])) {
        errno = EINVAL;
        return NULL;
    }
    return _wfopen(wpath, mode);
}
#endif

enum {
    MCODE_FS_MAX_DIR_ENTRIES = 2048,
    MCODE_FS_MAX_NODES = 32768,
};

static bool fs_resolve_safe(const char *root_path, const char *rel_path,
                            char *full, size_t full_cap,
                            const char *bad_msg, char *err, size_t err_cap);

void mcode_file_tree_init(mcode_file_tree *tree) {
    if (!tree) return;
    memset(tree, 0, sizeof *tree);
    tree->first_root = -1;
}

void mcode_file_tree_clear(mcode_file_tree *tree) {
    if (!tree) return;
    free(tree->nodes);
    tree->nodes = NULL;
    tree->count = 0;
    tree->cap = 0;
    tree->first_root = -1;

    free(tree->ignored_paths);
    tree->ignored_paths = NULL;
    tree->ignored_count = 0;
    tree->ignored_cap = 0;

    free(tree->git_files);
    tree->git_files = NULL;
    tree->git_file_count = 0;

    tree->root_path[0] = '\0';
    tree->remote_worker_id[0] = '\0';
    tree->is_remote = false;
    tree->is_git_repo = false;
    tree->anchor_path[0] = '\0';
}

void mcode_file_tree_free(mcode_file_tree *tree) {
    mcode_file_tree_clear(tree);
}

static int compare_icase_str(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        ++a;
        ++b;
    }
    int diff = tolower((unsigned char)*a) - tolower((unsigned char)*b);
    if (diff != 0) return diff;
    return strcmp(a, b);
}

static int compare_dir_entries(const void *va, const void *vb) {
    const mcode_dir_entry *a = (const mcode_dir_entry *)va;
    const mcode_dir_entry *b = (const mcode_dir_entry *)vb;
    if (a->is_dir != b->is_dir) return a->is_dir ? -1 : 1;
    return compare_icase_str(a->name, b->name);
}

static bool path_is_ignored(const mcode_file_tree *tree, const char *rel_path) {
    if (!tree || !rel_path || !rel_path[0]) return false;
    size_t rlen = strlen(rel_path);
    for (int i = 0; i < tree->ignored_count; ++i) {
        const char *ig = tree->ignored_paths[i];
        size_t ilen = strlen(ig);
        if (ilen == rlen && strcmp(rel_path, ig) == 0) return true;
        if (rlen > ilen && rel_path[ilen] == '/' && memcmp(rel_path, ig, ilen) == 0) {
            return true;
        }
    }
    return false;
}

static char status_char_from_diff(const mcode_diff_file *f) {
    if (!f) return 0;
    if (f->untracked || f->status[0] == '?') return 'U';
    return f->status[0];
}

static void apply_git_status_to_nodes(mcode_file_tree *tree) {
    if (!tree || tree->count <= 0) return;

    for (int i = 0; i < tree->count; ++i) {
        tree->nodes[i].git_status = 0;
        tree->nodes[i].has_changed_descendant = false;
    }

    if (!tree->git_files || tree->git_file_count <= 0) return;

    for (int i = 0; i < tree->count; ++i) {
        mcode_fs_node *n = &tree->nodes[i];
        size_t nlen = strlen(n->rel_path);
        if (n->is_dir) {
            for (int j = 0; j < tree->git_file_count; ++j) {
                const char *gp = tree->git_files[j].path;
                if (strncmp(gp, n->rel_path, nlen) == 0 && gp[nlen] == '/') {
                    n->has_changed_descendant = true;
                    break;
                }
            }
        } else {
            for (int j = 0; j < tree->git_file_count; ++j) {
                if (strcmp(tree->git_files[j].path, n->rel_path) == 0) {
                    n->git_status = status_char_from_diff(&tree->git_files[j]);
                    break;
                }
            }
        }
    }
}

int mcode_fs_list_ignored(const char *root_path, bool is_git_repo,
                          char (**out_paths)[512]) {
    if (out_paths) *out_paths = NULL;
    if (!is_git_repo || !root_path || !root_path[0] || !out_paths) return 0;

    const char *argv[] = {
        "git", "-c", "core.quotepath=false", "status", "--ignored=matching", "--porcelain=v1", NULL
    };
    int rc = -1;
    char *out = NULL;
    if (!mcode_proc_run_capture(argv, root_path, false, &rc, &out, NULL) || rc != 0 || !out) {
        free(out);
        return 0;
    }

    char (*paths)[512] = NULL;
    int count = 0;
    int cap = 0;

    char *p = out;
    while (*p) {
        char *eol = strchr(p, '\n');
        size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
        if (line_len >= 4 && p[0] == '!' && p[1] == '!' && p[2] == ' ') {
            const char *path = p + 3;
            size_t plen = line_len - 3;
            while (plen > 0 && (path[plen - 1] == '\r' || path[plen - 1] == '\n')) --plen;
            if (plen >= 2 && path[0] == '"' && path[plen - 1] == '"') {
                path++;
                plen -= 2;
            }
            while (plen > 0 && path[plen - 1] == '/') --plen;
            if (plen > 0 && plen < 512) {
                if (count >= cap) {
                    int ncap = cap ? cap * 2 : 32;
                    if (ncap > 4096) break;
                    char (*grown)[512] = realloc(paths, (size_t)ncap * sizeof *grown);
                    if (!grown) break;
                    paths = grown;
                    cap = ncap;
                }
                memcpy(paths[count], path, plen);
                paths[count][plen] = '\0';
                count++;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    free(out);
    *out_paths = paths;
    return count;
}

static void load_git_ignored(mcode_file_tree *tree) {
    free(tree->ignored_paths);
    tree->ignored_paths = NULL;
    tree->ignored_count = 0;
    tree->ignored_cap = 0;

    if (!tree->is_git_repo || !tree->root_path[0]) return;
    tree->ignored_count = mcode_fs_list_ignored(tree->root_path, tree->is_git_repo,
                                                &tree->ignored_paths);
    tree->ignored_cap = tree->ignored_count;
}

static int append_node(mcode_file_tree *tree, int parent_idx, int depth,
                       const char *name, const char *rel_path,
                       bool is_dir, bool git_ignored) {
    if (!tree || tree->count >= MCODE_FS_MAX_NODES) return -1;
    if (tree->count >= tree->cap) {
        int ncap = tree->cap ? tree->cap * 2 : 64;
        if (ncap > MCODE_FS_MAX_NODES) ncap = MCODE_FS_MAX_NODES;
        mcode_fs_node *grown = realloc(tree->nodes, (size_t)ncap * sizeof *grown);
        if (!grown) return -1;
        tree->nodes = grown;
        tree->cap = ncap;
    }

    int idx = tree->count++;
    mcode_fs_node *n = &tree->nodes[idx];
    memset(n, 0, sizeof *n);
    snprintf(n->name, sizeof n->name, "%s", name);
    snprintf(n->rel_path, sizeof n->rel_path, "%s", rel_path);
    n->parent_idx = parent_idx;
    n->first_child = -1;
    n->next_sibling = -1;
    n->depth = depth;
    n->is_dir = is_dir;
    n->git_ignored = git_ignored;
    return idx;
}

int mcode_fs_list_dir(const char *root_path, const char *rel_dir,
                      mcode_dir_entry **out_entries) {
    if (out_entries) *out_entries = NULL;
    if (!root_path || !root_path[0] || !out_entries) return -1;

    char dir_path[MCODE_PATH_MAX + 512];
    if (rel_dir && rel_dir[0]) {
        if (!fs_resolve_safe(root_path, rel_dir, dir_path, sizeof dir_path,
                             "Invalid directory path.", NULL, 0)) {
            return -1;
        }
    } else {
        snprintf(dir_path, sizeof dir_path, "%s", root_path);
    }

    int ent_cap = 64;
    int ent_count = 0;
    mcode_dir_entry *entries = malloc((size_t)ent_cap * sizeof *entries);
    if (!entries) return -1;

#ifndef _WIN32
    DIR *d = opendir(dir_path);
    if (!d) {
        free(entries);
        return -1;
    }
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            if (strcmp(de->d_name, ".git") == 0) continue;
            if (ent_count >= MCODE_FS_MAX_DIR_ENTRIES) break;

            bool is_dir = false;
#ifdef DT_DIR
            if (de->d_type == DT_DIR) {
                is_dir = true;
            } else if (de->d_type == DT_UNKNOWN) {
                char full[MCODE_PATH_MAX + 768];
                snprintf(full, sizeof full, "%s/%s", dir_path, de->d_name);
                struct stat st;
                if (lstat(full, &st) == 0 && S_ISDIR(st.st_mode)) is_dir = true;
            }
#else
            char full[MCODE_PATH_MAX + 768];
            snprintf(full, sizeof full, "%s/%s", dir_path, de->d_name);
            struct stat st;
            if (lstat(full, &st) == 0 && S_ISDIR(st.st_mode)) is_dir = true;
#endif
            if (ent_count >= ent_cap) {
                int ncap = ent_cap * 2;
                mcode_dir_entry *grown = realloc(entries, (size_t)ncap * sizeof *grown);
                if (!grown) break;
                entries = grown;
                ent_cap = ncap;
            }
            snprintf(entries[ent_count].name, sizeof entries[ent_count].name, "%s", de->d_name);
            entries[ent_count].is_dir = is_dir;
            ent_count++;
        }
        closedir(d);
    }
#else
    char pattern[MCODE_PATH_MAX + 520];
    snprintf(pattern, sizeof pattern, "%s\\*", dir_path);
    wchar_t wpat[MCODE_PATH_MAX + 560];
    WIN32_FIND_DATAW fd;
    HANDLE h = win32_u8_to_w(pattern, wpat, sizeof wpat / sizeof wpat[0])
        ? FindFirstFileW(wpat, &fd) : INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) {
        DWORD le = GetLastError();
        if (le != ERROR_FILE_NOT_FOUND) {
            free(entries);
            return -1;
        }
    }
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char ename[256];
            if (!win32_w_to_u8(fd.cFileName, ename, sizeof ename)) continue;
            if (strcmp(ename, ".") == 0 || strcmp(ename, "..") == 0) continue;
            if (strcmp(ename, ".git") == 0) continue;
            if (ent_count >= MCODE_FS_MAX_DIR_ENTRIES) break;
            if (ent_count >= ent_cap) {
                int ncap = ent_cap * 2;
                mcode_dir_entry *grown = realloc(entries, (size_t)ncap * sizeof *grown);
                if (!grown) break;
                entries = grown;
                ent_cap = ncap;
            }
            snprintf(entries[ent_count].name, sizeof entries[ent_count].name, "%s", ename);
            entries[ent_count].is_dir =
                (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
            ent_count++;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
#endif

    if (ent_count > 1) {
        qsort(entries, (size_t)ent_count, sizeof entries[0], compare_dir_entries);
    }
    *out_entries = entries;
    return ent_count;
}

static void insert_directory_entries(mcode_file_tree *tree, int parent_idx,
                                     const mcode_dir_entry *entries, int ent_count,
                                     bool apply_status) {
    if (!tree) return;
    if (parent_idx >= 0) {
        if (parent_idx >= tree->count || !tree->nodes[parent_idx].is_dir) return;
        if (tree->nodes[parent_idx].children_loaded) return;
    }

    char parent_rel[512] = "";
    int depth = 0;
    bool parent_ignored = false;

    if (parent_idx >= 0) {
        snprintf(parent_rel, sizeof parent_rel, "%s", tree->nodes[parent_idx].rel_path);
        depth = tree->nodes[parent_idx].depth + 1;
        parent_ignored = tree->nodes[parent_idx].git_ignored;
    }

    int first_child = -1;
    int prev_child = -1;
    for (int i = 0; i < ent_count; ++i) {
        if (!entries[i].name[0]) continue;
        char rel[512];
        if (parent_rel[0]) {
            int n = snprintf(rel, sizeof rel, "%s/%s", parent_rel, entries[i].name);
            if (n <= 0 || (size_t)n >= sizeof rel) continue;
        } else {
            int n = snprintf(rel, sizeof rel, "%s", entries[i].name);
            if (n <= 0 || (size_t)n >= sizeof rel) continue;
        }
        bool ignored = parent_ignored || path_is_ignored(tree, rel);
        int idx = append_node(tree, parent_idx, depth, entries[i].name, rel,
                              entries[i].is_dir, ignored);
        if (idx < 0) break;
        if (first_child < 0) first_child = idx;
        if (prev_child >= 0) tree->nodes[prev_child].next_sibling = idx;
        prev_child = idx;
    }

    if (parent_idx >= 0) {
        tree->nodes[parent_idx].first_child = first_child;
        tree->nodes[parent_idx].children_loaded = true;
    } else {
        tree->first_root = first_child;
    }

    if (apply_status) apply_git_status_to_nodes(tree);
}

static void load_directory_children(mcode_file_tree *tree, int parent_idx, bool apply_status) {
    if (!tree || !tree->root_path[0]) return;
    if (parent_idx >= 0) {
        if (parent_idx >= tree->count || !tree->nodes[parent_idx].is_dir) return;
        if (tree->nodes[parent_idx].children_loaded) return;
    }
    const char *parent_rel = (parent_idx >= 0) ? tree->nodes[parent_idx].rel_path : "";
    mcode_dir_entry *entries = NULL;
    int ent_count = mcode_fs_list_dir(tree->root_path, parent_rel, &entries);
    if (ent_count < 0) ent_count = 0;
    insert_directory_entries(tree, parent_idx, entries, ent_count, apply_status);
    free(entries);
}

static int find_node_by_rel_path(const mcode_file_tree *tree, const char *rel_path) {
    if (!tree || !rel_path) return -1;
    for (int i = 0; i < tree->count; ++i) {
        if (strcmp(tree->nodes[i].rel_path, rel_path) == 0) return i;
    }
    return -1;
}

static int compare_path_depth(const void *va, const void *vb) {
    const char *a = *(const char *const *)va;
    const char *b = *(const char *const *)vb;
    int da = 0, db = 0;
    for (const char *p = a; *p; ++p) if (*p == '/') ++da;
    for (const char *p = b; *p; ++p) if (*p == '/') ++db;
    if (da != db) return da - db;
    return strcmp(a, b);
}

static bool node_is_visible(const mcode_file_tree *tree, int idx) {
    if (!tree || idx < 0 || idx >= tree->count) return false;
    int p = tree->nodes[idx].parent_idx;
    while (p >= 0 && p < tree->count) {
        if (!tree->nodes[p].expanded) return false;
        p = tree->nodes[p].parent_idx;
    }
    return true;
}

static void collect_visible_rec(const mcode_file_tree *tree, int first_idx, int depth,
                                int *out, int *count, int cap) {
    if (!tree || depth > 48) return;
    for (int idx = first_idx; idx >= 0 && idx < tree->count; idx = tree->nodes[idx].next_sibling) {
        if (*count < cap) out[(*count)++] = idx;
        if (tree->nodes[idx].is_dir && tree->nodes[idx].expanded &&
            tree->nodes[idx].first_child >= 0) {
            collect_visible_rec(tree, tree->nodes[idx].first_child, depth + 1, out, count, cap);
        }
    }
}

static void clear_descendant_selection(mcode_file_tree *tree, int dir_idx) {
    if (!tree || dir_idx < 0 || dir_idx >= tree->count) return;
    const char *prefix = tree->nodes[dir_idx].rel_path;
    size_t plen = strlen(prefix);
    for (int i = 0; i < tree->count; ++i) {
        if (i == dir_idx || !tree->nodes[i].selected) continue;
        if (strncmp(tree->nodes[i].rel_path, prefix, plen) == 0 &&
            tree->nodes[i].rel_path[plen] == '/') {
            tree->nodes[i].selected = false;
        }
    }
    if (tree->anchor_path[0] &&
        strncmp(tree->anchor_path, prefix, plen) == 0 &&
        tree->anchor_path[plen] == '/') {
        tree->anchor_path[0] = '\0';
    }
}

void mcode_file_tree_refresh(mcode_file_tree *tree, const char *root_path, bool is_git_repo,
                             const mcode_diff_file *git_files, int git_file_count) {
    if (!tree) return;
    if (!root_path || !root_path[0]) {
        mcode_file_tree_clear(tree);
        return;
    }

    char norm_root[MCODE_PATH_MAX];
    mcode_normalize_path(norm_root, sizeof norm_root, root_path);
    if (!norm_root[0]) {
        mcode_file_tree_clear(tree);
        return;
    }

    bool same_root = !tree->is_remote && (strcmp(tree->root_path, norm_root) == 0);
    char **saved_expanded = NULL;
    int saved_count = 0;
    char **saved_selected = NULL;
    int saved_sel_count = 0;
    char saved_anchor[512] = "";

    if (same_root && tree->count > 0) {
        snprintf(saved_anchor, sizeof saved_anchor, "%s", tree->anchor_path);
        saved_expanded = malloc((size_t)tree->count * sizeof *saved_expanded);
        saved_selected = malloc((size_t)tree->count * sizeof *saved_selected);
        for (int i = 0; i < tree->count; ++i) {
            if (saved_expanded && tree->nodes[i].is_dir && tree->nodes[i].expanded) {
                char *dup = strdup(tree->nodes[i].rel_path);
                if (dup) saved_expanded[saved_count++] = dup;
            }
            if (saved_selected && tree->nodes[i].selected) {
                char *dup = strdup(tree->nodes[i].rel_path);
                if (dup) saved_selected[saved_sel_count++] = dup;
            }
        }
        if (saved_expanded && saved_count > 1) {
            qsort(saved_expanded, (size_t)saved_count, sizeof saved_expanded[0],
                  compare_path_depth);
        }
    }

    mcode_file_tree_clear(tree);
    snprintf(tree->root_path, sizeof tree->root_path, "%s", norm_root);
    tree->is_git_repo = is_git_repo;

    if (git_files && git_file_count > 0) {
        tree->git_files = malloc((size_t)git_file_count * sizeof *tree->git_files);
        if (tree->git_files) {
            memcpy(tree->git_files, git_files, (size_t)git_file_count * sizeof *tree->git_files);
            tree->git_file_count = git_file_count;
        }
    }

    load_git_ignored(tree);
    load_directory_children(tree, -1, false);

    if (saved_expanded) {
        for (int i = 0; i < saved_count; ++i) {
            int idx = find_node_by_rel_path(tree, saved_expanded[i]);
            if (idx >= 0 && tree->nodes[idx].is_dir) {
                tree->nodes[idx].expanded = true;
                load_directory_children(tree, idx, false);
            }
            free(saved_expanded[i]);
        }
        free(saved_expanded);
    }
    if (saved_selected) {
        for (int i = 0; i < saved_sel_count; ++i) {
            int idx = find_node_by_rel_path(tree, saved_selected[i]);
            if (idx >= 0 && node_is_visible(tree, idx)) {
                tree->nodes[idx].selected = true;
            }
            free(saved_selected[i]);
        }
        free(saved_selected);
    }
    if (saved_anchor[0]) {
        int aidx = find_node_by_rel_path(tree, saved_anchor);
        if (aidx >= 0 && node_is_visible(tree, aidx)) {
            snprintf(tree->anchor_path, sizeof tree->anchor_path, "%s", saved_anchor);
        }
    }
    apply_git_status_to_nodes(tree);
}

int mcode_file_tree_find_node(const mcode_file_tree *tree, const char *rel_path) {
    return find_node_by_rel_path(tree, rel_path);
}

static int compare_dir_listing_depth(const void *va, const void *vb) {
    const mcode_dir_listing *a = *(const mcode_dir_listing *const *)va;
    const mcode_dir_listing *b = *(const mcode_dir_listing *const *)vb;
    bool ae = (!a->rel_path[0]), be = (!b->rel_path[0]);
    if (ae != be) return ae ? -1 : 1;
    int da = 0, db = 0;
    for (const char *p = a->rel_path; *p; ++p) if (*p == '/') ++da;
    for (const char *p = b->rel_path; *p; ++p) if (*p == '/') ++db;
    if (da != db) return da - db;
    return strcmp(a->rel_path, b->rel_path);
}

void mcode_file_tree_refresh_remote(mcode_file_tree *tree, const char *root_path,
                                    const char *worker_id, bool is_git_repo,
                                    const mcode_diff_file *git_files, int git_file_count,
                                    const char (*ignored_paths)[512], int ignored_count,
                                    const mcode_dir_listing *dirs, int dir_count) {
    if (!tree) return;
    if (!root_path || !root_path[0] || !worker_id || !worker_id[0]) {
        mcode_file_tree_clear(tree);
        return;
    }

    char norm_root[MCODE_PATH_MAX];
    mcode_normalize_path(norm_root, sizeof norm_root, root_path);
    if (!norm_root[0]) {
        mcode_file_tree_clear(tree);
        return;
    }

    bool same_root = tree->is_remote &&
                     strcmp(tree->remote_worker_id, worker_id) == 0 &&
                     strcmp(tree->root_path, norm_root) == 0;
    char **saved_selected = NULL;
    int saved_sel_count = 0;
    char saved_anchor[512] = "";

    if (same_root && tree->count > 0) {
        snprintf(saved_anchor, sizeof saved_anchor, "%s", tree->anchor_path);
        saved_selected = malloc((size_t)tree->count * sizeof *saved_selected);
        for (int i = 0; i < tree->count; ++i) {
            if (saved_selected && tree->nodes[i].selected) {
                char *dup = strdup(tree->nodes[i].rel_path);
                if (dup) saved_selected[saved_sel_count++] = dup;
            }
        }
    }

    mcode_file_tree_clear(tree);
    snprintf(tree->root_path, sizeof tree->root_path, "%s", norm_root);
    snprintf(tree->remote_worker_id, sizeof tree->remote_worker_id, "%s", worker_id);
    tree->is_remote = true;
    tree->is_git_repo = is_git_repo;

    if (git_files && git_file_count > 0) {
        tree->git_files = malloc((size_t)git_file_count * sizeof *tree->git_files);
        if (tree->git_files) {
            memcpy(tree->git_files, git_files, (size_t)git_file_count * sizeof *tree->git_files);
            tree->git_file_count = git_file_count;
        }
    }

    if (ignored_paths && ignored_count > 0) {
        if (ignored_count > 4096) ignored_count = 4096;
        tree->ignored_paths = malloc((size_t)ignored_count * sizeof *tree->ignored_paths);
        if (tree->ignored_paths) {
            memcpy(tree->ignored_paths, ignored_paths,
                   (size_t)ignored_count * sizeof *tree->ignored_paths);
            tree->ignored_count = ignored_count;
            tree->ignored_cap = ignored_count;
        }
    }

    if (dirs && dir_count > 0) {
        const mcode_dir_listing **order = malloc((size_t)dir_count * sizeof *order);
        if (order) {
            for (int i = 0; i < dir_count; ++i) order[i] = &dirs[i];
            if (dir_count > 1) {
                qsort(order, (size_t)dir_count, sizeof order[0], compare_dir_listing_depth);
            }
            for (int i = 0; i < dir_count; ++i) {
                const mcode_dir_listing *dl = order[i];
                if (!dl->rel_path[0]) {
                    insert_directory_entries(tree, -1, dl->entries, dl->entry_count, false);
                } else {
                    int idx = find_node_by_rel_path(tree, dl->rel_path);
                    if (idx >= 0 && tree->nodes[idx].is_dir) {
                        tree->nodes[idx].expanded = true;
                        insert_directory_entries(tree, idx, dl->entries, dl->entry_count, false);
                    }
                }
            }
            free(order);
        }
    }

    if (saved_selected) {
        for (int i = 0; i < saved_sel_count; ++i) {
            int idx = find_node_by_rel_path(tree, saved_selected[i]);
            if (idx >= 0 && node_is_visible(tree, idx)) {
                tree->nodes[idx].selected = true;
            }
            free(saved_selected[i]);
        }
        free(saved_selected);
    }
    if (saved_anchor[0]) {
        int aidx = find_node_by_rel_path(tree, saved_anchor);
        if (aidx >= 0 && node_is_visible(tree, aidx)) {
            snprintf(tree->anchor_path, sizeof tree->anchor_path, "%s", saved_anchor);
        }
    }
    apply_git_status_to_nodes(tree);
}

bool mcode_file_tree_apply_dir(mcode_file_tree *tree, const char *rel_dir,
                               const mcode_dir_entry *entries, int entry_count) {
    if (!tree) return false;
    if (!rel_dir || !rel_dir[0]) {
        if (tree->first_root >= 0) return true;
        insert_directory_entries(tree, -1, entries, entry_count, true);
        return true;
    }
    int idx = find_node_by_rel_path(tree, rel_dir);
    if (idx < 0 || !tree->nodes[idx].is_dir) return false;
    insert_directory_entries(tree, idx, entries, entry_count, true);
    return true;
}

bool mcode_file_tree_toggle(mcode_file_tree *tree, int node_idx) {
    if (!tree || node_idx < 0 || node_idx >= tree->count) return false;
    if (!tree->nodes[node_idx].is_dir) return false;
    tree->nodes[node_idx].expanded = !tree->nodes[node_idx].expanded;
    if (tree->nodes[node_idx].expanded && !tree->nodes[node_idx].children_loaded) {
        if (!tree->is_remote) {
            load_directory_children(tree, node_idx, true);
        }
    } else if (!tree->nodes[node_idx].expanded) {
        clear_descendant_selection(tree, node_idx);
    }
    return tree->nodes[node_idx].expanded;
}

void mcode_file_tree_collapse_all(mcode_file_tree *tree) {
    if (!tree) return;
    for (int i = 0; i < tree->count; ++i) {
        tree->nodes[i].expanded = false;
        if (tree->nodes[i].depth > 0) tree->nodes[i].selected = false;
    }
    if (strchr(tree->anchor_path, '/')) tree->anchor_path[0] = '\0';
}

int mcode_file_tree_collect_visible(const mcode_file_tree *tree, int *out, int cap) {
    if (!tree || !out || cap <= 0 || tree->first_root < 0 || tree->count <= 0) return 0;
    int count = 0;
    collect_visible_rec(tree, tree->first_root, 0, out, &count, cap);
    return count;
}

int mcode_file_tree_selected_count(const mcode_file_tree *tree) {
    if (!tree) return 0;
    int n = 0;
    for (int i = 0; i < tree->count; ++i) {
        if (tree->nodes[i].selected) ++n;
    }
    return n;
}

void mcode_file_tree_clear_selection(mcode_file_tree *tree) {
    if (!tree) return;
    for (int i = 0; i < tree->count; ++i) {
        tree->nodes[i].selected = false;
    }
    tree->anchor_path[0] = '\0';
}

void mcode_file_tree_select_only(mcode_file_tree *tree, int node_idx) {
    if (!tree || node_idx < 0 || node_idx >= tree->count) return;
    for (int i = 0; i < tree->count; ++i) {
        tree->nodes[i].selected = (i == node_idx);
    }
    snprintf(tree->anchor_path, sizeof tree->anchor_path, "%s", tree->nodes[node_idx].rel_path);
}

void mcode_file_tree_toggle_select(mcode_file_tree *tree, int node_idx) {
    if (!tree || node_idx < 0 || node_idx >= tree->count) return;
    tree->nodes[node_idx].selected = !tree->nodes[node_idx].selected;
    snprintf(tree->anchor_path, sizeof tree->anchor_path, "%s", tree->nodes[node_idx].rel_path);
}

void mcode_file_tree_select_range(mcode_file_tree *tree, int node_idx, bool additive) {
    if (!tree || node_idx < 0 || node_idx >= tree->count) return;
    if (tree->count <= 0) return;

    int *vis = malloc((size_t)tree->count * sizeof *vis);
    if (!vis) return;
    int vis_count = 0;
    collect_visible_rec(tree, tree->first_root, 0, vis, &vis_count, tree->count);

    int target_vis = -1;
    int anchor_vis = -1;
    for (int i = 0; i < vis_count; ++i) {
        if (vis[i] == node_idx) target_vis = i;
        if (tree->anchor_path[0] &&
            strcmp(tree->nodes[vis[i]].rel_path, tree->anchor_path) == 0) {
            anchor_vis = i;
        }
    }

    if (target_vis < 0) {
        free(vis);
        return;
    }
    if (anchor_vis < 0) {
        free(vis);
        if (additive) mcode_file_tree_toggle_select(tree, node_idx);
        else mcode_file_tree_select_only(tree, node_idx);
        return;
    }

    if (!additive) {
        for (int i = 0; i < tree->count; ++i) tree->nodes[i].selected = false;
    }
    int lo = anchor_vis < target_vis ? anchor_vis : target_vis;
    int hi = anchor_vis > target_vis ? anchor_vis : target_vis;
    for (int i = lo; i <= hi; ++i) {
        tree->nodes[vis[i]].selected = true;
    }
    free(vis);
}

void mcode_file_tree_select_all_visible(mcode_file_tree *tree) {
    if (!tree || tree->count <= 0) return;
    for (int i = 0; i < tree->count; ++i) tree->nodes[i].selected = false;
    int *vis = malloc((size_t)tree->count * sizeof *vis);
    if (!vis) return;
    int vis_count = 0;
    collect_visible_rec(tree, tree->first_root, 0, vis, &vis_count, tree->count);
    for (int i = 0; i < vis_count; ++i) {
        tree->nodes[vis[i]].selected = true;
    }
    free(vis);
}

bool mcode_rel_path_is_safe(const char *rel) {
    if (!rel || !rel[0] || rel[0] == '/' || rel[0] == '\\') return false;
    if (isalpha((unsigned char)rel[0]) && rel[1] == ':') return false;
    const char *p = rel;
    while (*p) {
        const char *seg = p;
        while (*p && *p != '/' && *p != '\\') ++p;
        size_t slen = (size_t)(p - seg);
        if (slen == 0) return false;
        if ((slen == 1 && seg[0] == '.') || (slen == 2 && seg[0] == '.' && seg[1] == '.')) {
            return false;
        }
        if (*p) {
            ++p;
            if (!*p) return false; /* Reject trailing slash (e.g. "./" or "dir/") */
        }
    }
    return true;
}

static bool fs_canonical_existing(const char *path, char *out, size_t cap) {
    if (!path || !path[0] || !out || cap == 0) return false;
#ifdef _WIN32
    wchar_t wpath[MCODE_PATH_MAX + 560];
    if (!win32_u8_to_w(path, wpath, sizeof wpath / sizeof wpath[0])) return false;
    HANDLE h = CreateFileW(wpath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    wchar_t wtmp[MCODE_PATH_MAX + 560];
    DWORD n = GetFinalPathNameByHandleW(h, wtmp, (DWORD)(sizeof wtmp / sizeof wtmp[0]), FILE_NAME_NORMALIZED);
    CloseHandle(h);
    if (n == 0 || n >= (DWORD)(sizeof wtmp / sizeof wtmp[0])) return false;
    char tmp[MCODE_PATH_MAX + 560];
    if (!win32_w_to_u8(wtmp, tmp, sizeof tmp)) return false;
    const char *src = tmp;
    if (strncmp(src, "\\\\?\\UNC\\", 8) == 0) {
        if (snprintf(out, cap, "//%s", src + 8) >= (int)cap) return false;
    } else {
        if (strncmp(src, "\\\\?\\", 4) == 0) src += 4;
        if (snprintf(out, cap, "%s", src) >= (int)cap) return false;
    }
    for (char *p = out; *p; ++p) {
        if (*p == '\\') *p = '/';
    }
    size_t len = strlen(out);
    while (len > 1 && out[len - 1] == '/' && !(len == 3 && out[1] == ':')) {
        out[--len] = '\0';
    }
    return true;
#else
    char tmp[PATH_MAX];
    if (!realpath(path, tmp)) return false;
    int n = snprintf(out, cap, "%s", tmp);
    if (n <= 0 || (size_t)n >= cap) return false;
    size_t len = (size_t)n;
    while (len > 1 && out[len - 1] == '/') out[--len] = '\0';
    return true;
#endif
}

static bool fs_path_is_within(const char *canon_root, const char *canon_target) {
    size_t rlen = strlen(canon_root);
    if (rlen == 0) return false;
#ifdef _WIN32
    if (_strnicmp(canon_target, canon_root, rlen) != 0) return false;
#else
    if (strncmp(canon_target, canon_root, rlen) != 0) return false;
#endif
    return canon_target[rlen] == '\0' || canon_target[rlen] == '/' ||
           (rlen == 1 && canon_root[0] == '/');
}

bool mcode_file_is_symlink(const char *path) {
#ifdef _WIN32
    wchar_t wpath[MCODE_PATH_MAX + 560];
    if (!win32_u8_to_w(path, wpath, sizeof wpath / sizeof wpath[0])) return false;
    DWORD attrs = GetFileAttributesW(wpath);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    struct stat st;
    return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
#endif
}

static bool fs_resolve_safe_ex(const char *root_path, const char *rel_path,
                               bool allow_leaf_symlink,
                               char *full, size_t full_cap,
                               const char *bad_msg, char *err, size_t err_cap) {
    if (!root_path || !root_path[0] || !mcode_rel_path_is_safe(rel_path)) {
        if (err && err_cap) snprintf(err, err_cap, "%s", bad_msg);
        return false;
    }
    int n = snprintf(full, full_cap, "%s/%s", root_path, rel_path);
    if (n <= 0 || (size_t)n >= full_cap) {
        if (err && err_cap) snprintf(err, err_cap, "Path is too long.");
        return false;
    }

    char canon_root[MCODE_PATH_MAX + 512];
    if (!fs_canonical_existing(root_path, canon_root, sizeof canon_root)) {
        if (err && err_cap) snprintf(err, err_cap, "%s", bad_msg);
        return false;
    }

    /* Check the nearest existing ancestor directory above the leaf to block intermediate symlinks. */
    char probe[MCODE_PATH_MAX + 512];
    snprintf(probe, sizeof probe, "%s", full);
    size_t root_prefix_len = strlen(root_path);
    while (root_prefix_len > 1 &&
           (root_path[root_prefix_len - 1] == '/' || root_path[root_prefix_len - 1] == '\\')) {
        --root_prefix_len;
    }
    for (;;) {
        char *slash = strrchr(probe, '/');
#ifdef _WIN32
        char *bslash = strrchr(probe, '\\');
        if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
        if (!slash || (size_t)(slash - probe) <= root_prefix_len) break;
        *slash = '\0';
        char canon_anc[MCODE_PATH_MAX + 512];
        if (fs_canonical_existing(probe, canon_anc, sizeof canon_anc)) {
            if (!fs_path_is_within(canon_root, canon_anc)) {
                if (err && err_cap) snprintf(err, err_cap, "Path escapes repository root.");
                return false;
            }
            break;
        }
        /* Reject dangling symlink acting as an intermediate directory. */
        if (mcode_file_is_symlink(probe)) {
            if (err && err_cap) snprintf(err, err_cap, "Path escapes repository root.");
            return false;
        }
    }

    if (!allow_leaf_symlink && mcode_file_is_symlink(full)) {
        char canon_leaf[MCODE_PATH_MAX + 512];
        if (!fs_canonical_existing(full, canon_leaf, sizeof canon_leaf) ||
            !fs_path_is_within(canon_root, canon_leaf)) {
            if (err && err_cap) snprintf(err, err_cap, "Symlink points outside repository root.");
            return false;
        }
    }
    return true;
}

static bool fs_resolve_safe(const char *root_path, const char *rel_path,
                            char *full, size_t full_cap,
                            const char *bad_msg, char *err, size_t err_cap) {
    return fs_resolve_safe_ex(root_path, rel_path, false, full, full_cap, bad_msg, err, err_cap);
}

bool mcode_file_stat(const char *root_path, const char *rel_path,
                     int64_t *out_size, int64_t *out_mtime_sec, int64_t *out_mtime_nsec) {
    if (out_size) *out_size = 0;
    if (out_mtime_sec) *out_mtime_sec = 0;
    if (out_mtime_nsec) *out_mtime_nsec = 0;

    char full[MCODE_PATH_MAX + 512];
    if (!fs_resolve_safe(root_path, rel_path, full, sizeof full, "Invalid path.", NULL, 0)) {
        return false;
    }
#ifdef _WIN32
    wchar_t wfull[MCODE_PATH_MAX + 560];
    struct _stat64 st;
    if (!win32_u8_to_w(full, wfull, sizeof wfull / sizeof wfull[0]) ||
        _wstat64(wfull, &st) != 0 || (st.st_mode & _S_IFMT) != _S_IFREG) return false;
    if (out_size) *out_size = st.st_size < 0 ? 0 : (int64_t)st.st_size;
    if (out_mtime_sec) *out_mtime_sec = (int64_t)st.st_mtime;
    if (out_mtime_nsec) *out_mtime_nsec = 0;
#else
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (out_size) *out_size = st.st_size < 0 ? 0 : (int64_t)st.st_size;
#if defined(__APPLE__)
    if (out_mtime_sec) *out_mtime_sec = (int64_t)st.st_mtimespec.tv_sec;
    if (out_mtime_nsec) *out_mtime_nsec = (int64_t)st.st_mtimespec.tv_nsec;
#else
    if (out_mtime_sec) *out_mtime_sec = (int64_t)st.st_mtim.tv_sec;
    if (out_mtime_nsec) *out_mtime_nsec = (int64_t)st.st_mtim.tv_nsec;
#endif
#endif
    return true;
}

bool mcode_file_read_preview_ex(const char *root_path, const char *rel_path,
                                size_t max_bytes,
                                char **out_buf, size_t *out_cap,
                                bool *out_is_binary, bool *out_truncated,
                                int64_t *out_file_size) {
    if (out_buf) *out_buf = NULL;
    if (out_cap) *out_cap = 0;
    if (out_is_binary) *out_is_binary = false;
    if (out_truncated) *out_truncated = false;
    if (out_file_size) *out_file_size = 0;
    if (max_bytes == 0) max_bytes = MCODE_FS_DEFAULT_MAX_BYTES;

    char full[MCODE_PATH_MAX + 512];
    if (!fs_resolve_safe(root_path, rel_path, full, sizeof full, "Invalid path.", NULL, 0)) {
        return false;
    }

    int64_t sz = 0;
#ifdef _WIN32
    wchar_t wfull[MCODE_PATH_MAX + 560];
    struct _stat64 st;
    if (!win32_u8_to_w(full, wfull, sizeof wfull / sizeof wfull[0]) ||
        _wstat64(wfull, &st) != 0 || (st.st_mode & _S_IFMT) != _S_IFREG) return false;
    sz = (int64_t)st.st_size;
#else
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    sz = (int64_t)st.st_size;
#endif
    if (sz < 0) sz = 0;

#ifdef _WIN32
    FILE *f = _wfopen(wfull, L"rb");
#else
    FILE *f = fopen(full, "rb");
#endif
    if (!f) return false;
    if (out_file_size) *out_file_size = sz;

    bool truncated = ((uint64_t)sz > (uint64_t)max_bytes);
    size_t to_read = truncated ? max_bytes : (size_t)sz;

    /* Probe the first 8 KB before allocating/reading up to max_bytes so large binaries bail fast. */
    char probe[8192];
    size_t probe_want = to_read < sizeof probe ? to_read : sizeof probe;
    size_t pn = (probe_want > 0) ? fread(probe, 1, probe_want, f) : 0;
    bool is_binary = (pn > 0 && memchr(probe, '\0', pn) != NULL);

    char *buf = NULL;
    size_t alloc_cap = 0;
    if (is_binary) {
        fclose(f);
        if (out_buf) {
            buf = strdup("");
            if (!buf) return false;
        }
        alloc_cap = 1;
    } else {
        alloc_cap = to_read + 1;
        buf = malloc(alloc_cap);
        if (!buf) {
            fclose(f);
            return false;
        }
        if (pn > 0) memcpy(buf, probe, pn);
        size_t rest = (to_read > pn) ? fread(buf + pn, 1, to_read - pn, f) : 0;
        size_t n = pn + rest;
        buf[n] = '\0';
        fclose(f);

        if (rest > 0 && memchr(buf + pn, '\0', rest) != NULL) {
            is_binary = true;
            free(buf);
            buf = NULL;
            if (out_buf) {
                buf = strdup("");
                if (!buf) return false;
            }
            alloc_cap = 1;
        }
    }

    if (out_buf) *out_buf = buf;
    else free(buf);
    if (out_cap) *out_cap = alloc_cap;
    if (out_is_binary) *out_is_binary = is_binary;
    if (out_truncated) *out_truncated = truncated;
    return true;
}

bool mcode_file_read_preview(const char *root_path, const char *rel_path,
                             char **out_buf, size_t *out_cap,
                             bool *out_is_binary, bool *out_truncated,
                             int64_t *out_file_size) {
    return mcode_file_read_preview_ex(root_path, rel_path, MCODE_FS_DEFAULT_MAX_BYTES,
                                      out_buf, out_cap, out_is_binary, out_truncated, out_file_size);
}

bool mcode_mkdir_p(const char *path) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    wchar_t wbuf[MCODE_PATH_MAX + 560];
    if (!win32_u8_to_w(path, wbuf, sizeof wbuf / sizeof wbuf[0])) return false;
    wchar_t *start = wbuf;
    if (((wbuf[0] >= L'A' && wbuf[0] <= L'Z') || (wbuf[0] >= L'a' && wbuf[0] <= L'z')) &&
        wbuf[1] == L':') {
        start = wbuf + (wbuf[2] == L'\\' ? 3 : 2);
    } else if (*start == L'\\') {
        ++start;
    }
    for (wchar_t *p = start; *p; ++p) {
        if (*p == L'\\') { *p = L'\0'; if (wbuf[0]) (void)_wmkdir(wbuf); *p = L'\\'; }
    }
    return _wmkdir(wbuf) == 0 || errno == EEXIST;
#else
    char buf[MCODE_PATH_MAX + 512];
    int n = snprintf(buf, sizeof buf, "%s", path);
    if (n <= 0 || (size_t)n >= sizeof buf) return false;
    for (char *p = buf + 1; *p; ++p) {
        if (*p == '/') { *p = '\0'; (void)mkdir(buf, 0755); *p = '/'; }
    }
    return mkdir(buf, 0755) == 0 || errno == EEXIST;
#endif
}

static bool fs_ensure_parent(const char *full_path) {
    char parent[MCODE_PATH_MAX + 512];
    snprintf(parent, sizeof parent, "%s", full_path);
    char *slash = strrchr(parent, '/');
#ifdef _WIN32
    char *bs = strrchr(parent, '\\');
    if (bs && (!slash || bs > slash)) slash = bs;
#endif
    if (!slash || slash <= parent) return true;
    *slash = '\0';
    return mcode_mkdir_p(parent);
}

bool mcode_file_write(const char *root_path, const char *rel_path,
                      const char *data, size_t len,
                      char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    char full[MCODE_PATH_MAX + 512], tmp[MCODE_PATH_MAX + 560];
    if (!fs_resolve_safe(root_path, rel_path, full, sizeof full, "Invalid file path.", err, err_cap)) {
        return false;
    }
    if (!fs_ensure_parent(full)) {
        if (err && err_cap) snprintf(err, err_cap, "Could not create parent folder.");
        return false;
    }

#ifdef _WIN32
    static volatile long tmp_seq = 0;
    long seq = InterlockedIncrement(&tmp_seq);
    int tn = snprintf(tmp, sizeof tmp, "%s.mcode.%lu.%ld.tmp",
                      full, (unsigned long)GetCurrentProcessId(), seq);
    if (tn <= 0 || (size_t)tn >= sizeof tmp) {
        if (err && err_cap) snprintf(err, err_cap, "Temporary path is too long.");
        return false;
    }
    wchar_t wtmp[MCODE_PATH_MAX + 560], wfull[MCODE_PATH_MAX + 560];
    if (!win32_u8_to_w(tmp, wtmp, sizeof wtmp / sizeof wtmp[0]) ||
        !win32_u8_to_w(full, wfull, sizeof wfull / sizeof wfull[0])) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid file path.");
        return false;
    }
    FILE *f = _wfopen(wtmp, L"wb");
    if (!f) {
        int saved_err = errno;
        if (err && err_cap) snprintf(err, err_cap, "Could not open file for writing: %s", strerror(saved_err));
        return false;
    }
#else
    struct stat orig_st;
    bool had_orig = (lstat(full, &orig_st) == 0 && !S_ISLNK(orig_st.st_mode));
    int tn = snprintf(tmp, sizeof tmp, "%s.mcode.XXXXXX", full);
    if (tn <= 0 || (size_t)tn >= sizeof tmp) {
        if (err && err_cap) snprintf(err, err_cap, "Temporary path is too long.");
        return false;
    }
    int fd = mkstemp(tmp);
    if (fd < 0) {
        int saved_err = errno;
        if (err && err_cap) snprintf(err, err_cap, "Could not open file for writing: %s", strerror(saved_err));
        return false;
    }
    if (had_orig) {
        (void)fchmod(fd, orig_st.st_mode & 0777);
    } else {
        (void)fchmod(fd, 0644);
    }
    FILE *f = fdopen(fd, "wb");
    if (!f) {
        int saved_err = errno;
        close(fd);
        (void)unlink(tmp);
        if (err && err_cap) snprintf(err, err_cap, "Could not open file for writing: %s", strerror(saved_err));
        return false;
    }
#endif
    bool ok = (len == 0 || fwrite(data, 1, len, f) == len) && fflush(f) == 0;
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        int saved_err = errno;
#ifdef _WIN32
        (void)_wremove(wtmp);
#else
        (void)remove(tmp);
#endif
        if (err && err_cap) snprintf(err, err_cap, "Write failed: %s", strerror(saved_err));
        return false;
    }
#ifdef _WIN32
    bool moved = false;
    DWORD werr = 0;
    /* Retry briefly when Defender/git/indexer transiently holds the target file. */
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (MoveFileExW(wtmp, wfull, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
            moved = true;
            break;
        }
        werr = GetLastError();
        if (werr != ERROR_ACCESS_DENIED && werr != ERROR_SHARING_VIOLATION) break;
        Sleep((DWORD)(10 * (attempt + 1)));
    }
    if (!moved) {
        (void)_wremove(wtmp);
        if (err && err_cap) snprintf(err, err_cap, "Could not save file (error %lu).", (unsigned long)werr);
        return false;
    }
#else
    bool moved = rename(tmp, full) == 0;
    if (!moved) {
        int saved_err = errno;
        (void)unlink(tmp);
        if (err && err_cap) snprintf(err, err_cap, "Could not save file: %s", strerror(saved_err));
        return false;
    }
#endif
    return true;
}

bool mcode_file_create(const char *root_path, const char *rel_path,
                       char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    char full[MCODE_PATH_MAX + 512];
    if (!fs_resolve_safe(root_path, rel_path, full, sizeof full,
                         "Enter a valid relative file path.", err, err_cap)) {
        return false;
    }
    if (!fs_ensure_parent(full)) {
        if (err && err_cap) snprintf(err, err_cap, "Could not create parent folder.");
        return false;
    }
#ifdef _WIN32
    wchar_t wfull[MCODE_PATH_MAX + 560];
    if (!win32_u8_to_w(full, wfull, sizeof wfull / sizeof wfull[0])) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid file path: %s", rel_path);
        return false;
    }
    if (GetFileAttributesW(wfull) != INVALID_FILE_ATTRIBUTES) {
        if (err && err_cap) snprintf(err, err_cap, "Path already exists: %s", rel_path);
        return false;
    }
    HANDLE h = CreateFileW(wfull, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        if (err && err_cap) snprintf(err, err_cap, "Could not create file: %s", rel_path);
        return false;
    }
    CloseHandle(h);
#else
    struct stat st;
    if (lstat(full, &st) == 0) {
        if (err && err_cap) snprintf(err, err_cap, "Path already exists: %s", rel_path);
        return false;
    }
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = open(full, flags, 0644);
    if (fd < 0) {
        if (err && err_cap) {
            if (errno == EEXIST) snprintf(err, err_cap, "Path already exists: %s", rel_path);
            else snprintf(err, err_cap, "Could not create file: %s", strerror(errno));
        }
        return false;
    }
    close(fd);
#endif
    return true;
}

bool mcode_dir_create(const char *root_path, const char *rel_path,
                      char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    char full[MCODE_PATH_MAX + 512];
    if (!fs_resolve_safe(root_path, rel_path, full, sizeof full,
                         "Enter a valid folder name.", err, err_cap)) {
        return false;
    }
#ifdef _WIN32
    wchar_t wfull[MCODE_PATH_MAX + 560];
    if (!win32_u8_to_w(full, wfull, sizeof wfull / sizeof wfull[0])) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid folder name: %s", rel_path);
        return false;
    }
    if (GetFileAttributesW(wfull) != INVALID_FILE_ATTRIBUTES) {
#else
    struct stat st;
    if (lstat(full, &st) == 0) {
#endif
        if (err && err_cap) snprintf(err, err_cap, "Folder already exists: %s", rel_path);
        return false;
    }
    if (!mcode_mkdir_p(full)) {
        if (err && err_cap) snprintf(err, err_cap, "Could not create folder: %s", strerror(errno));
        return false;
    }
    return true;
}

bool mcode_file_rename(const char *root_path, const char *old_rel,
                       const char *new_rel, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    char old_full[MCODE_PATH_MAX + 512], new_full[MCODE_PATH_MAX + 512];
    if (!fs_resolve_safe_ex(root_path, old_rel, true, old_full, sizeof old_full,
                            "Invalid path.", err, err_cap) ||
        !fs_resolve_safe(root_path, new_rel, new_full, sizeof new_full,
                         "Invalid path.", err, err_cap)) {
        return false;
    }
#ifdef _WIN32
    wchar_t wold[MCODE_PATH_MAX + 560], wnew[MCODE_PATH_MAX + 560];
    if (!win32_u8_to_w(old_full, wold, sizeof wold / sizeof wold[0]) ||
        !win32_u8_to_w(new_full, wnew, sizeof wnew / sizeof wnew[0])) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid path.");
        return false;
    }
    bool same_case_only = (_stricmp(old_rel, new_rel) == 0 && strcmp(old_rel, new_rel) != 0);
    if (!same_case_only && GetFileAttributesW(wnew) != INVALID_FILE_ATTRIBUTES) {
        if (err && err_cap) snprintf(err, err_cap, "Destination already exists: %s", new_rel);
        return false;
    }
#else
    struct stat st, old_st;
    bool have_old = (lstat(old_full, &old_st) == 0);
    if (lstat(new_full, &st) == 0) {
        bool same_node = (have_old && old_st.st_dev == st.st_dev && old_st.st_ino == st.st_ino &&
                          strcmp(old_rel, new_rel) != 0);
        if (!same_node) {
            if (err && err_cap) snprintf(err, err_cap, "Destination already exists: %s", new_rel);
            return false;
        }
    }
#endif
    if (!fs_ensure_parent(new_full)) {
        if (err && err_cap) snprintf(err, err_cap, "Could not create destination parent folder.");
        return false;
    }
#ifdef _WIN32
    if (_wrename(wold, wnew) != 0) {
#else
    if (rename(old_full, new_full) != 0) {
#endif
        if (err && err_cap) snprintf(err, err_cap, "Rename failed: %s", strerror(errno));
        return false;
    }
    return true;
}

static bool remove_recursive(const char *path, int depth) {
    if (!path || !path[0] || depth > 48) return false;
#ifdef _WIN32
    wchar_t wpath[MCODE_PATH_MAX + 560];
    if (!win32_u8_to_w(path, wpath, sizeof wpath / sizeof wpath[0])) return false;
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        return (attrs & FILE_ATTRIBUTE_DIRECTORY) ? (_wrmdir(wpath) == 0) : (DeleteFileW(wpath) != 0);
    }
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
        char pattern[MCODE_PATH_MAX + 520];
        snprintf(pattern, sizeof pattern, "%s\\*", path);
        wchar_t wpat[MCODE_PATH_MAX + 560];
        WIN32_FIND_DATAW fd;
        HANDLE h = win32_u8_to_w(pattern, wpat, sizeof wpat / sizeof wpat[0])
            ? FindFirstFileW(wpat, &fd) : INVALID_HANDLE_VALUE;
        if (h != INVALID_HANDLE_VALUE) {
            do {
                char ename[256];
                if (!win32_w_to_u8(fd.cFileName, ename, sizeof ename)) continue;
                if (strcmp(ename, ".") == 0 || strcmp(ename, "..") == 0) continue;
                char child[MCODE_PATH_MAX + 768];
                snprintf(child, sizeof child, "%s/%s", path, ename);
                remove_recursive(child, depth + 1);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        return _wrmdir(wpath) == 0;
    }
    return _wremove(wpath) == 0;
#else
    struct stat st;
    if (lstat(path, &st) != 0) return false;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
                char child[MCODE_PATH_MAX + 768];
                int n = snprintf(child, sizeof child, "%s/%s", path, de->d_name);
                if (n > 0 && (size_t)n < sizeof child) remove_recursive(child, depth + 1);
            }
            closedir(d);
        }
        return rmdir(path) == 0;
    }
    return unlink(path) == 0;
#endif
}

bool mcode_file_delete(const char *root_path, const char *rel_path,
                       char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    char full[MCODE_PATH_MAX + 512];
    if (!fs_resolve_safe_ex(root_path, rel_path, true, full, sizeof full, "Invalid path.", err, err_cap)) {
        return false;
    }
    if (!remove_recursive(full, 0)) {
        if (err && err_cap) snprintf(err, err_cap, "Delete failed: %s", strerror(errno));
        return false;
    }
    return true;
}

static bool should_skip_walk_dir(const char *name) {
    static const char *const k_skip[] = {
        ".git", ".mcode-worktrees", "node_modules", "build", "dist", "target",
        ".venv", "venv", "__pycache__", ".next", ".cache", ".gradle", "DerivedData"
    };
    for (size_t i = 0; i < sizeof k_skip / sizeof k_skip[0]; ++i) {
        if (strcmp(name, k_skip[i]) == 0) return true;
    }
    return false;
}

static bool push_rel_path(char (**list)[512], int *count, int *cap, int max_files,
                          const char *rel, size_t len) {
    if (len == 0 || len >= 512 || *count >= max_files) return true;
    if (*count >= *cap) {
        int ncap = *cap ? *cap * 2 : 128;
        if (ncap > max_files) ncap = max_files;
        char (*grown)[512] = realloc(*list, (size_t)ncap * sizeof *grown);
        if (!grown) return false;
        *list = grown;
        *cap = ncap;
    }
    memcpy((*list)[*count], rel, len);
    (*list)[*count][len] = '\0';
    (*count)++;
    return true;
}

static void walk_project_files_rec(const char *root, const char *rel_prefix, int depth,
                                   char (**list)[512], int *count, int *cap, int max_files) {
    if (depth > 16 || *count >= max_files) return;
    char dir_path[MCODE_PATH_MAX + 512];
    if (rel_prefix && rel_prefix[0]) snprintf(dir_path, sizeof dir_path, "%s/%s", root, rel_prefix);
    else snprintf(dir_path, sizeof dir_path, "%s", root);

#ifdef _WIN32
    char pattern[MCODE_PATH_MAX + 520];
    snprintf(pattern, sizeof pattern, "%s\\*", dir_path);
    wchar_t wpat[MCODE_PATH_MAX + 560];
    WIN32_FIND_DATAW fd;
    HANDLE h = win32_u8_to_w(pattern, wpat, sizeof wpat / sizeof wpat[0])
        ? FindFirstFileW(wpat, &fd) : INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (*count >= max_files) break;
        char ename[256];
        if (!win32_w_to_u8(fd.cFileName, ename, sizeof ename)) continue;
        if (strcmp(ename, ".") == 0 || strcmp(ename, "..") == 0) continue;
        bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                      (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
#else
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && *count < max_files) {
        const char *ename = de->d_name;
        if (strcmp(ename, ".") == 0 || strcmp(ename, "..") == 0) continue;
        bool is_dir = false;
#ifdef DT_DIR
        if (de->d_type == DT_DIR) is_dir = true;
        else if (de->d_type == DT_UNKNOWN) {
            char full[MCODE_PATH_MAX + 768];
            snprintf(full, sizeof full, "%s/%s", dir_path, ename);
            struct stat st;
            if (lstat(full, &st) == 0 && S_ISDIR(st.st_mode)) is_dir = true;
        }
#else
        char full[MCODE_PATH_MAX + 768];
        snprintf(full, sizeof full, "%s/%s", dir_path, ename);
        struct stat st;
        if (lstat(full, &st) == 0 && S_ISDIR(st.st_mode)) is_dir = true;
#endif
#endif
        char rel[512];
        int rn = (rel_prefix && rel_prefix[0])
            ? snprintf(rel, sizeof rel, "%s/%s", rel_prefix, ename)
            : snprintf(rel, sizeof rel, "%s", ename);
        if (rn > 0 && (size_t)rn < sizeof rel) {
            if (is_dir) {
                if (!should_skip_walk_dir(ename)) {
                    walk_project_files_rec(root, rel, depth + 1, list, count, cap, max_files);
                }
            } else if (!push_rel_path(list, count, cap, max_files, rel, (size_t)rn)) {
                break;
            }
        }
#ifdef _WIN32
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    }
    closedir(d);
#endif
}

int mcode_project_list_files(const char *root_path, bool is_git_repo,
                             char (**out_paths)[512], int max_files) {
    if (out_paths) *out_paths = NULL;
    if (!root_path || !root_path[0] || !out_paths) return 0;
    if (max_files <= 0) max_files = 4096;

    char (*list)[512] = NULL;
    int count = 0, cap = 0;

    if (is_git_repo) {
        const char *argv[] = {
            "git", "-c", "core.quotepath=false", "ls-files", "--cached", "--others", "--exclude-standard", NULL
        };
        int rc = -1;
        char *text = NULL;
        if (mcode_proc_run_capture(argv, root_path, false, &rc, &text, NULL) && rc == 0 && text) {
            for (char *p = text, *eol; *p && count < max_files; p = eol ? eol + 1 : p + strlen(p)) {
                eol = strchr(p, '\n');
                size_t len = eol ? (size_t)(eol - p) : strlen(p);
                while (len > 0 && p[len - 1] == '\r') --len;
                if (!push_rel_path(&list, &count, &cap, max_files, p, len)) break;
                if (!eol) break;
            }
            free(text);
            *out_paths = list;
            return count;
        }
        free(text);
    }

    walk_project_files_rec(root_path, "", 0, &list, &count, &cap, max_files);
    *out_paths = list;
    return count;
}

static bool glob_match_rec(const char *p, const char *s, int *steps) {
    if (++(*steps) > 4096) return false;
    while (*p) {
        if (p[0] == '*' && p[1] == '*') {
            while (p[0] == '*') ++p;
            if (*p == '/') {
                ++p;
                /* double-star-slash matches zero or more leading directory segments */
                if (glob_match_rec(p, s, steps)) return true;
                for (const char *q = s; *q; ++q) {
                    if (*q == '/' && glob_match_rec(p, q + 1, steps)) return true;
                }
                return false;
            }
            if (!*p) return true;
            for (const char *q = s; ; ++q) {
                if (glob_match_rec(p, q, steps)) return true;
                if (!*q) break;
            }
            return false;
        }
        if (*p == '*') {
            while (*p == '*') ++p;
            for (const char *q = s; ; ++q) {
                if (glob_match_rec(p, q, steps)) return true;
                if (!*q || *q == '/') break;
            }
            return false;
        }
        if (!*s) return false;
        if (*p == '?') {
            if (*s == '/') return false;
            ++p; ++s;
            continue;
        }
        if (*p != *s) return false;
        ++p; ++s;
    }
    return *s == '\0';
}

static void normalize_glob_str(const char *src, char *dst, size_t cap, bool expand_trailing_slash) {
    size_t j = 0;
    if (src[0] == '.' && (src[1] == '/' || src[1] == '\\')) src += 2;
    while (*src == '/' || *src == '\\') ++src;
    for (; *src && j + 4 < cap; ++src) {
        dst[j++] = (*src == '\\') ? '/' : *src;
    }
    if (expand_trailing_slash && j > 0 && dst[j - 1] == '/') {
        dst[j++] = '*';
        dst[j++] = '*';
    }
    dst[j] = '\0';
}

bool mcode_glob_match(const char *pattern, const char *rel_path) {
    if (!pattern || !pattern[0] || !rel_path || !rel_path[0]) return false;
    char pat[256], path[512];
    normalize_glob_str(pattern, pat, sizeof pat, true);
    normalize_glob_str(rel_path, path, sizeof path, false);
    if (!pat[0] || !path[0]) return false;

    int steps = 0;
    if (strchr(pat, '/') == NULL) {
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        return glob_match_rec(pat, base, &steps);
    }
    return glob_match_rec(pat, path, &steps);
}

typedef struct {
    char items[16][160];
    bool negate[16];
    int count;
} glob_list;

static void parse_glob_list(const char *csv, bool force_negate, glob_list *out) {
    if (!csv || !csv[0] || !out) return;
    const char *p = csv;
    while (*p && out->count < 16) {
        while (*p && (*p == ',' || *p == ';' || isspace((unsigned char)*p))) ++p;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',' && *p != ';') ++p;
        const char *end = p;
        while (end > start && isspace((unsigned char)end[-1])) --end;
        bool neg = force_negate;
        if (end > start && *start == '!') {
            neg = true;
            ++start;
            while (start < end && isspace((unsigned char)*start)) ++start;
        }
        size_t len = (size_t)(end - start);
        if (len > 0 && len < sizeof out->items[0]) {
            char raw[160];
            memcpy(raw, start, len);
            raw[len] = '\0';
            normalize_glob_str(raw, out->items[out->count], sizeof out->items[0], true);
            if (out->items[out->count][0]) {
                out->negate[out->count] = neg;
                out->count++;
            }
        }
    }
}

bool mcode_path_matches_globs(const char *rel_path, const char *include_glob, const char *exclude_glob) {
    if (!rel_path || !rel_path[0]) return false;
    if ((!include_glob || !include_glob[0]) && (!exclude_glob || !exclude_glob[0])) return true;

    glob_list gl;
    memset(&gl, 0, sizeof gl);
    parse_glob_list(include_glob, false, &gl);
    parse_glob_list(exclude_glob, true, &gl);

    bool has_include = false;
    bool matched_include = false;
    for (int i = 0; i < gl.count; ++i) {
        if (gl.negate[i]) {
            if (mcode_glob_match(gl.items[i], rel_path)) return false;
        } else {
            has_include = true;
            if (!matched_include && mcode_glob_match(gl.items[i], rel_path)) {
                matched_include = true;
            }
        }
    }
    return !has_include || matched_include;
}

static bool validate_search_regex(const char *query, bool case_sensitive, char *err, size_t err_cap) {
    cui_regex_match rm;
    const char *rerr = NULL;
    int flags = CUI_REGEX_MULTILINE | (case_sensitive ? 0 : CUI_REGEX_ICASE);
    int r = cui_regex_search(query, flags, "", 0, 0, &rm, &rerr);
    if (r < 0) {
        if (err && err_cap) {
            snprintf(err, err_cap, "Invalid regex: %s", (rerr && rerr[0]) ? rerr : "syntax error");
        }
        return false;
    }
    return true;
}

static int append_rg_globs(const mcode_search_opts *opts, const char **argv, int n,
                           char owned[][168], int max_owned) {
    if (!opts) return n;
    glob_list gl;
    memset(&gl, 0, sizeof gl);
    parse_glob_list(opts->include_glob, false, &gl);
    parse_glob_list(opts->exclude_glob, true, &gl);
    int oi = 0;
    for (int i = 0; i < gl.count && oi < max_owned; ++i) {
        if (gl.negate[i]) snprintf(owned[oi], 168, "!%s", gl.items[i]);
        else snprintf(owned[oi], 168, "%s", gl.items[i]);
        argv[n++] = "-g";
        argv[n++] = owned[oi++];
    }
    return n;
}

static bool run_grep_tool(const char *const *argv, const char *root_path, bool has_col,
                          const mcode_search_opts *opts,
                          mcode_search_hit *out, int max_hits, int *out_count) {
    int rc = -1;
    char *text = NULL;
    if (!mcode_proc_run_capture_limit(argv, root_path, false, 4u * 1024u * 1024u, &rc, &text, NULL) ||
        (rc != 0 && rc != 1) || !text) {
        free(text);
        return false;
    }
    const char *inc = opts ? opts->include_glob : NULL;
    const char *exc = opts ? opts->exclude_glob : NULL;
    int count = 0;
    for (char *p = text, *eol; *p && count < max_hits; p = eol ? eol + 1 : p + strlen(p)) {
        eol = strchr(p, '\n');
        if (eol) *eol = '\0';
        size_t len = strlen(p);
        while (len > 0 && p[len - 1] == '\r') p[--len] = '\0';

        char *c1 = strchr(p, ':');
        char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        char *c3 = (has_col && c2) ? strchr(c2 + 1, ':') : NULL;
        if (c1 && c2 && (!has_col || c3)) {
            *c1 = *c2 = '\0';
            if (has_col) *c3 = '\0';
            char *path = p;
            if (path[0] == '.' && (path[1] == '/' || path[1] == '\\')) path += 2;
#ifdef _WIN32
            for (char *s = path; *s; ++s) {
                if (*s == '\\') *s = '/';
            }
#endif
            int line = atoi(c1 + 1), col = has_col ? atoi(c2 + 1) : 1;
            const char *snip = has_col ? (c3 + 1) : (c2 + 1);
            while (*snip == ' ' || *snip == '\t') ++snip;
            if (path[0] && line > 0 && mcode_path_matches_globs(path, inc, exc)) {
                mcode_search_hit *h = &out[count++];
                memset(h, 0, sizeof *h);
                snprintf(h->rel_path, sizeof h->rel_path, "%s", path);
                h->line = line;
                h->col = col > 0 ? col : 1;
                snprintf(h->snippet, sizeof h->snippet, "%s", snip);
            }
        }
        if (!eol) break;
    }
    free(text);
    *out_count = count;
    return true;
}

static const char *find_substr_mode(const char *hay, const char *needle, bool case_sensitive) {
    if (!hay || !needle || !needle[0]) return NULL;
    if (case_sensitive) return strstr(hay, needle);
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) ++i;
        if (i == nlen) return p;
    }
    return NULL;
}

int mcode_project_search_text_ex(const char *root_path, bool is_git_repo,
                                 const char *query, const mcode_search_opts *opts,
                                 mcode_search_hit *out, int max_hits,
                                 char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!root_path || !root_path[0] || !query || !query[0] || !out || max_hits <= 0) return 0;

    bool case_sensitive = opts ? opts->case_sensitive : false;
    bool use_regex = opts ? opts->use_regex : false;
    const char *inc = opts ? opts->include_glob : NULL;
    const char *exc = opts ? opts->exclude_glob : NULL;

    if (use_regex && !validate_search_regex(query, case_sensitive, err, err_cap)) {
        return -1;
    }

    int count = 0;
    char rg_bin[512];
    if (mcode_find_executable("rg", rg_bin, sizeof rg_bin)) {
        char rg_globs[16][168];
        const char *argv[48];
        int n = 0;
        argv[n++] = rg_bin;
        argv[n++] = "--vimgrep";
        if (!use_regex) argv[n++] = "--fixed-strings";
        argv[n++] = "--no-heading";
        argv[n++] = "--max-count";     argv[n++] = "12";
        argv[n++] = "--max-filesize";  argv[n++] = "4M";
        if (!case_sensitive) argv[n++] = "-i";
        n = append_rg_globs(opts, argv, n, rg_globs, 16);
        argv[n++] = "--"; argv[n++] = query; argv[n++] = "."; argv[n] = NULL;
        if (run_grep_tool(argv, root_path, true, opts, out, max_hits, &count)) return count;
    }
    if (is_git_repo) {
        const char *argv[16];
        int n = 0;
        argv[n++] = "git"; argv[n++] = "-c"; argv[n++] = "core.quotepath=false";
        argv[n++] = "grep"; argv[n++] = "--untracked"; argv[n++] = "-n"; argv[n++] = "-I";
        argv[n++] = use_regex ? "-E" : "-F";
        argv[n++] = "--max-count"; argv[n++] = "12";
        if (!case_sensitive) argv[n++] = "-i";
        argv[n++] = "-e"; argv[n++] = query; argv[n] = NULL;
        if (run_grep_tool(argv, root_path, false, opts, out, max_hits, &count)) return count;
    }

    /* Portable C fallback: scan project files */
    char (*files)[512] = NULL;
    int fcount = mcode_project_list_files(root_path, is_git_repo, &files, 4096);
    int rflags = case_sensitive ? 0 : CUI_REGEX_ICASE;
    int hits = 0;
    for (int i = 0; i < fcount && hits < max_hits; ++i) {
        if (!mcode_path_matches_globs(files[i], inc, exc)) continue;
        int64_t fsz = 0;
        if (!mcode_file_stat(root_path, files[i], &fsz, NULL, NULL) ||
            fsz > (int64_t)MCODE_FS_DEFAULT_MAX_BYTES) {
            continue;
        }
        char full[MCODE_PATH_MAX + 512];
        snprintf(full, sizeof full, "%s/%s", root_path, files[i]);
#ifdef _WIN32
        FILE *f = win32_fopen_u8(full, L"rb");
#else
        FILE *f = fopen(full, "rb");
#endif
        if (!f) continue;
        unsigned char probe[512];
        size_t pn = fread(probe, 1, sizeof probe, f);
        if (pn > 0 && memchr(probe, '\0', pn) != NULL) { fclose(f); continue; }
        rewind(f);
        char line[4096];
        for (int lineno = 1, file_hits = 0;
             fgets(line, sizeof line, f) && hits < max_hits && file_hits < 12; ++lineno) {
            size_t llen = strlen(line);
            while (llen > 0 && (line[llen - 1] == '\n' || line[llen - 1] == '\r')) line[--llen] = '\0';
            int col = 0;
            if (use_regex) {
                cui_regex_match rm;
                const char *rerr = NULL;
                int r = cui_regex_search(query, rflags, line, (int)llen, 0, &rm, &rerr);
                if (r <= 0) continue;
                col = rm.start + 1;
            } else {
                const char *m = find_substr_mode(line, query, case_sensitive);
                if (!m) continue;
                col = (int)(m - line) + 1;
            }
            mcode_search_hit *h = &out[hits++];
            memset(h, 0, sizeof *h);
            snprintf(h->rel_path, sizeof h->rel_path, "%s", files[i]);
            h->line = lineno;
            h->col = col > 0 ? col : 1;
            const char *s = line;
            while (*s == ' ' || *s == '\t') ++s;
            size_t slen = strlen(s);
            if (slen >= sizeof h->snippet) slen = sizeof h->snippet - 1;
            memcpy(h->snippet, s, slen);
            h->snippet[slen] = '\0';
            file_hits++;
        }
        fclose(f);
    }
    free(files);
    return hits;
}

int mcode_project_search_text(const char *root_path, bool is_git_repo,
                              const char *query, bool case_sensitive,
                              mcode_search_hit *out, int max_hits) {
    mcode_search_opts opts = { .case_sensitive = case_sensitive };
    int n = mcode_project_search_text_ex(root_path, is_git_repo, query, &opts, out, max_hits, NULL, 0);
    return n < 0 ? 0 : n;
}

static bool collect_candidate_files_from_cmd(const char *const *argv, const char *root_path,
                                           char (**out_paths)[512], int *out_count, int max_files) {
    int rc = -1;
    char *text = NULL;
    if (!mcode_proc_run_capture_limit(argv, root_path, false, 4u * 1024u * 1024u, &rc, &text, NULL) ||
        (rc != 0 && rc != 1) || !text) {
        free(text);
        return false;
    }
    char (*list)[512] = NULL;
    int count = 0, cap = 0;
    for (char *p = text, *eol; *p && count < max_files; p = eol ? eol + 1 : p + strlen(p)) {
        eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && p[len - 1] == '\r') --len;
        char *path = p;
        if (len >= 2 && path[0] == '.' && (path[1] == '/' || path[1] == '\\')) {
            path += 2;
            len -= 2;
        }
#ifdef _WIN32
        for (size_t i = 0; i < len; ++i) {
            if (path[i] == '\\') path[i] = '/';
        }
#endif
        if (len > 0 && !push_rel_path(&list, &count, &cap, max_files, path, len)) break;
        if (!eol) break;
    }
    free(text);
    *out_paths = list;
    *out_count = count;
    return true;
}

static void append_regex_replacement(mcode_str *out, const char *repl,
                                     const char *src, const cui_regex_match *rm) {
    for (const char *p = repl; *p; ++p) {
        if (*p == '$' && p[1]) {
            char c = p[1];
            if (c == '$') {
                mcode_str_append(out, "$", 1);
                ++p;
                continue;
            }
            if (c == '&' || c == '0') {
                if (rm->end > rm->start) {
                    mcode_str_append(out, src + rm->start, (size_t)(rm->end - rm->start));
                }
                ++p;
                continue;
            }
            if (c >= '1' && c <= '9') {
                int g = c - '0';
                if (g <= rm->groups && g < CUI_REGEX_GROUPS &&
                    rm->group_start[g] >= 0 && rm->group_end[g] >= rm->group_start[g]) {
                    mcode_str_append(out, src + rm->group_start[g],
                                     (size_t)(rm->group_end[g] - rm->group_start[g]));
                }
                ++p;
                continue;
            }
        }
        mcode_str_append(out, p, 1);
    }
}

bool mcode_project_replace_text(const char *root_path, bool is_git_repo,
                                const char *query, const char *replacement,
                                const mcode_search_opts *opts,
                                mcode_replace_result *out_res,
                                char *err, size_t err_cap) {
    if (out_res) memset(out_res, 0, sizeof *out_res);
    if (err && err_cap) err[0] = '\0';
    if (!root_path || !root_path[0] || !query || !query[0]) {
        if (err && err_cap) snprintf(err, err_cap, "Enter text to search.");
        return false;
    }
    if (!replacement) replacement = "";

    bool case_sensitive = opts ? opts->case_sensitive : false;
    bool use_regex = opts ? opts->use_regex : false;
    const char *inc = opts ? opts->include_glob : NULL;
    const char *exc = opts ? opts->exclude_glob : NULL;

    if (use_regex && !validate_search_regex(query, case_sensitive, err, err_cap)) {
        return false;
    }

    /* Fast path: discover only files containing a match when rg or git grep is available. */
    char (*files)[512] = NULL;
    int fcount = 0;
    bool got_candidates = false;
    char rg_bin[512];
    if (mcode_find_executable("rg", rg_bin, sizeof rg_bin)) {
        char rg_globs[16][168];
        const char *argv[48];
        int n = 0;
        argv[n++] = rg_bin;
        argv[n++] = "--files-with-matches";
        if (!use_regex) argv[n++] = "--fixed-strings";
        argv[n++] = "--max-filesize"; argv[n++] = "4M";
        if (!case_sensitive) argv[n++] = "-i";
        n = append_rg_globs(opts, argv, n, rg_globs, 16);
        argv[n++] = "--"; argv[n++] = query; argv[n++] = "."; argv[n] = NULL;
        got_candidates = collect_candidate_files_from_cmd(argv, root_path, &files, &fcount, 4096);
    }
    if (!got_candidates && is_git_repo) {
        const char *argv[16];
        int n = 0;
        argv[n++] = "git"; argv[n++] = "-c"; argv[n++] = "core.quotepath=false";
        argv[n++] = "grep"; argv[n++] = "--untracked"; argv[n++] = "-l"; argv[n++] = "-I";
        argv[n++] = use_regex ? "-E" : "-F";
        if (!case_sensitive) argv[n++] = "-i";
        argv[n++] = "-e"; argv[n++] = query; argv[n] = NULL;
        got_candidates = collect_candidate_files_from_cmd(argv, root_path, &files, &fcount, 4096);
    }
    if (!got_candidates) {
        fcount = mcode_project_list_files(root_path, is_git_repo, &files, 4096);
    }

    mcode_replace_result res;
    memset(&res, 0, sizeof res);
    size_t qlen = strlen(query);
    size_t rlen = strlen(replacement);
    int rflags = CUI_REGEX_MULTILINE | (case_sensitive ? 0 : CUI_REGEX_ICASE);

    for (int i = 0; i < fcount; ++i) {
        if (!mcode_path_matches_globs(files[i], inc, exc)) continue;
        char *buf = NULL;
        size_t cap = 0;
        bool is_bin = false, trunc = false;
        int64_t fsz = 0;
        if (!mcode_file_read_preview_ex(root_path, files[i], MCODE_FS_DEFAULT_MAX_BYTES,
                                        &buf, &cap, &is_bin, &trunc, &fsz)) {
            res.files_skipped++;
            continue;
        }
        if (is_bin || trunc || !buf) {
            free(buf);
            res.files_skipped++;
            continue;
        }

        size_t blen = strlen(buf);
        mcode_str out_buf;
        mcode_str_init(&out_buf);
        int file_repls = 0;
        bool ok = true;

        if (!use_regex) {
            const char *cur = buf;
            const char *end = buf + blen;
            while (cur < end) {
                const char *m = find_substr_mode(cur, query, case_sensitive);
                if (!m) break;
                if (m > cur) mcode_str_append(&out_buf, cur, (size_t)(m - cur));
                if (rlen > 0) mcode_str_append(&out_buf, replacement, rlen);
                cur = m + qlen;
                file_repls++;
            }
            if (file_repls > 0 && cur < end) {
                mcode_str_append(&out_buf, cur, (size_t)(end - cur));
            }
        } else {
            int pos = 0;
            int ilen = (int)blen;
            while (pos <= ilen) {
                cui_regex_match rm;
                const char *rerr = NULL;
                int r = cui_regex_search(query, rflags, buf, ilen, pos, &rm, &rerr);
                if (r < 0) {
                    if (err && err_cap) {
                        snprintf(err, err_cap, "Regex failed in %s: %s",
                                 files[i], (rerr && rerr[0]) ? rerr : "error");
                    }
                    ok = false;
                    break;
                }
                if (r == 0) break;
                if (rm.start > pos) mcode_str_append(&out_buf, buf + pos, (size_t)(rm.start - pos));
                append_regex_replacement(&out_buf, replacement, buf, &rm);
                file_repls++;
                if (rm.end == rm.start) {
                    if (rm.end < ilen) {
                        mcode_str_append(&out_buf, buf + rm.end, 1);
                        pos = rm.end + 1;
                    } else {
                        pos = ilen + 1;
                    }
                } else {
                    pos = rm.end;
                }
            }
            if (ok && file_repls > 0 && pos < ilen) {
                mcode_str_append(&out_buf, buf + pos, (size_t)(ilen - pos));
            }
        }

        free(buf);
        if (!ok) {
            mcode_str_free(&out_buf);
            free(files);
            if (out_res) *out_res = res;
            return false;
        }
        if (file_repls > 0) {
            if (!mcode_file_write(root_path, files[i], out_buf.data ? out_buf.data : "",
                                  out_buf.len, err, err_cap)) {
                mcode_str_free(&out_buf);
                free(files);
                if (out_res) *out_res = res;
                return false;
            }
            res.files_changed++;
            res.replacements += file_repls;
        }
        mcode_str_free(&out_buf);
    }

    free(files);
    if (out_res) *out_res = res;
    return true;
}

static bool path_starts_icase(const char *s, const char *prefix) {
    while (*prefix) {
        if (!*s || tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
        ++s; ++prefix;
    }
    return true;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool mcode_image_parse_path_candidate(const char *raw_link, char *out_path, size_t out_cap) {
    if (out_path && out_cap > 0) out_path[0] = '\0';
    if (!raw_link || !out_path || out_cap == 0) return false;
    while (*raw_link == ' ' || *raw_link == '\t') ++raw_link;
    size_t rlen = strlen(raw_link);
    while (rlen > 0 && isspace((unsigned char)raw_link[rlen - 1])) --rlen;
    if (rlen >= 2 && raw_link[0] == '<' && raw_link[rlen - 1] == '>') {
        ++raw_link; rlen -= 2;
        while (rlen > 0 && isspace((unsigned char)raw_link[0])) { ++raw_link; --rlen; }
        while (rlen > 0 && isspace((unsigned char)raw_link[rlen - 1])) --rlen;
    }
    if (rlen == 0) return false;

    char trimmed[MCODE_PATH_MAX];
    if (rlen >= sizeof trimmed) rlen = sizeof trimmed - 1;
    memcpy(trimmed, raw_link, rlen);
    trimmed[rlen] = '\0';

    if (path_starts_icase(trimmed, "file://")) {
        const char *p = trimmed + 7;
        if (path_starts_icase(p, "localhost/")) p += 9;
        size_t w = 0;
        while (*p && *p != '#' && *p != '?' && w + 1 < out_cap) {
            if (*p == '%' && p[1] && p[2]) {
                int hi = hex_val(p[1]), lo = hex_val(p[2]);
                if (hi >= 0 && lo >= 0) {
                    unsigned char ch = (unsigned char)((hi << 4) | lo);
                    if (ch == '\0') return false;
                    out_path[w++] = (char)ch;
                    p += 3;
                    continue;
                }
            }
            out_path[w++] = *p++;
        }
        out_path[w] = '\0';
        /* Strip leading '/' from Windows drive URIs ("/C:/..." -> "C:/...") across all OSes. */
        if (w >= 3 && out_path[0] == '/' && isalpha((unsigned char)out_path[1]) &&
            out_path[2] == ':' && (out_path[3] == '/' || out_path[3] == '\\' || out_path[3] == '\0')) {
            memmove(out_path, out_path + 1, w);
        }
        return out_path[0] != '\0';
    }

    if (path_starts_icase(trimmed, "mailto:") || path_starts_icase(trimmed, "tel:") ||
        path_starts_icase(trimmed, "data:")) return false;
    if (isalpha((unsigned char)trimmed[0])) {
        const char *p = trimmed + 1;
        while (*p && (isalnum((unsigned char)*p) || *p == '+' || *p == '-' || *p == '.')) ++p;
        if (p[0] == ':' && p[1] == '/' && p[2] == '/') return false;
    }
    snprintf(out_path, out_cap, "%s", trimmed);
    return out_path[0] != '\0';
}

const char *mcode_image_ext_from_magic(const uint8_t *buf, size_t len, const char *path_opt) {
    if (!buf || len < 4) return NULL;
    if (len >= 8 && memcmp(buf, "\x89PNG\r\n\x1a\n", 8) == 0) return "png";
    if (buf[0] == 0xFF && buf[1] == 0xD8 && buf[2] == 0xFF) return "jpg";
    if (len >= 6 && (memcmp(buf, "GIF87a", 6) == 0 || memcmp(buf, "GIF89a", 6) == 0)) return "gif";
    if (len >= 12 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WEBP", 4) == 0) return "webp";
    if ((buf[0] == 'I' && buf[1] == 'I' && buf[2] == 42 && buf[3] == 0) ||
        (buf[0] == 'M' && buf[1] == 'M' && buf[2] == 0 && buf[3] == 42)) return "tiff";
    if (buf[0] == 0 && buf[1] == 0 && buf[2] == 1 && buf[3] == 0) return "ico";
    if (len >= 12 && memcmp(buf + 4, "ftyp", 4) == 0) {
        if (memcmp(buf + 8, "avif", 4) == 0 || memcmp(buf + 8, "avis", 4) == 0) return "avif";
        static const char *const k_heic[] = {
            "heic", "heix", "hevc", "hevx", "heim", "heis", "mif1", "msf1",
        };
        for (size_t i = 0; i < sizeof k_heic / sizeof k_heic[0]; ++i) {
            if (memcmp(buf + 8, k_heic[i], 4) == 0) return "heic";
        }
    }
    if (len >= 14 && buf[0] == 'B' && buf[1] == 'M' && path_opt) {
        size_t n = strlen(path_opt);
        if (n >= 4 && path_starts_icase(path_opt + n - 4, ".bmp")) return "bmp";
    }
    return NULL;
}

bool mcode_image_bytes_have_magic(const uint8_t *buf, size_t len, const char *path_opt) {
    return mcode_image_ext_from_magic(buf, len, path_opt) != NULL;
}
