#ifndef APP_FS_WATCH_FILTER_H
#define APP_FS_WATCH_FILTER_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

static bool fs_watch_str_ends_with(const char *s, size_t len, const char *suf) {
    size_t slen = strlen(suf);
    return len >= slen && memcmp(s + len - slen, suf, slen) == 0;
}

static bool fs_watch_skip_dir_name(const char *name, size_t len) {
    static const char *const k_skip[] = {
        "node_modules", "build", "dist", "target", ".venv", "venv",
        "__pycache__", ".next", ".cache", ".gradle", "DerivedData",
        ".mcode-worktrees",
    };
    for (size_t i = 0; i < sizeof k_skip / sizeof k_skip[0]; ++i) {
        if (strlen(k_skip[i]) == len && memcmp(name, k_skip[i], len) == 0) return true;
    }
    return false;
}

/* Shared workspace path relevance filter used by all OS filesystem watchers.
 * Expects a path relative to the watched workspace root (either '/' or '\' separators). */
bool app_fs_watch_path_is_relevant(const char *rel_path) {
    if (!rel_path) return false;
    while (*rel_path == '/' || *rel_path == '\\') ++rel_path;
    if (!rel_path[0]) return true;

    char norm[1024];
    size_t n = 0;
    for (const char *p = rel_path; *p && n + 1 < sizeof norm; ++p) {
        norm[n++] = (*p == '\\') ? '/' : *p;
    }
    while (n > 0 && norm[n - 1] == '/') --n;
    norm[n] = '\0';
    if (n == 0) return true;

    /* Ignore our own atomic save temp files (*.mcode.XXXXXX / *.mcode.*.tmp). */
    const char *base = strrchr(norm, '/');
    base = base ? base + 1 : norm;
    if (strstr(base, ".mcode.") != NULL) return false;

    /* Check .git subtree specifically: watch HEAD/index/refs/packed-refs, skip objects/locks/logs. */
    if (strcmp(norm, ".git") == 0) return false;
    if (strncmp(norm, ".git/", 5) == 0) {
        const char *sub = norm + 5;
        size_t slen = strlen(sub);
        if (fs_watch_str_ends_with(sub, slen, ".lock")) return false;
        if (strcmp(sub, "HEAD") == 0 ||
            strcmp(sub, "index") == 0 ||
            strcmp(sub, "MERGE_HEAD") == 0 ||
            strcmp(sub, "REBASE_HEAD") == 0 ||
            strcmp(sub, "CHERRY_PICK_HEAD") == 0 ||
            strcmp(sub, "ORIG_HEAD") == 0 ||
            strcmp(sub, "FETCH_HEAD") == 0 ||
            strcmp(sub, "packed-refs") == 0 ||
            strcmp(sub, "refs") == 0 ||
            strncmp(sub, "refs/", 5) == 0 ||
            strncmp(sub, "worktrees/", 10) == 0) {
            return true;
        }
        return false;
    }

    /* Skip noisy build/dependency/cache directory subtrees at any depth. */
    const char *seg = norm;
    while (*seg) {
        const char *slash = strchr(seg, '/');
        size_t slen = slash ? (size_t)(slash - seg) : strlen(seg);
        if (fs_watch_skip_dir_name(seg, slen)) return false;
        if (!slash) break;
        seg = slash + 1;
    }
    return true;
}

#endif
