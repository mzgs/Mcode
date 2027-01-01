#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_git.h"
#include "mcode_files.h"
#include "mcode_proc.h"
#include "mcode_thread.h"
#include "app_log.h"
#include "settings.h"
#include <yyjson.h>

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#else
#include <direct.h>
#include <sys/stat.h>
#include <wchar.h>

static bool git_win32_u8_to_w(const char *s, wchar_t *wout, size_t wcap) {
    if (!s || !s[0] || !wout || wcap == 0) return false;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, wout, (int)wcap);
    if (n <= 0 || (size_t)n > wcap) return false;
    for (int i = 0; i < n; ++i) if (wout[i] == L'/') wout[i] = L'\\';
    return true;
}

static FILE *git_fopen_u8(const char *path, const wchar_t *wmode, const char *mode) {
    (void)mode;
    wchar_t wpath[MCODE_PATH_MAX + 560];
    if (!git_win32_u8_to_w(path, wpath, sizeof wpath / sizeof wpath[0])) return NULL;
    return _wfopen(wpath, wmode);
}
#endif

static void trim_trailing(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

/* ---- Thread-safe GitHub token & fallback commit identity store ---- */

#ifdef _WIN32
static SRWLOCK g_github_auth_lock = SRWLOCK_INIT;
static void github_auth_lock(void)   { AcquireSRWLockExclusive(&g_github_auth_lock); }
static void github_auth_unlock(void) { ReleaseSRWLockExclusive(&g_github_auth_lock); }
#else
static pthread_mutex_t g_github_auth_lock = PTHREAD_MUTEX_INITIALIZER;
static void github_auth_lock(void)   { pthread_mutex_lock(&g_github_auth_lock); }
static void github_auth_unlock(void) { pthread_mutex_unlock(&g_github_auth_lock); }
#endif

static char g_github_token[APP_GITHUB_TOKEN_MAX];
static char g_github_author_name[128];
static char g_github_author_email[192];

static bool github_token_trim_validate(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return false;
    dst[0] = '\0';
    if (!src) return false;
    while (*src && isspace((unsigned char)*src)) ++src;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) --len;
    if (len == 0 || len >= cap) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x21 || c >= 0x7f || c == '"' || c == '\\') return false;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
    return true;
}

void mcode_git_set_github_token(const char *token) {
    char clean[APP_GITHUB_TOKEN_MAX] = "";
    (void)github_token_trim_validate(token, clean, sizeof clean);
    github_auth_lock();
    if (strcmp(g_github_token, clean) != 0) {
        snprintf(g_github_token, sizeof g_github_token, "%s", clean);
        g_github_author_name[0] = '\0';
        g_github_author_email[0] = '\0';
    }
    github_auth_unlock();
    memset(clean, 0, sizeof clean);
}

bool mcode_git_get_github_token(char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    github_auth_lock();
    bool has = g_github_token[0] != '\0';
    if (has) snprintf(out, cap, "%s", g_github_token);
    github_auth_unlock();
    return has && out[0] != '\0';
}

void mcode_git_set_github_identity(const char *name, const char *email) {
    github_auth_lock();
    snprintf(g_github_author_name, sizeof g_github_author_name, "%s", name ? name : "");
    snprintf(g_github_author_email, sizeof g_github_author_email, "%s", email ? email : "");
    github_auth_unlock();
}

bool mcode_git_get_github_identity(char *name_out, size_t name_cap,
                                   char *email_out, size_t email_cap) {
    if (name_out && name_cap) name_out[0] = '\0';
    if (email_out && email_cap) email_out[0] = '\0';
    github_auth_lock();
    bool has = (g_github_author_name[0] != '\0' || g_github_author_email[0] != '\0');
    if (name_out && name_cap) snprintf(name_out, name_cap, "%s", g_github_author_name);
    if (email_out && email_cap) snprintf(email_out, email_cap, "%s", g_github_author_email);
    github_auth_unlock();
    return has;
}

static bool git_b64_encode(const unsigned char *src, size_t len, char *dst, size_t cap) {
    static const char k_b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t need = ((len + 2) / 3) * 4 + 1;
    if (!dst || cap < need) return false;
    size_t w = 0;
    for (size_t i = 0; i < len; i += 3) {
        unsigned int v = ((unsigned int)src[i]) << 16;
        if (i + 1 < len) v |= ((unsigned int)src[i + 1]) << 8;
        if (i + 2 < len) v |= (unsigned int)src[i + 2];
        dst[w++] = k_b64[(v >> 18) & 63];
        dst[w++] = k_b64[(v >> 12) & 63];
        dst[w++] = (i + 1 < len) ? k_b64[(v >> 6) & 63] : '=';
        dst[w++] = (i + 2 < len) ? k_b64[v & 63] : '=';
    }
    dst[w] = '\0';
    return true;
}

static bool git_auth_env_add(mcode_git_auth_env *env, const char *kv) {
    if (!env || !kv || env->count >= 24) return false;
    char *copy = strdup(kv);
    if (!copy) return false;
    env->owned[env->count] = copy;
    env->ptrs[env->count] = copy;
    env->count++;
    env->ptrs[env->count] = NULL;
    return true;
}

static bool git_cfg_key_eq_icase(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static int git_current_env_config_count(void) {
    const char *s = getenv("GIT_CONFIG_COUNT");
    if (!s || !s[0]) return 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (!end || end == s || v < 0 || v > 1000) return 0;
    return (int)v;
}

bool mcode_git_auth_env_build(mcode_git_auth_env *out,
                              const char *token_override,
                              int base_config_count,
                              bool non_interactive,
                              bool rewrite_ssh,
                              bool include_github_token) {
    if (!out) return false;
    memset(out, 0, sizeof *out);

    char tok[APP_GITHUB_TOKEN_MAX] = "";
    bool has_tok = false;
    if (token_override != NULL) {
        has_tok = github_token_trim_validate(token_override, tok, sizeof tok);
    } else {
        has_tok = mcode_git_get_github_token(tok, sizeof tok);
    }

    if (has_tok) {
        char raw[APP_GITHUB_TOKEN_MAX + 32];
        char b64[((APP_GITHUB_TOKEN_MAX + 32) * 4) / 3 + 8];
        int rlen = snprintf(raw, sizeof raw, "x-access-token:%s", tok);
        if (rlen > 0 && (size_t)rlen < sizeof raw &&
            git_b64_encode((const unsigned char *)raw, (size_t)rlen, b64, sizeof b64)) {
            int cur_count = (base_config_count >= 0) ? base_config_count : git_current_env_config_count();
            int idx = cur_count;
            int last_hdr = -1;
            int prev_reset = -1;
            int cred_slot = -1;
            bool saw_global_after_hdr = false;
            if (base_config_count < 0) {
                for (int i = 0; i < cur_count; ++i) {
                    char kname[32], vname[32];
                    snprintf(kname, sizeof kname, "GIT_CONFIG_KEY_%d", i);
                    snprintf(vname, sizeof vname, "GIT_CONFIG_VALUE_%d", i);
                    const char *k = getenv(kname);
                    const char *v = getenv(vname);
                    if (!k) continue;
                    if (git_cfg_key_eq_icase(k, "http.https://github.com/.extraheader")) {
                        if (v && v[0] == '\0') {
                            prev_reset = i;
                        } else {
                            if (last_hdr >= 0 && out->count <= 10) {
                                /* Neutralize earlier duplicate extraheaders so Git never sends two Authorization headers. */
                                char nb[64], vb[64];
                                snprintf(nb, sizeof nb, "GIT_CONFIG_KEY_%d=mcode.unused", last_hdr);
                                snprintf(vb, sizeof vb, "GIT_CONFIG_VALUE_%d=1", last_hdr);
                                (void)git_auth_env_add(out, nb);
                                (void)git_auth_env_add(out, vb);
                            }
                            last_hdr = i;
                            saw_global_after_hdr = false;
                        }
                    } else if (git_cfg_key_eq_icase(k, "http.extraheader")) {
                        prev_reset = -1;
                        if (last_hdr >= 0) saw_global_after_hdr = true;
                    } else if (git_cfg_key_eq_icase(k, "credential.https://github.com.helper")) {
                        if (v && v[0] == '\0') cred_slot = i;
                    }
                }
            }

            char key_buf[96], val_buf[sizeof b64 + 64];
#ifndef _WIN32
            if (last_hdr >= 0 && prev_reset >= 0 && prev_reset < last_hdr && !saw_global_after_hdr) {
                snprintf(val_buf, sizeof val_buf, "GIT_CONFIG_VALUE_%d=Authorization: Basic %s", last_hdr, b64);
                (void)git_auth_env_add(out, val_buf);
            } else {
                if (last_hdr >= 0 && !saw_global_after_hdr) {
                    /* Convert inherited extraheader into an empty reset so Git clears all prior Authorization headers. */
                    snprintf(val_buf, sizeof val_buf, "GIT_CONFIG_VALUE_%d=", last_hdr);
                    (void)git_auth_env_add(out, val_buf);
                } else {
                    if (last_hdr >= 0 && out->count <= 10) {
                        char nb[64], vb[64];
                        snprintf(nb, sizeof nb, "GIT_CONFIG_KEY_%d=mcode.unused", last_hdr);
                        snprintf(vb, sizeof vb, "GIT_CONFIG_VALUE_%d=1", last_hdr);
                        (void)git_auth_env_add(out, nb);
                        (void)git_auth_env_add(out, vb);
                    }
                    snprintf(key_buf, sizeof key_buf, "GIT_CONFIG_KEY_%d=http.https://github.com/.extraheader", idx);
                    snprintf(val_buf, sizeof val_buf, "GIT_CONFIG_VALUE_%d=", idx);
                    (void)git_auth_env_add(out, key_buf);
                    (void)git_auth_env_add(out, val_buf);
                    ++idx;
                }
                snprintf(key_buf, sizeof key_buf, "GIT_CONFIG_KEY_%d=http.https://github.com/.extraheader", idx);
                snprintf(val_buf, sizeof val_buf, "GIT_CONFIG_VALUE_%d=Authorization: Basic %s", idx, b64);
                (void)git_auth_env_add(out, key_buf);
                (void)git_auth_env_add(out, val_buf);
                ++idx;
            }
            if (cred_slot < 0) {
                snprintf(key_buf, sizeof key_buf, "GIT_CONFIG_KEY_%d=credential.https://github.com.helper", idx);
                snprintf(val_buf, sizeof val_buf, "GIT_CONFIG_VALUE_%d=", idx);
                (void)git_auth_env_add(out, key_buf);
                (void)git_auth_env_add(out, val_buf);
                ++idx;
            }
#else
            /* Win32 CRT drops empty env vars, so reuse an existing slot in-place instead of emitting an empty reset. */
            if (last_hdr >= 0) {
                snprintf(val_buf, sizeof val_buf, "GIT_CONFIG_VALUE_%d=Authorization: Basic %s", last_hdr, b64);
                (void)git_auth_env_add(out, val_buf);
            } else {
                snprintf(key_buf, sizeof key_buf, "GIT_CONFIG_KEY_%d=http.https://github.com/.extraheader", idx);
                snprintf(val_buf, sizeof val_buf, "GIT_CONFIG_VALUE_%d=Authorization: Basic %s", idx, b64);
                (void)git_auth_env_add(out, key_buf);
                (void)git_auth_env_add(out, val_buf);
                ++idx;
            }
#endif

            if (rewrite_ssh) {
                snprintf(key_buf, sizeof key_buf, "GIT_CONFIG_KEY_%d=url.https://github.com/.insteadOf", idx);
                snprintf(val_buf, sizeof val_buf, "GIT_CONFIG_VALUE_%d=git@github.com:", idx);
                (void)git_auth_env_add(out, key_buf);
                (void)git_auth_env_add(out, val_buf);
                ++idx;

                snprintf(key_buf, sizeof key_buf, "GIT_CONFIG_KEY_%d=url.https://github.com/.insteadOf", idx);
                snprintf(val_buf, sizeof val_buf, "GIT_CONFIG_VALUE_%d=ssh://git@github.com/", idx);
                (void)git_auth_env_add(out, key_buf);
                (void)git_auth_env_add(out, val_buf);
                ++idx;
            }

            snprintf(key_buf, sizeof key_buf, "GIT_CONFIG_COUNT=%d", idx);
            (void)git_auth_env_add(out, key_buf);

            if (include_github_token) {
                char gh_tok_kv[APP_GITHUB_TOKEN_MAX + 16];
                snprintf(gh_tok_kv, sizeof gh_tok_kv, "GITHUB_TOKEN=%s", tok);
                (void)git_auth_env_add(out, gh_tok_kv);
                memset(gh_tok_kv, 0, sizeof gh_tok_kv);
            }
            memset(val_buf, 0, sizeof val_buf);
        }
        memset(raw, 0, sizeof raw);
        memset(b64, 0, sizeof b64);
    }

    if (non_interactive) {
        (void)git_auth_env_add(out, "GIT_TERMINAL_PROMPT=0");
    }

    memset(tok, 0, sizeof tok);
    return out->count > 0;
}

void mcode_git_auth_env_free(mcode_git_auth_env *env) {
    if (!env) return;
    for (int i = 0; i < env->count; ++i) {
        if (env->owned[i]) {
            memset(env->owned[i], 0, strlen(env->owned[i]));
            free(env->owned[i]);
        }
    }
    memset(env, 0, sizeof *env);
}

static bool git_arg_safe(const char *s) {
    if (!s || !s[0] || s[0] == '-') return false;
    for (const char *p = s; *p; ++p) {
        if ((unsigned char)*p < 0x20 || *p == 0x7f) return false;
    }
    return true;
}

static bool git_hash_safe(const char *s) {
    if (!s) return false;
    size_t n = strlen(s);
    if (n < 7 || n > 64) return false;
    for (size_t i = 0; i < n; ++i) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

bool mcode_git_inspect_repo(const char *dir, bool *is_repo,
                            char *branch_out, size_t branch_cap,
                            char *remote_out, size_t remote_cap) {
    if (is_repo) *is_repo = false;
    if (branch_out && branch_cap > 0) branch_out[0] = '\0';
    if (remote_out && remote_cap > 0) remote_out[0] = '\0';
    if (!dir || !dir[0]) return false;

    const char *argv_check[] = { "git", "rev-parse", "--is-inside-work-tree", NULL };
    int rc = -1;
    char *out = NULL;
    if (!mcode_proc_run_capture(argv_check, dir, true, &rc, &out, NULL) || rc != 0 || !out) {
        free(out);
        return false;
    }
    trim_trailing(out);
    bool ok = strcmp(out, "true") == 0;
    free(out);
    if (!ok) return false;
    if (is_repo) *is_repo = true;

    if (branch_out && branch_cap > 0) {
        const char *argv_br[] = { "git", "rev-parse", "--abbrev-ref", "HEAD", NULL };
        if (mcode_proc_run_capture(argv_br, dir, false, &rc, &out, NULL) && rc == 0 && out) {
            trim_trailing(out);
            snprintf(branch_out, branch_cap, "%s", out);
        }
        free(out);
        out = NULL;
    }

    if (remote_out && remote_cap > 0) {
        const char *argv_rem[] = { "git", "remote", "get-url", "origin", NULL };
        if (mcode_proc_run_capture(argv_rem, dir, false, &rc, &out, NULL) && rc == 0 && out) {
            trim_trailing(out);
            snprintf(remote_out, remote_cap, "%s", out);
        }
        free(out);
    }
    return true;
}

bool mcode_git_init_repo(const char *dir, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!dir || !dir[0]) return false;
    const char *argv[] = { "git", "init", NULL };
    int rc = -1;
    char *out = NULL;
    bool ran = mcode_proc_run_capture(argv, dir, true, &rc, &out, NULL);
    if (!ran || rc != 0) {
        if (err && err_cap) {
            if (out && out[0]) { trim_trailing(out); snprintf(err, err_cap, "%s", out); }
            else snprintf(err, err_cap, "git init failed (exit %d).", rc);
        }
        free(out);
        return false;
    }
    free(out);
    return true;
}

static bool path_is_dir(const char *path) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    wchar_t wpath[MCODE_PATH_MAX + 560];
    struct _stat64 st;
    if (!git_win32_u8_to_w(path, wpath, sizeof wpath / sizeof wpath[0])) return false;
    return _wstat64(wpath, &st) == 0 && (st.st_mode & _S_IFMT) == _S_IFDIR;
#else
    struct stat st;
    if (stat(path, &st) != 0) return false;
    return S_ISDIR(st.st_mode);
#endif
}

static bool path_exists(const char *path) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    wchar_t wpath[MCODE_PATH_MAX + 560];
    struct _stat64 st;
    if (!git_win32_u8_to_w(path, wpath, sizeof wpath / sizeof wpath[0])) return false;
    return _wstat64(wpath, &st) == 0;
#else
    struct stat st;
    return stat(path, &st) == 0;
#endif
}

void mcode_git_default_projects_dir(char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    char base[MCODE_PATH_MAX] = "";
    if (!app_settings_dir(base, sizeof base, NULL, false) || !base[0]) return;
#ifdef _WIN32
    int n = snprintf(out, cap, "%s\\projects", base);
#else
    int n = snprintf(out, cap, "%s/projects", base);
#endif
    if (n <= 0 || (size_t)n >= cap) out[0] = '\0';
}

void mcode_git_shorten_home_path(const char *path, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return;
    out[0] = '\0';
    if (!path || !path[0]) return;
    const char *home = mcode_home_dir();
    if (home && home[0]) {
        size_t hlen = strlen(home);
        while (hlen > 1 && (home[hlen - 1] == '/' || home[hlen - 1] == '\\')) --hlen;
        if (strncmp(path, home, hlen) == 0 &&
            (path[hlen] == '/' || path[hlen] == '\\' || path[hlen] == '\0')) {
            snprintf(out, out_cap, "~%s", path + hlen);
            return;
        }
    }
    snprintf(out, out_cap, "%s", path);
}

void mcode_git_repo_name_from_url(const char *url, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return;
    out[0] = '\0';
    if (!url || !url[0]) return;

    const char *start = url;
    while (*start && isspace((unsigned char)*start)) ++start;
    size_t len = strlen(start);
    while (len > 0 && (isspace((unsigned char)start[len - 1]) || start[len - 1] == '/')) --len;
    if (len == 0) return;

    const char *last_sep = NULL;
    for (size_t i = 0; i < len; ++i) {
        if (start[i] == '/' || start[i] == ':') last_sep = start + i + 1;
    }
    const char *name = last_sep ? last_sep : start;
    size_t nlen = (size_t)((start + len) - name);
    if (nlen >= 4 && memcmp(name + nlen - 4, ".git", 4) == 0) {
        nlen -= 4;
    }
    if (nlen == 0) return;
    if (nlen >= out_cap) nlen = out_cap - 1;
    memcpy(out, name, nlen);
    out[nlen] = '\0';
}

bool mcode_git_create_project_dir(const char *parent_dir, const char *folder_name,
                                  bool init_git, char *out_path, size_t out_cap,
                                  char *err, size_t err_cap) {
    if (out_path && out_cap) out_path[0] = '\0';
    if (err && err_cap) err[0] = '\0';

    if (!parent_dir || !parent_dir[0]) {
        if (err && err_cap) snprintf(err, err_cap, "Choose a location folder.");
        return false;
    }
    if (!folder_name || !folder_name[0]) {
        if (err && err_cap) snprintf(err, err_cap, "Enter a project name.");
        return false;
    }

    while (*folder_name && isspace((unsigned char)*folder_name)) ++folder_name;
    size_t flen = strlen(folder_name);
    while (flen > 0 && isspace((unsigned char)folder_name[flen - 1])) --flen;
    if (flen == 0 || flen >= MCODE_NAME_MAX) {
        if (err && err_cap) snprintf(err, err_cap, "Enter a valid project name.");
        return false;
    }

    char clean_name[MCODE_NAME_MAX];
    memcpy(clean_name, folder_name, flen);
    clean_name[flen] = '\0';

    if (strcmp(clean_name, ".") == 0 || strcmp(clean_name, "..") == 0 ||
        strchr(clean_name, '/') != NULL || strchr(clean_name, '\\') != NULL) {
        if (err && err_cap) snprintf(err, err_cap, "Project name cannot contain path separators.");
        return false;
    }

    while (*parent_dir && isspace((unsigned char)*parent_dir)) ++parent_dir;
    size_t plen_in = strlen(parent_dir);
    while (plen_in > 0 && isspace((unsigned char)parent_dir[plen_in - 1])) --plen_in;
    if (plen_in == 0 || plen_in >= MCODE_PATH_MAX) {
        if (err && err_cap) snprintf(err, err_cap, "Choose a location folder.");
        return false;
    }
    char clean_parent[MCODE_PATH_MAX];
    memcpy(clean_parent, parent_dir, plen_in);
    clean_parent[plen_in] = '\0';

    /* Expand leading ~/ in parent_dir */
    char base[MCODE_PATH_MAX];
    if (clean_parent[0] == '~' &&
        (clean_parent[1] == '/' || clean_parent[1] == '\\' || clean_parent[1] == '\0')) {
        const char *home = mcode_home_dir();
        if (!home || !home[0]) {
            if (err && err_cap) snprintf(err, err_cap, "Could not resolve home directory.");
            return false;
        }
        snprintf(base, sizeof base, "%s%s", home, clean_parent + 1);
    } else {
        snprintf(base, sizeof base, "%s", clean_parent);
    }
    size_t blen = strlen(base);
    while (blen > 1 && !(blen == 3 && base[1] == ':') &&
           (base[blen - 1] == '/' || base[blen - 1] == '\\')) {
        base[--blen] = '\0';
    }

    char full[MCODE_PATH_MAX];
    bool ends_sep = (blen > 0 && (base[blen - 1] == '/' || base[blen - 1] == '\\'));
#ifdef _WIN32
    const char *sep = ends_sep ? "" : "\\";
#else
    const char *sep = ends_sep ? "" : "/";
#endif
    int n = snprintf(full, sizeof full, "%s%s%s", base, sep, clean_name);
    if (n <= 0 || (size_t)n >= sizeof full) {
        if (err && err_cap) snprintf(err, err_cap, "Project path is too long.");
        return false;
    }

    if (path_exists(full)) {
        if (err && err_cap) {
            snprintf(err, err_cap, "Folder already exists: %s (use Open Folder instead).", clean_name);
        }
        return false;
    }

    if (!path_is_dir(base)) {
        if (!mcode_mkdir_p(base)) {
            if (err && err_cap) snprintf(err, err_cap, "Could not create parent folder.");
            return false;
        }
    }

#ifdef _WIN32
    if (_mkdir(full) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "Could not create folder: %s", strerror(errno));
        return false;
    }
#else
    if (mkdir(full, 0755) != 0) {
        if (err && err_cap) snprintf(err, err_cap, "Could not create folder: %s", strerror(errno));
        return false;
    }
#endif

    if (init_git) {
        char git_err[256] = "";
        if (!mcode_git_init_repo(full, git_err, sizeof git_err)) {
            app_log_warn("Created %s but git init failed: %s", full, git_err);
        }
    }

    if (out_path && out_cap) snprintf(out_path, out_cap, "%s", full);
    app_log_info("Created project folder %s (git=%s)", full, init_git ? "yes" : "no");
    return true;
}

static int compare_discovered_repos(const void *a, const void *b) {
    const mcode_discovered_repo *ra = (const mcode_discovered_repo *)a;
    const mcode_discovered_repo *rb = (const mcode_discovered_repo *)b;
    if (rb->mtime != ra->mtime) {
        return (rb->mtime > ra->mtime) ? 1 : -1;
    }
    const char *sa = ra->name;
    const char *sb = rb->name;
    while (*sa && *sb) {
        int ca = tolower((unsigned char)*sa);
        int cb = tolower((unsigned char)*sb);
        if (ca != cb) return ca - cb;
        ++sa;
        ++sb;
    }
    return tolower((unsigned char)*sa) - tolower((unsigned char)*sb);
}

int mcode_git_discover_repos(const char *extra_dir, mcode_discovered_repo *out, int max_count) {
    if (!out || max_count <= 0) return 0;
    char roots[10][MCODE_PATH_MAX];
    int root_count = 0;

    if (extra_dir && extra_dir[0] && path_is_dir(extra_dir)) {
        snprintf(roots[root_count++], sizeof roots[0], "%s", extra_dir);
    }

    const char *home = getenv("HOME");
#ifdef _WIN32
    if (!home || !home[0]) home = getenv("USERPROFILE");
#endif
    if (home && home[0]) {
        static const char *const k_dirs[] = {
            "Developer", "Projects", "projects", "Code", "code", "src", "workspace", "repos"
        };
        for (size_t i = 0; i < sizeof k_dirs / sizeof k_dirs[0] && root_count < 10; ++i) {
            char cand[MCODE_PATH_MAX];
            snprintf(cand, sizeof cand, "%s/%s", home, k_dirs[i]);
            if (!path_is_dir(cand)) continue;
            bool dup = false;
            for (int r = 0; r < root_count; ++r) {
                if (strcmp(roots[r], cand) == 0) { dup = true; break; }
            }
            if (!dup) snprintf(roots[root_count++], sizeof roots[0], "%s", cand);
        }
    }

    int cap = max_count * 4;
    if (cap < 128) cap = 128;
    mcode_discovered_repo *all = calloc((size_t)cap, sizeof *all);
    if (!all) return 0;

    int count = 0;
    for (int r = 0; r < root_count; ++r) {
#ifdef _WIN32
        char pattern[MCODE_PATH_MAX + 8];
        snprintf(pattern, sizeof pattern, "%s\\*", roots[r]);
        WIN32_FIND_DATAA fdata;
        HANDLE hfind = FindFirstFileA(pattern, &fdata);
        if (hfind == INVALID_HANDLE_VALUE) continue;
        do {
            if (fdata.cFileName[0] == '.') continue;
            if (!(fdata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            const char *ename = fdata.cFileName;
#else
        DIR *d = opendir(roots[r]);
        if (!d) continue;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            const char *ename = ent->d_name;
#endif
            char full[MCODE_PATH_MAX];
            int n = snprintf(full, sizeof full, "%s/%s", roots[r], ename);
            if (n <= 0 || (size_t)n >= sizeof full) continue;

            char git_marker[MCODE_PATH_MAX + 16];
            snprintf(git_marker, sizeof git_marker, "%s/.git", full);
            struct stat gst;
            if (stat(git_marker, &gst) != 0) continue;

            bool dup = false;
            for (int k = 0; k < count; ++k) {
                if (strcmp(all[k].path, full) == 0) { dup = true; break; }
            }
            if (dup) continue;

            if (count >= cap) {
                if (cap >= 1024) break;
                int ncap = cap * 2;
                mcode_discovered_repo *grown = realloc(all, (size_t)ncap * sizeof *all);
                if (!grown) break;
                all = grown;
                cap = ncap;
            }

            struct stat dst;
            int64_t mtime = (int64_t)gst.st_mtime;
            if (stat(full, &dst) == 0 && (int64_t)dst.st_mtime > mtime) {
                mtime = (int64_t)dst.st_mtime;
            }

            snprintf(all[count].name, sizeof all[count].name, "%s", ename);
            snprintf(all[count].path, sizeof all[count].path, "%s", full);
            all[count].mtime = mtime;
            ++count;
#ifdef _WIN32
        } while (FindNextFileA(hfind, &fdata));
        FindClose(hfind);
#else
        }
        closedir(d);
#endif
    }

    if (count > 1) {
        qsort(all, (size_t)count, sizeof all[0], compare_discovered_repos);
    }
    int ret = count < max_count ? count : max_count;
    if (ret > 0) {
        memcpy(out, all, (size_t)ret * sizeof out[0]);
    }
    free(all);
    return ret;
}

static int find_diff_file_staged(mcode_diff_file *files, int count, const char *path, bool staged) {
    for (int i = 0; i < count; ++i) {
        if (files[i].staged == staged && strcmp(files[i].path, path) == 0) return i;
    }
    return -1;
}

static void status_str_from_xy_char(char c, char out[4]) {
    if (c == 'D') strcpy(out, "D");
    else if (c == 'A') strcpy(out, "A");
    else if (c == 'R' || c == 'C') strcpy(out, "R");
    else strcpy(out, "M");
}

static bool append_diff_entry(mcode_diff_file **files_p, int *count_p, int *cap_p,
                              const char *path, size_t path_len,
                              const char *status, bool untracked,
                              bool staged, bool unstaged, bool conflicted) {
    if (*count_p >= *cap_p) {
        int ncap = (*cap_p) * 2;
        mcode_diff_file *grown = realloc(*files_p, (size_t)ncap * sizeof *grown);
        if (!grown) return false;
        *files_p = grown;
        *cap_p = ncap;
    }
    mcode_diff_file *df = &(*files_p)[*count_p];
    memset(df, 0, sizeof *df);
    memcpy(df->path, path, path_len);
    df->path[path_len] = '\0';
    snprintf(df->status, sizeof df->status, "%s", status);
    df->untracked = untracked;
    df->staged = staged;
    df->unstaged = unstaged;
    df->conflicted = conflicted;
    (*count_p)++;
    return true;
}

static void apply_numstat_output(char *numstat_out, mcode_diff_file *files, int count, bool staged) {
    if (!numstat_out) return;
    char *q = numstat_out;
    while (*q) {
        char *eol = strchr(q, '\n');
        if (eol) *eol = '\0';
        size_t len = strlen(q);
        if (len > 0 && q[len - 1] == '\r') q[--len] = '\0';
        char *t1 = strchr(q, '\t');
        char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
        if (t1 && t2) {
            *t1 = '\0';
            *t2 = '\0';
            const char *fpath = t2 + 1;
            int add = (q[0] == '-') ? 0 : atoi(q);
            int rem = (t1[1] == '-') ? 0 : atoi(t1 + 1);
            int idx = find_diff_file_staged(files, count, fpath, staged);
            if (idx >= 0) {
                files[idx].added = add;
                files[idx].removed = rem;
            }
        }
        if (!eol) break;
        q = eol + 1;
    }
}

static bool git_show_toplevel(const char *workdir, char *out, size_t cap);

static const char *git_effective_root(const char *workdir, const char *rel_path,
                                      char *top_buf, size_t top_cap) {
    if (!git_show_toplevel(workdir, top_buf, top_cap)) return workdir;
    if (rel_path && rel_path[0]) {
        char wd_full[MCODE_PATH_MAX + 512], top_full[MCODE_PATH_MAX + 512];
        int wn = snprintf(wd_full, sizeof wd_full, "%s/%s", workdir, rel_path);
        int tn = snprintf(top_full, sizeof top_full, "%s/%s", top_buf, rel_path);
        if (wn > 0 && (size_t)wn < sizeof wd_full &&
            tn > 0 && (size_t)tn < sizeof top_full &&
            !path_exists(top_full) && path_exists(wd_full)) {
            return workdir;
        }
    }
    return top_buf;
}

static bool git_has_head(const char *workdir) {
    const char *argv[] = { "git", "rev-parse", "--verify", "-q", "HEAD", NULL };
    int rc = -1;
    char *out = NULL;
    bool ok = mcode_proc_run_capture(argv, workdir, false, &rc, &out, NULL) && rc == 0;
    free(out);
    return ok;
}

static int count_file_lines(const char *workdir, const char *rel_path) {
    char full[MCODE_PATH_MAX + 512];
    snprintf(full, sizeof full, "%s/%s", workdir, rel_path);
#ifdef _WIN32
    FILE *f = git_fopen_u8(full, L"rb", "rb");
#else
    FILE *f = fopen(full, "rb");
#endif
    if (!f) return 0;
    int lines = 0;
    int last = 0;
    char buf[4096];
    size_t n = 0;
    size_t total = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        for (size_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') ++lines;
            last = (unsigned char)buf[i];
        }
        total += n;
        if (total > 512 * 1024) break;
    }
    fclose(f);
    if (total > 0 && last != '\n') ++lines;
    return lines;
}

bool mcode_git_list_changes(const char *workdir,
                            mcode_diff_file **out_files, int *out_count,
                            int *out_total_added, int *out_total_removed) {
    if (out_files) *out_files = NULL;
    if (out_count) *out_count = 0;
    if (out_total_added) *out_total_added = 0;
    if (out_total_removed) *out_total_removed = 0;
    if (!workdir || !workdir[0]) return false;

    const char *argv_status[] = {
        "git", "--no-optional-locks", "-c", "core.quotepath=false",
        "status", "--porcelain=v1", "-uall", NULL
    };
    int rc = -1;
    char *status_out = NULL;
    if (!mcode_proc_run_capture(argv_status, workdir, false, &rc, &status_out, NULL) || rc != 0 || !status_out) {
        free(status_out);
        return false;
    }

    int cap = 32;
    int count = 0;
    mcode_diff_file *files = calloc((size_t)cap, sizeof *files);
    if (!files) {
        free(status_out);
        return false;
    }

    char *p = status_out;
    while (*p) {
        char *eol = strchr(p, '\n');
        size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
        while (line_len > 0 && p[line_len - 1] == '\r') --line_len;
        if (line_len >= 4) {
            char x = p[0];
            char y = p[1];
            const char *path_start = p + 3;
            size_t path_len = line_len - 3;

            /* Handle rename "old -> new" */
            const char *arrow = NULL;
            for (size_t i = 0; i + 4 <= path_len; ++i) {
                if (memcmp(path_start + i, " -> ", 4) == 0) {
                    arrow = path_start + i + 4;
                    break;
                }
            }
            if (arrow) {
                path_len = (size_t)((path_start + path_len) - arrow);
                path_start = arrow;
            }
            /* Strip optional quotes */
            if (path_len >= 2 && path_start[0] == '"' && path_start[path_len - 1] == '"') {
                path_start++;
                path_len -= 2;
            }
            if (path_len > 0 && path_len < sizeof(files[0].path)) {
                bool is_conflict = (x == 'U' || y == 'U' ||
                                    (x == 'A' && y == 'A') ||
                                    (x == 'D' && y == 'D'));
                if (is_conflict) {
                    append_diff_entry(&files, &count, &cap, path_start, path_len,
                                      "C", false, false, true, true);
                } else if (x == '?' && y == '?') {
                    append_diff_entry(&files, &count, &cap, path_start, path_len,
                                      "?", true, false, true, false);
                } else if (x != '!' && y != '!') {
                    if (x != ' ' && x != '?') {
                        char st[4];
                        status_str_from_xy_char(x, st);
                        append_diff_entry(&files, &count, &cap, path_start, path_len,
                                          st, false, true, false, false);
                    }
                    if (y != ' ' && y != '?') {
                        char st[4];
                        status_str_from_xy_char(y, st);
                        append_diff_entry(&files, &count, &cap, path_start, path_len,
                                          st, false, false, true, false);
                    }
                }
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    free(status_out);

    /* Unstaged numstat (working tree vs index) */
    const char *argv_unstaged[] = { "git", "-c", "core.quotepath=false", "diff", "--numstat", NULL };
    char *unstaged_out = NULL;
    if (mcode_proc_run_capture(argv_unstaged, workdir, false, &rc, &unstaged_out, NULL) && rc == 0) {
        apply_numstat_output(unstaged_out, files, count, false);
    }
    free(unstaged_out);

    /* Staged numstat (index vs HEAD; works on unborn HEAD too) */
    const char *argv_staged[] = { "git", "-c", "core.quotepath=false", "diff", "--cached", "--numstat", NULL };
    char *staged_out = NULL;
    if (mcode_proc_run_capture(argv_staged, workdir, false, &rc, &staged_out, NULL) && rc == 0) {
        apply_numstat_output(staged_out, files, count, true);
    }
    free(staged_out);

    char top[MCODE_PATH_MAX] = "";
    const char *root = git_show_toplevel(workdir, top, sizeof top) ? top : workdir;

    int total_add = 0, total_rem = 0;
    for (int i = 0; i < count; ++i) {
        if (files[i].untracked && files[i].added == 0) {
            files[i].added = count_file_lines(root, files[i].path);
        }
        total_add += files[i].added;
        total_rem += files[i].removed;
    }

    if (out_files) *out_files = files;
    else free(files);
    if (out_count) *out_count = count;
    if (out_total_added) *out_total_added = total_add;
    if (out_total_removed) *out_total_removed = total_rem;
    return true;
}

static char *read_file_capped(const char *path, size_t max_bytes) {
#ifdef _WIN32
    FILE *f = git_fopen_u8(path, L"rb", "rb");
#else
    FILE *f = fopen(path, "rb");
#endif
    if (!f) return strdup("");
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) sz = 0;
    fseek(f, 0, SEEK_SET);
    size_t to_read = (size_t)sz;
    if (to_read > max_bytes) to_read = max_bytes;
    char *buf = malloc(to_read + 1);
    if (!buf) {
        fclose(f);
        return strdup("");
    }
    size_t n = fread(buf, 1, to_read, f);
    buf[n] = '\0';
    fclose(f);
    /* Guard binary files: replace embedded NULs */
    if (memchr(buf, '\0', n)) {
        free(buf);
        return strdup("[binary file]\n");
    }
    return buf;
}

static char *git_show_capped(const char *workdir, const char *spec, size_t max_bytes, bool *ok_out) {
    if (ok_out) *ok_out = false;
    const char *argv[] = { "git", "show", spec, NULL };
    int rc = -1;
    char *text = NULL;
    size_t len = 0;
    if (!mcode_proc_run_capture(argv, workdir, false, &rc, &text, &len) || rc != 0 || !text) {
        free(text);
        return NULL;
    }
    if (len > max_bytes) {
        text[max_bytes] = '\0';
        len = max_bytes;
    }
    if (memchr(text, '\0', len)) {
        free(text);
        if (ok_out) *ok_out = true;
        return strdup("[binary file]\n");
    }
    if (ok_out) *ok_out = true;
    return text;
}

bool mcode_git_load_file_diff(const char *workdir, const mcode_diff_file *file,
                              char **out_old, char **out_new) {
    if (out_old) *out_old = NULL;
    if (out_new) *out_new = NULL;
    if (!workdir || !file || !file->path[0]) return false;

    enum { MAX_DIFF_FILE_BYTES = 512 * 1024 };

    char top[MCODE_PATH_MAX] = "";
    const char *root = git_effective_root(workdir, file->path, top, sizeof top);

    char *old_text = NULL;
    char *new_text = NULL;
    char spec[600];

    if (file->staged) {
        /* Staged diff: HEAD vs Index */
        if (strcmp(file->status, "A") == 0) {
            old_text = strdup("");
        } else {
            snprintf(spec, sizeof spec, "HEAD:%s", file->path);
            old_text = git_show_capped(root, spec, MAX_DIFF_FILE_BYTES, NULL);
            if (!old_text) old_text = strdup("");
        }
        if (strcmp(file->status, "D") == 0) {
            new_text = strdup("");
        } else {
            snprintf(spec, sizeof spec, ":0:%s", file->path);
            new_text = git_show_capped(root, spec, MAX_DIFF_FILE_BYTES, NULL);
            if (!new_text) new_text = strdup("");
        }
    } else {
        /* Unstaged / untracked diff: Index (fallback HEAD) vs Working Tree */
        if (file->untracked) {
            old_text = strdup("");
        } else {
            snprintf(spec, sizeof spec, ":0:%s", file->path);
            old_text = git_show_capped(root, spec, MAX_DIFF_FILE_BYTES, NULL);
            if (!old_text) {
                snprintf(spec, sizeof spec, "HEAD:%s", file->path);
                old_text = git_show_capped(root, spec, MAX_DIFF_FILE_BYTES, NULL);
            }
            if (!old_text) old_text = strdup("");
        }
        if (strcmp(file->status, "D") == 0) {
            new_text = strdup("");
        } else if (!mcode_rel_path_is_safe(file->path)) {
            new_text = strdup("");
        } else {
            char full[MCODE_PATH_MAX + 512];
            snprintf(full, sizeof full, "%s/%s", root, file->path);
            new_text = read_file_capped(full, MAX_DIFF_FILE_BYTES);
        }
    }

    if (out_old) *out_old = old_text;
    else free(old_text);
    if (out_new) *out_new = new_text;
    else free(new_text);
    return true;
}

const char *mcode_lang_from_path(const char *path) {
    if (!path) return "text";
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (strcmp(base, "CMakeLists.txt") == 0) return "cmake";
    if (strcmp(base, "Makefile") == 0) return "make";

    const char *ext = strrchr(base, '.');
    if (!ext || !ext[1]) return "text";
    ext++;

    static const struct { const char *ext; const char *lang; } table[] = {
        { "c", "c" }, { "h", "c" },
        { "cc", "cpp" }, { "cpp", "cpp" }, { "cxx", "cpp" }, { "hpp", "cpp" }, { "m", "c" }, { "mm", "cpp" },
        { "js", "javascript" }, { "mjs", "javascript" }, { "cjs", "javascript" }, { "jsx", "javascript" },
        { "ts", "typescript" }, { "mts", "typescript" }, { "tsx", "tsx" },
        { "py", "python" }, { "rs", "rust" }, { "go", "go" }, { "zig", "zig" },
        { "swift", "swift" }, { "kt", "kotlin" }, { "java", "java" }, { "cs", "csharp" },
        { "rb", "ruby" }, { "php", "php" }, { "lua", "lua" }, { "ex", "elixir" }, { "exs", "elixir" },
        { "json", "json" }, { "yaml", "yaml" }, { "yml", "yaml" }, { "toml", "toml" },
        { "md", "markdown" }, { "html", "html" }, { "htm", "html" }, { "css", "css" },
        { "sql", "sql" }, { "sh", "bash" }, { "zsh", "bash" }, { "bash", "bash" },
        { "cmake", "cmake" }, { "proto", "proto" }, { "svelte", "svelte" }, { "astro", "astro" },
        { "graphql", "graphql" }, { "gql", "graphql" }, { "diff", "diff" }, { "patch", "diff" },
    };
    for (size_t i = 0; i < sizeof table / sizeof table[0]; ++i) {
        if (strcmp(ext, table[i].ext) == 0) return table[i].lang;
    }
    return "text";
}

static bool str_contains_icase(const char *haystack, const char *needle);

static bool git_config_has_key(const char *workdir, const char *key) {
    const char *argv[] = { "git", "config", "--get", key, NULL };
    int rc = -1;
    char *out = NULL;
    bool ok = mcode_proc_run_capture(argv, workdir, false, &rc, &out, NULL) && rc == 0 && out;
    if (ok) {
        trim_trailing(out);
        ok = (out[0] != '\0');
    }
    free(out);
    return ok;
}

static bool git_has_github_commit_fallback(void) {
    github_auth_lock();
    bool has = g_github_token[0] != '\0' ||
               (g_github_author_name[0] != '\0' && g_github_author_email[0] != '\0');
    github_auth_unlock();
    return has;
}

static bool git_commit_missing_identity(const char *out) {
    return out && (str_contains_icase(out, "author identity unknown") ||
                   str_contains_icase(out, "tell me who you are") ||
                   str_contains_icase(out, "unable to auto-detect email") ||
                   str_contains_icase(out, "auto-detection is disabled"));
}

static bool git_resolve_github_commit_identity(char *name_out, size_t name_cap,
                                               char *email_out, size_t email_cap) {
    if (mcode_git_get_github_identity(name_out, name_cap, email_out, email_cap) &&
        name_out[0] && email_out[0]) {
        return true;
    }
    char tok[APP_GITHUB_TOKEN_MAX] = "";
    if (!mcode_git_get_github_token(tok, sizeof tok)) return false;
    mcode_github_user u;
    memset(&u, 0, sizeof u);
    bool ok = mcode_github_api_get_user(tok, NULL, NULL, &u, NULL, NULL, 0);
    memset(tok, 0, sizeof tok);
    if (!ok || !u.login[0]) return false;

    const char *nm = u.name[0] ? u.name : u.login;
    char em[192] = "";
    if (u.email[0]) {
        snprintf(em, sizeof em, "%s", u.email);
    } else if (u.id > 0) {
        snprintf(em, sizeof em, "%lld+%s@users.noreply.github.com", (long long)u.id, u.login);
    } else {
        snprintf(em, sizeof em, "%s@users.noreply.github.com", u.login);
    }
    mcode_git_set_github_identity(nm, em);
    snprintf(name_out, name_cap, "%s", nm);
    snprintf(email_out, email_cap, "%s", em);
    return name_out[0] && email_out[0];
}

bool mcode_git_commit_staged(const char *workdir, const char *message,
                             char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0] || !message || !message[0]) {
        if (err && err_cap) snprintf(err, err_cap, "Commit message cannot be empty.");
        return false;
    }

    mcode_git_auth_env aenv;
    bool has_env = mcode_git_auth_env_build(&aenv, NULL, -1, true, false, true);
    const char *const *envp = has_env ? aenv.ptrs : NULL;

    /* Prevent git from silently auto-detecting user@host.local instead of using GitHub fallback */
    bool has_gh_fallback = git_has_github_commit_fallback();
    const char *argv_commit[8];
    int cn = 0;
    argv_commit[cn++] = "git";
    if (has_gh_fallback) {
        argv_commit[cn++] = "-c";
        argv_commit[cn++] = "user.useConfigOnly=true";
    }
    argv_commit[cn++] = "commit";
    argv_commit[cn++] = "-m";
    argv_commit[cn++] = message;
    argv_commit[cn] = NULL;
    int rc = -1;
    char *out = NULL;
    bool ran = mcode_proc_run_capture_env(argv_commit, workdir, envp, true, &rc, &out, NULL);

    if ((!ran || rc != 0) && has_gh_fallback && git_commit_missing_identity(out)) {
        char gh_name[128] = "", gh_email[192] = "";
        if (git_resolve_github_commit_identity(gh_name, sizeof gh_name, gh_email, sizeof gh_email)) {
            bool need_name = !git_config_has_key(workdir, "user.name");
            bool need_email = !git_config_has_key(workdir, "user.email");
            if ((need_name && gh_name[0]) || (need_email && gh_email[0])) {
                char c_name[160], c_email[224];
                const char *retry_argv[12];
                int n = 0;
                retry_argv[n++] = "git";
                if (need_name && gh_name[0]) {
                    snprintf(c_name, sizeof c_name, "user.name=%s", gh_name);
                    retry_argv[n++] = "-c";
                    retry_argv[n++] = c_name;
                }
                if (need_email && gh_email[0]) {
                    snprintf(c_email, sizeof c_email, "user.email=%s", gh_email);
                    retry_argv[n++] = "-c";
                    retry_argv[n++] = c_email;
                }
                retry_argv[n++] = "commit";
                retry_argv[n++] = "-m";
                retry_argv[n++] = message;
                retry_argv[n] = NULL;
                free(out);
                out = NULL;
                rc = -1;
                ran = mcode_proc_run_capture_env(retry_argv, workdir, envp, true, &rc, &out, NULL);
            }
        }
    }
    mcode_git_auth_env_free(&aenv);

    if (!ran || rc != 0) {
        if (err && err_cap) {
            if (out && out[0]) { trim_trailing(out); snprintf(err, err_cap, "%s", out); }
            else snprintf(err, err_cap, "git commit failed.");
        }
        free(out);
        return false;
    }
    free(out);
    return true;
}

bool mcode_git_commit_all(const char *workdir, const char *message,
                          char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0] || !message || !message[0]) {
        if (err && err_cap) snprintf(err, err_cap, "Commit message cannot be empty.");
        return false;
    }

    if (!mcode_git_stage_all(workdir, err, err_cap)) return false;
    return mcode_git_commit_staged(workdir, message, err, err_cap);
}

bool mcode_git_stage_file(const char *workdir, const char *rel_path,
                          char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0] || !rel_path || !rel_path[0]) return false;
    char top[MCODE_PATH_MAX] = "";
    const char *root = git_effective_root(workdir, rel_path, top, sizeof top);
    const char *argv[] = { "git", "add", "--", rel_path, NULL };
    int rc = -1;
    char *out = NULL;
    if (!mcode_proc_run_capture(argv, root, true, &rc, &out, NULL) || rc != 0) {
        if (err && err_cap) {
            if (out && out[0]) { trim_trailing(out); snprintf(err, err_cap, "%s", out); }
            else snprintf(err, err_cap, "git add failed.");
        }
        free(out);
        return false;
    }
    free(out);
    return true;
}

bool mcode_git_unstage_file(const char *workdir, const char *rel_path,
                            char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0] || !rel_path || !rel_path[0]) return false;
    char top[MCODE_PATH_MAX] = "";
    const char *root = git_effective_root(workdir, rel_path, top, sizeof top);
    const char *argv[] = { "git", "restore", "--staged", "--", rel_path, NULL };
    int rc = -1;
    char *out = NULL;
    if (mcode_proc_run_capture(argv, root, true, &rc, &out, NULL) && rc == 0) {
        free(out);
        return true;
    }
    free(out);
    out = NULL;
    /* Fallback: reset against HEAD for older git; only use rm --cached on unborn HEAD. */
    if (git_has_head(root)) {
        const char *argv_reset[] = { "git", "reset", "HEAD", "--", rel_path, NULL };
        if (mcode_proc_run_capture(argv_reset, root, true, &rc, &out, NULL) && rc == 0) {
            free(out);
            return true;
        }
    } else {
        const char *argv_fb[] = { "git", "rm", "--cached", "--", rel_path, NULL };
        if (mcode_proc_run_capture(argv_fb, root, true, &rc, &out, NULL) && rc == 0) {
            free(out);
            return true;
        }
    }
    if (err && err_cap) {
        if (out && out[0]) { trim_trailing(out); snprintf(err, err_cap, "%s", out); }
        else snprintf(err, err_cap, "Could not unstage file.");
    }
    free(out);
    return false;
}

bool mcode_git_stage_all(const char *workdir, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0]) return false;
    const char *argv[] = { "git", "add", "-A", NULL };
    int rc = -1;
    char *out = NULL;
    if (!mcode_proc_run_capture(argv, workdir, true, &rc, &out, NULL) || rc != 0) {
        if (err && err_cap) {
            if (out && out[0]) { trim_trailing(out); snprintf(err, err_cap, "%s", out); }
            else snprintf(err, err_cap, "git add -A failed.");
        }
        free(out);
        return false;
    }
    free(out);
    return true;
}

bool mcode_git_unstage_all(const char *workdir, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0]) return false;
    const char *argv[] = { "git", "reset", NULL };
    int rc = -1;
    char *out = NULL;
    if (mcode_proc_run_capture(argv, workdir, true, &rc, &out, NULL) && rc == 0) {
        free(out);
        return true;
    }
    if (!git_has_head(workdir)) {
        free(out);
        out = NULL;
        const char *argv_empty[] = { "git", "read-tree", "--empty", NULL };
        if (mcode_proc_run_capture(argv_empty, workdir, true, &rc, &out, NULL) && rc == 0) {
            free(out);
            return true;
        }
    }
    if (err && err_cap) {
        if (out && out[0]) { trim_trailing(out); snprintf(err, err_cap, "%s", out); }
        else snprintf(err, err_cap, "git reset failed.");
    }
    free(out);
    return false;
}

static void extract_git_error_line(const char *raw, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!raw || !raw[0]) return;

    const char *best_fatal = NULL;
    size_t best_fatal_len = 0;
    const char *best_error = NULL;
    size_t best_error_len = 0;
    const char *best_conflict = NULL;
    size_t best_conflict_len = 0;
    const char *best_reject = NULL;
    size_t best_reject_len = 0;
    const char *last_non_hint = NULL;
    size_t last_non_hint_len = 0;
    const char *first_non_empty = NULL;
    size_t first_non_empty_len = 0;

    const char *p = raw;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) {
            --len;
        }
        const char *s = p;
        while (len > 0 && (*s == ' ' || *s == '\t')) {
            ++s;
            --len;
        }
        if (len > 0) {
            if (!first_non_empty) {
                first_non_empty = s;
                first_non_empty_len = len;
            }
            if (!best_fatal && len >= 6 && strncmp(s, "fatal:", 6) == 0) {
                best_fatal = s;
                best_fatal_len = len;
            } else if (!best_conflict && len >= 8 && strncmp(s, "CONFLICT", 8) == 0) {
                best_conflict = s;
                best_conflict_len = len;
            } else if (!best_error && len >= 6 && strncmp(s, "error:", 6) == 0) {
                best_error = s;
                best_error_len = len;
            } else if (!best_reject && len >= 3 && strncmp(s, "! [", 3) == 0) {
                best_reject = s;
                best_reject_len = len;
            }
            if (!(len >= 5 && strncmp(s, "hint:", 5) == 0)) {
                last_non_hint = s;
                last_non_hint_len = len;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }

    const char *chosen = best_fatal ? best_fatal
                       : best_conflict ? best_conflict
                       : best_error ? best_error
                       : best_reject ? best_reject
                       : last_non_hint ? last_non_hint
                       : first_non_empty;
    size_t clen = best_fatal ? best_fatal_len
                : best_conflict ? best_conflict_len
                : best_error ? best_error_len
                : best_reject ? best_reject_len
                : last_non_hint ? last_non_hint_len
                : first_non_empty_len;
    if (!chosen || clen == 0) return;
    if (clen >= cap) clen = cap - 1;
    memcpy(out, chosen, clen);
    out[clen] = '\0';
}

bool mcode_git_discard_all(const char *workdir, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0]) return false;

    const char *argv_status[] = {
        "git", "--no-optional-locks", "-c", "core.quotepath=false",
        "status", "--porcelain=v1", "-uall", NULL
    };
    int rc = -1;
    char *status_out = NULL;
    if (!mcode_proc_run_capture(argv_status, workdir, true, &rc, &status_out, NULL) || rc != 0) {
        if (err && err_cap) {
            if (status_out && status_out[0]) extract_git_error_line(status_out, err, err_cap);
            if (!err[0]) snprintf(err, err_cap, "git status failed.");
        }
        free(status_out);
        return false;
    }

    bool has_tracked_unstaged = false;
    bool has_untracked = false;
    if (status_out) {
        const char *p = status_out;
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
            while (line_len > 0 && p[line_len - 1] == '\r') --line_len;
            if (line_len >= 4) {
                char x = p[0];
                char y = p[1];
                if (x == '?' && y == '?') {
                    has_untracked = true;
                } else if (x != '!' && y != '!' && y != ' ' && y != '?') {
                    has_tracked_unstaged = true;
                }
            }
            if (!eol) break;
            p = eol + 1;
        }
    }
    free(status_out);

    if (has_tracked_unstaged) {
        const char *argv_restore[] = { "git", "restore", "--worktree", "--", ":/", NULL };
        char *out = NULL;
        bool ok = (mcode_proc_run_capture(argv_restore, workdir, true, &rc, &out, NULL) && rc == 0);
        if (!ok) {
            free(out);
            out = NULL;
            /* Fallback for older git without `git restore` */
            const char *argv_co[] = { "git", "checkout", "--", ":/", NULL };
            ok = (mcode_proc_run_capture(argv_co, workdir, true, &rc, &out, NULL) && rc == 0);
        }
        if (!ok) {
            if (err && err_cap) {
                if (out && out[0]) extract_git_error_line(out, err, err_cap);
                if (!err[0]) snprintf(err, err_cap, "Could not discard tracked changes.");
            }
            free(out);
            return false;
        }
        free(out);
    }

    if (has_untracked) {
        const char *argv_clean[] = { "git", "clean", "-fd", "--", ":/", NULL };
        char *out = NULL;
        if (!mcode_proc_run_capture(argv_clean, workdir, true, &rc, &out, NULL) || rc != 0) {
            if (err && err_cap) {
                if (out && out[0]) extract_git_error_line(out, err, err_cap);
                if (!err[0]) snprintf(err, err_cap, "git clean -fd failed.");
            }
            free(out);
            return false;
        }
        free(out);
    }

    return true;
}

bool mcode_git_get_sync_status(const char *workdir, mcode_git_sync_status *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!workdir || !workdir[0]) return false;

    const char *argv[] = {
        "git", "--no-optional-locks", "status", "--porcelain=v2",
        "--branch", "--untracked-files=no", NULL
    };
    int rc = -1;
    char *text = NULL;
    if (!mcode_proc_run_capture(argv, workdir, false, &rc, &text, NULL) || rc != 0 || !text) {
        free(text);
        return false;
    }

    out->valid = true;

    const char *p = text;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) {
            --len;
        }
        if (len == 0 || p[0] != '#') {
            break;
        }
        if (len > 13 && strncmp(p, "# branch.oid ", 13) == 0) {
            const char *val = p + 13;
            size_t vlen = len - 13;
            if (vlen == 9 && strncmp(val, "(initial)", 9) == 0) {
                out->is_unborn = true;
            }
        } else if (len > 14 && strncmp(p, "# branch.head ", 14) == 0) {
            const char *val = p + 14;
            size_t vlen = len - 14;
            if (vlen == 10 && strncmp(val, "(detached)", 10) == 0) {
                out->is_detached = true;
            } else if (vlen > 0) {
                size_t copy = vlen < sizeof(out->branch) - 1 ? vlen : sizeof(out->branch) - 1;
                memcpy(out->branch, val, copy);
                out->branch[copy] = '\0';
            }
        } else if (len > 18 && strncmp(p, "# branch.upstream ", 18) == 0) {
            const char *val = p + 18;
            size_t vlen = len - 18;
            if (vlen > 0) {
                size_t copy = vlen < sizeof(out->upstream) - 1 ? vlen : sizeof(out->upstream) - 1;
                memcpy(out->upstream, val, copy);
                out->upstream[copy] = '\0';
            }
        } else if (len > 12 && strncmp(p, "# branch.ab ", 12) == 0) {
            char ab_buf[64];
            size_t vlen = len - 12;
            if (vlen >= sizeof ab_buf) vlen = sizeof ab_buf - 1;
            memcpy(ab_buf, p + 12, vlen);
            ab_buf[vlen] = '\0';
            int a = 0, b = 0;
            if (sscanf(ab_buf, "+%d -%d", &a, &b) == 2) {
                out->has_upstream = true;
                out->ahead = a > 0 ? a : 0;
                out->behind = b > 0 ? b : 0;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    free(text);

    if (out->upstream[0] && !out->has_upstream) {
        out->upstream_gone = true;
    }

    char upstream_remote[64] = "";
    if (out->upstream[0]) {
        const char *slash = strchr(out->upstream, '/');
        if (slash && slash > out->upstream) {
            size_t rlen = (size_t)(slash - out->upstream);
            if (rlen >= sizeof upstream_remote) rlen = sizeof upstream_remote - 1;
            memcpy(upstream_remote, out->upstream, rlen);
            upstream_remote[rlen] = '\0';
        }
    }

    if (out->has_upstream) {
        out->has_remote = true;
        snprintf(out->remote, sizeof out->remote, "%s",
                 upstream_remote[0] ? upstream_remote : "origin");
    } else {
        const char *argv_rem[] = { "git", "remote", NULL };
        char *rem_out = NULL;
        if (mcode_proc_run_capture(argv_rem, workdir, false, &rc, &rem_out, NULL) &&
            rc == 0 && rem_out) {
            char first[64] = "";
            bool found_origin = false;
            bool found_upstream_rem = false;
            const char *q = rem_out;
            while (*q) {
                const char *eol = strchr(q, '\n');
                size_t rlen = eol ? (size_t)(eol - q) : strlen(q);
                while (rlen > 0 && (q[rlen - 1] == '\r' || q[rlen - 1] == ' ' || q[rlen - 1] == '\t')) {
                    --rlen;
                }
                if (rlen > 0 && rlen < sizeof first) {
                    char cand[64];
                    memcpy(cand, q, rlen);
                    cand[rlen] = '\0';
                    if (!first[0]) snprintf(first, sizeof first, "%s", cand);
                    if (strcmp(cand, "origin") == 0) found_origin = true;
                    if (upstream_remote[0] && strcmp(cand, upstream_remote) == 0) {
                        found_upstream_rem = true;
                    }
                }
                if (!eol) break;
                q = eol + 1;
            }
            if (found_upstream_rem) {
                out->has_remote = true;
                snprintf(out->remote, sizeof out->remote, "%s", upstream_remote);
            } else if (found_origin) {
                out->has_remote = true;
                snprintf(out->remote, sizeof out->remote, "origin");
            } else if (first[0]) {
                out->has_remote = true;
                snprintf(out->remote, sizeof out->remote, "%s", first);
            }
        }
        free(rem_out);
    }

    return true;
}

static bool str_contains_icase(const char *haystack, const char *needle) {
    if (!haystack || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool git_output_is_transient_net_error(const char *out) {
    if (!out || !out[0]) return false;

    /* Never retry auth, permission, conflict, or remote rejection errors. */
    static const char *const k_permanent[] = {
        "authentication failed",
        "permission denied",
        "could not read username",
        "could not read password",
        "terminal prompts disabled",
        "repository not found",
        "requested url returned error: 401",
        "requested url returned error: 403",
        "requested url returned error: 404",
        "non-fast-forward",
        "fetch first",
        "merge conflict",
        "automatic merge failed",
        "conflict (",
        "local changes to the following files would be overwritten",
    };
    for (size_t i = 0; i < sizeof k_permanent / sizeof k_permanent[0]; ++i) {
        if (str_contains_icase(out, k_permanent[i])) return false;
    }

    static const char *const k_transient[] = {
        "connection reset by peer",
        "recv failure",
        "send failure",
        "ssl_read",
        "ssl_error_syscall",
        "openssl ssl_connect",
        "gnutls_handshake",
        "http/2 stream",
        "http2 framing layer",
        "empty reply from server",
        "unexpected eof",
        "unexpected disconnect",
        "early eof",
        "the remote end hung up unexpectedly",
        "rpc failed",
        "connection timed out",
        "operation timed out",
        "failed to connect to",
        "could not resolve host",
        "temporarily unavailable",
    };
    for (size_t i = 0; i < sizeof k_transient / sizeof k_transient[0]; ++i) {
        if (str_contains_icase(out, k_transient[i])) return true;
    }
    return false;
}

static bool git_output_suggests_http1_retry(const char *out) {
    if (!out || !out[0]) return false;
    return str_contains_icase(out, "unable to access 'http") ||
           str_contains_icase(out, "http/2") ||
           str_contains_icase(out, "http2") ||
           str_contains_icase(out, "rpc failed") ||
           str_contains_icase(out, "recv failure") ||
           str_contains_icase(out, "send failure") ||
           str_contains_icase(out, "ssl_read") ||
           str_contains_icase(out, "ssl_error_syscall") ||
           str_contains_icase(out, "connection reset by peer");
}

static size_t build_git_net_argv(const char *const *src, const char **dst, size_t dst_cap,
                                 bool reset_github_cred, bool force_http1) {
    if (!src || !dst || !src[0]) return 0;
    size_t src_len = 0;
    while (src[src_len]) ++src_len;
    size_t extra = (reset_github_cred ? 2 : 0) + (force_http1 ? 2 : 0);
    if (src_len + extra + 1 > dst_cap) return 0;
    size_t n = 0;
    dst[n++] = src[0];
    if (reset_github_cred) {
        dst[n++] = "-c";
        dst[n++] = "credential.https://github.com.helper=";
    }
    if (force_http1) {
        dst[n++] = "-c";
        dst[n++] = "http.version=HTTP/1.1";
    }
    for (size_t i = 1; i < src_len; ++i) {
        dst[n++] = src[i];
    }
    dst[n] = NULL;
    return n;
}

static bool git_output_is_ssh_auth_error(const char *out) {
    if (!out || !out[0]) return false;
    return str_contains_icase(out, "permission denied (publickey)") ||
           str_contains_icase(out, "host key verification failed") ||
           str_contains_icase(out, "could not read from remote repository");
}

static bool git_workdir_remote_is_github_ssh(const char *workdir, const char *remote) {
    if (!workdir || !workdir[0]) return false;
    const char *rem = (remote && git_arg_safe(remote)) ? remote : "origin";
    const char *argv[] = { "git", "remote", "get-url", "--", rem, NULL };
    int rc = -1;
    char *url = NULL;
    bool is_ssh = false;
    if (mcode_proc_run_capture(argv, workdir, false, &rc, &url, NULL) && rc == 0 && url) {
        trim_trailing(url);
        char slug[192] = "";
        if ((strncmp(url, "git@", 4) == 0 || strncmp(url, "ssh://", 6) == 0) &&
            mcode_github_extract_owner_repo(url, slug, sizeof slug)) {
            is_ssh = true;
        }
    }
    free(url);
    return is_ssh;
}

bool mcode_git_push(const char *workdir, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0]) return false;

    mcode_git_sync_status st;
    bool has_st = mcode_git_get_sync_status(workdir, &st);
    const char *remote = (has_st && git_arg_safe(st.remote)) ? st.remote : "origin";

    const char *argv_upstream[] = { "git", "push", NULL };
    const char *argv_publish[] = { "git", "push", "-u", "--", remote, "HEAD", NULL };
    const char *const *base_argv = (has_st && st.has_upstream) ? argv_upstream : argv_publish;

    char tok[APP_GITHUB_TOKEN_MAX] = "";
    bool has_tok = mcode_git_get_github_token(tok, sizeof tok);
    mcode_git_auth_env aenv;
    (void)mcode_git_auth_env_build(&aenv, tok, -1, true, false, false);

    const char *eff_argv[20];
    const char *const *argv = (has_tok && build_git_net_argv(base_argv, eff_argv, 20, true, false) > 0)
        ? eff_argv : base_argv;

    int rc = -1;
    char *out = NULL;
    bool ran = mcode_proc_run_capture_env(argv, workdir, aenv.count ? aenv.ptrs : NULL,
                                          true, &rc, &out, NULL);

    if (ran && rc != 0 && has_tok && git_output_is_ssh_auth_error(out) &&
        git_workdir_remote_is_github_ssh(workdir, remote)) {
        app_log_info("Retrying git push in %s via HTTPS using configured GitHub token", workdir);
        mcode_git_auth_env_free(&aenv);
        (void)mcode_git_auth_env_build(&aenv, tok, -1, true, true, false);
        free(out);
        out = NULL;
        rc = -1;
        ran = mcode_proc_run_capture_env(argv, workdir, aenv.count ? aenv.ptrs : NULL,
                                         true, &rc, &out, NULL);
    }

    if (ran && rc != 0 && git_output_is_transient_net_error(out)) {
        const char *retry_argv[20];
        bool use_http1 = git_output_suggests_http1_retry(out) &&
                         build_git_net_argv(base_argv, retry_argv, 20, has_tok, true) > 0;
        app_log_info("Retrying git push in %s after transient network error (attempt 2/2%s)",
                     workdir, use_http1 ? ", HTTP/1.1" : "");
        free(out);
        out = NULL;
        rc = -1;
        ran = mcode_proc_run_capture_env(use_http1 ? retry_argv : argv, workdir,
                                         aenv.count ? aenv.ptrs : NULL, true, &rc, &out, NULL);
    }

    mcode_git_auth_env_free(&aenv);
    memset(tok, 0, sizeof tok);

    if (!ran || rc != 0) {
        if (err && err_cap) {
            if (out && out[0]) {
                extract_git_error_line(out, err, err_cap);
            }
            if (!err[0]) snprintf(err, err_cap, "git push failed.");
        }
        free(out);
        return false;
    }
    free(out);
    return true;
}

struct mcode_git_op {
    mcode_git_op_kind kind;
    char workdir[MCODE_PATH_MAX];
    char remote[64];
    bool has_upstream;
    char commit_msg[512];
    bool staged_only;
    char github_token[APP_GITHUB_TOKEN_MAX];

    mcode_thread_handle thread;
    bool thread_started;
    mcode_mutex mu;
    mcode_cond done_cond;
    mcode_proc *active_proc;
    bool stop_requested;
    bool kill_requested;
    bool finished;
    bool ok;
    char message[256];
};

typedef struct {
    mcode_str buf;
    mcode_mutex mu;
    mcode_cond done_cond;
    bool done;
    int exit_code;
    bool killed;
} git_op_cmd_ctx;

static void git_op_cmd_on_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    (void)is_stderr;
    git_op_cmd_ctx *ctx = (git_op_cmd_ctx *)user;
    mcode_mutex_lock(&ctx->mu);
    if (ctx->buf.len < 64 * 1024) {
        size_t take = len;
        if (ctx->buf.len + take > 64 * 1024) take = 64 * 1024 - ctx->buf.len;
        mcode_str_append(&ctx->buf, data, take);
    }
    mcode_mutex_unlock(&ctx->mu);
}

static void git_op_cmd_on_exit(int exit_code, bool killed, void *user) {
    git_op_cmd_ctx *ctx = (git_op_cmd_ctx *)user;
    mcode_mutex_lock(&ctx->mu);
    ctx->exit_code = exit_code;
    ctx->killed = killed;
    ctx->done = true;
    mcode_cond_broadcast(&ctx->done_cond);
    mcode_mutex_unlock(&ctx->mu);
}

static bool git_op_run_cmd_env(mcode_git_op *op, const char *const *argv,
                               const char *const *env,
                               int *out_exit, char **out_buf) {
    if (out_exit) *out_exit = -1;
    if (out_buf) *out_buf = NULL;

    mcode_mutex_lock(&op->mu);
    bool cancelled = op->stop_requested || op->kill_requested;
    mcode_mutex_unlock(&op->mu);
    if (cancelled) return false;

    git_op_cmd_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    mcode_str_init(&ctx.buf);
    mcode_mutex_init(&ctx.mu);
    mcode_cond_init(&ctx.done_cond);
    ctx.exit_code = -1;

    mcode_proc *proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .cwd = op->workdir,
        .env = env,
        .merge_stderr = true,
        .on_bytes = git_op_cmd_on_bytes,
        .on_exit = git_op_cmd_on_exit,
        .user = &ctx,
    });
    if (!proc) {
        mcode_cond_destroy(&ctx.done_cond);
        mcode_mutex_destroy(&ctx.mu);
        mcode_str_free(&ctx.buf);
        return false;
    }

    mcode_mutex_lock(&op->mu);
    op->active_proc = proc;
    bool want_kill = op->kill_requested;
    bool want_stop = op->stop_requested;
    if (want_kill) {
        mcode_proc_kill(proc);
    } else if (want_stop) {
        mcode_proc_stop(proc);
    }
    mcode_mutex_unlock(&op->mu);

    mcode_mutex_lock(&ctx.mu);
    while (!ctx.done) {
        (void)mcode_cond_timedwait_ms(&ctx.done_cond, &ctx.mu, -1);
    }
    int rc = ctx.exit_code;
    bool killed = ctx.killed;
    mcode_mutex_unlock(&ctx.mu);

    mcode_mutex_lock(&op->mu);
    op->active_proc = NULL;
    mcode_mutex_unlock(&op->mu);

    mcode_proc_destroy_timeout(proc, 0);

    mcode_cond_destroy(&ctx.done_cond);
    mcode_mutex_destroy(&ctx.mu);

    if (out_exit) *out_exit = rc;
    if (out_buf) {
        if (ctx.buf.data) {
            *out_buf = ctx.buf.data;
            ctx.buf.data = NULL;
        } else {
            *out_buf = strdup("");
        }
    }
    mcode_str_free(&ctx.buf);
    return !killed;
}

static bool git_op_run_cmd(mcode_git_op *op, const char *const *argv,
                           int *out_exit, char **out_buf) {
    return git_op_run_cmd_env(op, argv, NULL, out_exit, out_buf);
}

static bool git_op_sleep_ms(mcode_git_op *op, int ms) {
    if (!op || ms <= 0) return true;
    mcode_mutex_lock(&op->mu);
    if (!op->stop_requested && !op->kill_requested) {
        (void)mcode_cond_timedwait_ms(&op->done_cond, &op->mu, ms);
    }
    bool cancelled = op->stop_requested || op->kill_requested;
    mcode_mutex_unlock(&op->mu);
    return !cancelled;
}

static bool git_op_run_net_cmd(mcode_git_op *op, const char *label,
                               const char *const *argv,
                               int *out_exit, char **out_buf) {
    static const int k_retry_delays_ms[2] = { 500, 1200 };
    bool has_tok = (op->github_token[0] != '\0');
    bool is_git = (argv && argv[0] && strcmp(argv[0], "git") == 0);
    bool rewrite_ssh = false;
    bool ssh_retried = false;

    mcode_git_auth_env aenv;
    (void)mcode_git_auth_env_build(&aenv, op->github_token, -1, true, false, false);

    const char *base_eff_argv[20];
    const char *retry_argv[20];
    const char *const *eff_argv = (is_git && has_tok && build_git_net_argv(argv, base_eff_argv, 20, true, false) > 0)
        ? base_eff_argv : argv;
    const char *const *cur_argv = eff_argv;
    int rc = -1;
    char *out = NULL;
    bool ran = false;

    for (int attempt = 0; attempt < 3; ++attempt) {
        free(out);
        out = NULL;
        rc = -1;
        ran = git_op_run_cmd_env(op, cur_argv, aenv.count ? aenv.ptrs : NULL, &rc, &out);
        if (!ran || rc == 0) break;

        if (!ssh_retried && has_tok && is_git && git_output_is_ssh_auth_error(out) &&
            git_workdir_remote_is_github_ssh(op->workdir, op->remote)) {
            ssh_retried = true;
            rewrite_ssh = true;
            app_log_info("Retrying %s in %s via HTTPS using configured GitHub token",
                         label ? label : "git", op->workdir);
            mcode_git_auth_env_free(&aenv);
            (void)mcode_git_auth_env_build(&aenv, op->github_token, -1, true, rewrite_ssh, false);
            --attempt;
            continue;
        }

        if (attempt >= 2 || !git_output_is_transient_net_error(out)) break;

        bool use_http1 = (is_git &&
                          git_output_suggests_http1_retry(out) &&
                          build_git_net_argv(argv, retry_argv, 20, has_tok, true) > 0);
        app_log_info("Retrying %s in %s after transient network error (attempt %d/3%s)",
                     label ? label : "git", op->workdir, attempt + 2,
                     use_http1 ? ", HTTP/1.1" : "");
        if (!git_op_sleep_ms(op, k_retry_delays_ms[attempt])) {
            ran = false;
            break;
        }
        cur_argv = use_http1 ? retry_argv : eff_argv;
    }

    mcode_git_auth_env_free(&aenv);

    if (out_exit) *out_exit = rc;
    if (out_buf) {
        *out_buf = out;
    } else {
        free(out);
    }
    return ran;
}

static bool git_op_rev_parse(mcode_git_op *op, const char *rev, char *out_oid, size_t cap) {
    if (!out_oid || cap == 0) return false;
    out_oid[0] = '\0';
    if (!op || !rev || !rev[0]) return false;

    const char *argv[] = { "git", "rev-parse", "--verify", "-q", rev, NULL };
    int rc = -1;
    char *out = NULL;
    bool ran = git_op_run_cmd(op, argv, &rc, &out);
    bool ok = false;
    if (ran && rc == 0 && out) {
        const char *s = out;
        while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
        size_t len = 0;
        while (s[len] && s[len] != '\r' && s[len] != '\n' && s[len] != ' ' && s[len] != '\t') {
            ++len;
        }
        bool hex_ok = (len >= 40 && len <= 64 && len < cap);
        for (size_t i = 0; hex_ok && i < len; ++i) {
            if (!isxdigit((unsigned char)s[i])) hex_ok = false;
        }
        if (hex_ok) {
            memcpy(out_oid, s, len);
            out_oid[len] = '\0';
            ok = true;
        }
    }
    free(out);
    return ok;
}

static int git_op_rev_list_count(mcode_git_op *op, const char *from_oid, const char *to_oid) {
    if (!op || !from_oid || !from_oid[0] || !to_oid || !to_oid[0]) return -1;
    if (strcmp(from_oid, to_oid) == 0) return 0;

    char range[160];
    snprintf(range, sizeof range, "%s..%s", from_oid, to_oid);
    const char *argv[] = { "git", "rev-list", "--count", range, NULL };
    int rc = -1;
    char *out = NULL;
    bool ran = git_op_run_cmd(op, argv, &rc, &out);
    int count = -1;
    if (ran && rc == 0 && out) {
        const char *s = out;
        while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
        char *end = NULL;
        long v = strtol(s, &end, 10);
        if (end && end > s && v >= 0 && v <= INT_MAX) {
            while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
            if (*end == '\0') count = (int)v;
        }
    }
    free(out);
    return count;
}

static int git_op_count_pulled(mcode_git_op *op, const char *head_before,
                               const char *head_after, const char *up_after,
                               bool *out_changed) {
    bool changed = false;
    if (head_before[0] && head_after[0]) {
        changed = (strcmp(head_before, head_after) != 0);
    } else if (!head_before[0] && head_after[0]) {
        changed = true;
    }
    if (out_changed) *out_changed = changed;
    if (!changed || !head_before[0]) return 0;

    if (up_after && up_after[0]) {
        int n = git_op_rev_list_count(op, head_before, up_after);
        if (n > 0) return n;
    }
    int n = git_op_rev_list_count(op, head_before, head_after);
    return n > 0 ? n : 0;
}

static int git_op_count_pushed(mcode_git_op *op, const char *up_before,
                               const char *up_after, int expected_ahead,
                               bool *out_changed) {
    bool changed = false;
    int count = 0;
    if (up_before[0] && up_after[0]) {
        if (strcmp(up_before, up_after) != 0) {
            changed = true;
            int n = git_op_rev_list_count(op, up_before, up_after);
            if (n > 0) count = n;
            else if (expected_ahead > 0) count = expected_ahead;
        }
    } else if (expected_ahead > 0) {
        changed = true;
        count = expected_ahead;
    }
    if (out_changed) *out_changed = changed;
    return count;
}

static const char *git_op_short_ref(const char *ref) {
    return (ref && ref[0] && strlen(ref) <= 48) ? ref : NULL;
}

static void git_op_format_published(const char *branch, const char *remote,
                                    char *out, size_t cap) {
    const char *br = git_op_short_ref(branch);
    const char *rem = git_op_short_ref(remote);
    if (br && rem && strlen(br) + strlen(rem) <= 56) {
        snprintf(out, cap, "Published branch %s to %s.", br, rem);
    } else if (rem) {
        snprintf(out, cap, "Branch published to %s.", rem);
    } else {
        snprintf(out, cap, "Branch published.");
    }
}

static void git_op_format_pulled(int pulled, bool changed, const char *upstream,
                                 char *out, size_t cap) {
    const char *up = git_op_short_ref(upstream);
    if (pulled > 0) {
        if (up) {
            snprintf(out, cap, "Updated: pulled %d %s from %s.",
                     pulled, pulled == 1 ? "commit" : "commits", up);
        } else {
            snprintf(out, cap, "Updated: pulled %d %s.",
                     pulled, pulled == 1 ? "commit" : "commits");
        }
    } else if (changed) {
        if (up) snprintf(out, cap, "Updated from %s.", up);
        else snprintf(out, cap, "Updated to latest changes.");
    } else {
        snprintf(out, cap, "Already up to date.");
    }
}

static void git_op_format_pushed(int pushed, bool changed, const char *upstream,
                                 char *out, size_t cap) {
    const char *up = git_op_short_ref(upstream);
    if (pushed > 0) {
        if (up) {
            snprintf(out, cap, "Pushed %d %s to %s.",
                     pushed, pushed == 1 ? "commit" : "commits", up);
        } else {
            snprintf(out, cap, "Pushed %d %s.",
                     pushed, pushed == 1 ? "commit" : "commits");
        }
    } else if (changed) {
        if (up) snprintf(out, cap, "Pushed changes to %s.", up);
        else snprintf(out, cap, "Branch pushed.");
    } else {
        snprintf(out, cap, "Already up to date.");
    }
}

static void *git_op_worker_main(void *arg) {
    mcode_git_op *op = (mcode_git_op *)arg;
    const char *remote = op->remote[0] ? op->remote : "origin";
    bool ok = false;
    char msg[256] = "";

    int rc = -1;
    char *out = NULL;

    if (op->kind == MCODE_GIT_OP_COMMIT) {
        ok = op->staged_only
            ? mcode_git_commit_staged(op->workdir, op->commit_msg, msg, sizeof msg)
            : mcode_git_commit_all(op->workdir, op->commit_msg, msg, sizeof msg);
        if (ok) {
            snprintf(msg, sizeof msg, "Changes committed.");
        } else {
            if (!msg[0]) snprintf(msg, sizeof msg, "Commit failed.");
            app_log_warn("git commit failed in %s: %s", op->workdir, msg);
        }
    } else if (op->kind == MCODE_GIT_OP_FETCH) {
        char up_before[80] = "";
        git_op_rev_parse(op, "@{u}", up_before, sizeof up_before);

        const char *argv[] = { "git", "fetch", NULL };
        if (git_op_run_net_cmd(op, "git fetch", argv, &rc, &out) && rc == 0) {
            ok = true;
            mcode_git_sync_status st;
            bool has_st = mcode_git_get_sync_status(op->workdir, &st);
            if (has_st && st.has_upstream) {
                const char *up = git_op_short_ref(st.upstream);
                if (st.behind > 0) {
                    if (up) {
                        snprintf(msg, sizeof msg, "Fetched: %d %s to pull from %s.",
                                 st.behind, st.behind == 1 ? "commit" : "commits", up);
                    } else {
                        snprintf(msg, sizeof msg, "Fetched: %d %s to pull.",
                                 st.behind, st.behind == 1 ? "commit" : "commits");
                    }
                } else if (st.ahead > 0) {
                    snprintf(msg, sizeof msg, "Fetched: up to date with remote (%d %s to push).",
                             st.ahead, st.ahead == 1 ? "commit" : "commits");
                } else {
                    char up_after[80] = "";
                    git_op_rev_parse(op, "@{u}", up_after, sizeof up_after);
                    if (up_before[0] && up_after[0] && strcmp(up_before, up_after) != 0) {
                        snprintf(msg, sizeof msg, "Fetched latest changes.");
                    } else {
                        snprintf(msg, sizeof msg, "Fetched: already up to date.");
                    }
                }
            } else {
                snprintf(msg, sizeof msg, "Fetched latest changes.");
            }
        } else {
            extract_git_error_line(out, msg, sizeof msg);
            if (!msg[0]) snprintf(msg, sizeof msg, "git fetch failed.");
            if (out && out[0]) app_log_warn("git fetch failed in %s: %s", op->workdir, out);
        }
        free(out);
    } else if (op->kind == MCODE_GIT_OP_PULL) {
        char head_before[80] = "";
        git_op_rev_parse(op, "HEAD", head_before, sizeof head_before);

        const char *argv[] = { "git", "pull", "--no-edit", NULL };
        if (git_op_run_net_cmd(op, "git pull", argv, &rc, &out) && rc == 0) {
            ok = true;
            char head_after[80] = "";
            char up_after[80] = "";
            git_op_rev_parse(op, "HEAD", head_after, sizeof head_after);
            git_op_rev_parse(op, "@{u}", up_after, sizeof up_after);
            bool pull_changed = false;
            int pulled = git_op_count_pulled(op, head_before, head_after, up_after, &pull_changed);
            mcode_git_sync_status st;
            bool has_st = mcode_git_get_sync_status(op->workdir, &st);
            git_op_format_pulled(pulled, pull_changed, has_st ? st.upstream : NULL, msg, sizeof msg);
        } else {
            extract_git_error_line(out, msg, sizeof msg);
            if (!msg[0]) snprintf(msg, sizeof msg, "git pull failed.");
            if (out && out[0]) app_log_warn("git pull failed in %s: %s", op->workdir, out);
        }
        free(out);
    } else if (op->kind == MCODE_GIT_OP_PUBLISH) {
        const char *pub_rem = git_arg_safe(remote) ? remote : "origin";
        const char *argv[] = { "git", "push", "-u", "--", pub_rem, "HEAD", NULL };
        if (git_op_run_net_cmd(op, "git push -u", argv, &rc, &out) && rc == 0) {
            ok = true;
            mcode_git_sync_status st;
            bool has_st = mcode_git_get_sync_status(op->workdir, &st);
            git_op_format_published(has_st ? st.branch : NULL,
                                    (has_st && st.remote[0]) ? st.remote : pub_rem,
                                    msg, sizeof msg);
        } else {
            extract_git_error_line(out, msg, sizeof msg);
            if (!msg[0]) snprintf(msg, sizeof msg, "Publish branch failed.");
            if (out && out[0]) app_log_warn("git push -u failed in %s: %s", op->workdir, out);
        }
        free(out);
    } else if (op->kind == MCODE_GIT_OP_PUSH) {
        mcode_git_sync_status st_before;
        bool has_st_before = mcode_git_get_sync_status(op->workdir, &st_before);
        char up_before[80] = "";
        if (op->has_upstream) {
            git_op_rev_parse(op, "@{u}", up_before, sizeof up_before);
        }

        const char *pub_rem = git_arg_safe(remote) ? remote : "origin";
        bool ran = false;
        if (op->has_upstream) {
            const char *argv[] = { "git", "push", NULL };
            ran = git_op_run_net_cmd(op, "git push", argv, &rc, &out);
        } else {
            const char *argv[] = { "git", "push", "-u", "--", pub_rem, "HEAD", NULL };
            ran = git_op_run_net_cmd(op, "git push -u", argv, &rc, &out);
        }
        if (ran && rc == 0) {
            ok = true;
            mcode_git_sync_status st_after;
            bool has_st_after = mcode_git_get_sync_status(op->workdir, &st_after);
            if (!op->has_upstream) {
                const char *br = (has_st_after && st_after.branch[0]) ? st_after.branch
                               : (has_st_before ? st_before.branch : NULL);
                const char *rem = (has_st_after && st_after.remote[0]) ? st_after.remote : pub_rem;
                git_op_format_published(br, rem, msg, sizeof msg);
            } else {
                char up_after[80] = "";
                git_op_rev_parse(op, "@{u}", up_after, sizeof up_after);
                bool push_changed = false;
                int expected_ahead = (has_st_before && st_before.has_upstream) ? st_before.ahead : 0;
                int pushed = git_op_count_pushed(op, up_before, up_after, expected_ahead, &push_changed);
                const char *up_name = (has_st_after && st_after.upstream[0]) ? st_after.upstream
                                    : (has_st_before ? st_before.upstream : NULL);
                git_op_format_pushed(pushed, push_changed, up_name, msg, sizeof msg);
            }
        } else {
            extract_git_error_line(out, msg, sizeof msg);
            if (!msg[0]) snprintf(msg, sizeof msg, "git push failed.");
            if (out && out[0]) app_log_warn("git push failed in %s: %s", op->workdir, out);
        }
        free(out);
    } else if (op->kind == MCODE_GIT_OP_SYNC) {
        char head_before[80] = "";
        git_op_rev_parse(op, "HEAD", head_before, sizeof head_before);

        const char *argv_pull[] = { "git", "pull", "--no-edit", NULL };
        if (!git_op_run_net_cmd(op, "git sync pull", argv_pull, &rc, &out) || rc != 0) {
            extract_git_error_line(out, msg, sizeof msg);
            if (!msg[0]) snprintf(msg, sizeof msg, "Sync failed during pull.");
            if (out && out[0]) app_log_warn("git sync pull failed in %s: %s", op->workdir, out);
            free(out);
        } else {
            free(out);
            out = NULL;

            char head_after_pull[80] = "";
            char up_after_pull[80] = "";
            git_op_rev_parse(op, "HEAD", head_after_pull, sizeof head_after_pull);
            git_op_rev_parse(op, "@{u}", up_after_pull, sizeof up_after_pull);
            bool pull_changed = false;
            int pulled = git_op_count_pulled(op, head_before, head_after_pull,
                                             up_after_pull, &pull_changed);

            mcode_git_sync_status st;
            bool has_st = mcode_git_get_sync_status(op->workdir, &st);
            if (has_st && st.has_upstream && st.ahead == 0) {
                ok = true;
                git_op_format_pulled(pulled, pull_changed, st.upstream, msg, sizeof msg);
            } else {
                bool did_publish = (has_st && !st.has_upstream);
                const char *push_rem = (has_st && git_arg_safe(st.remote)) ? st.remote
                                     : (git_arg_safe(remote) ? remote : "origin");
                bool ran = false;
                if (!did_publish) {
                    const char *argv_push[] = { "git", "push", NULL };
                    ran = git_op_run_net_cmd(op, "git sync push", argv_push, &rc, &out);
                } else {
                    const char *argv_push[] = { "git", "push", "-u", "--", push_rem, "HEAD", NULL };
                    ran = git_op_run_net_cmd(op, "git sync push", argv_push, &rc, &out);
                }
                if (ran && rc == 0) {
                    ok = true;
                    mcode_git_sync_status st_after;
                    bool has_st_after = mcode_git_get_sync_status(op->workdir, &st_after);
                    if (did_publish) {
                        if (pulled > 0) {
                            snprintf(msg, sizeof msg, "Pulled %d %s and published branch.",
                                     pulled, pulled == 1 ? "commit" : "commits");
                        } else {
                            const char *br = (has_st_after && st_after.branch[0]) ? st_after.branch
                                           : st.branch;
                            const char *rem = (has_st_after && st_after.remote[0]) ? st_after.remote
                                            : push_rem;
                            git_op_format_published(br, rem, msg, sizeof msg);
                        }
                    } else {
                        char up_after_push[80] = "";
                        git_op_rev_parse(op, "@{u}", up_after_push, sizeof up_after_push);
                        bool push_changed = false;
                        int expected_ahead = (has_st && st.has_upstream) ? st.ahead : 0;
                        int pushed = git_op_count_pushed(op, up_after_pull, up_after_push,
                                                         expected_ahead, &push_changed);
                        const char *up_name = (has_st_after && st_after.upstream[0]) ? st_after.upstream
                                            : (has_st ? st.upstream : NULL);
                        if ((pulled > 0 || pull_changed) && (pushed > 0 || push_changed)) {
                            if (pulled > 0 && pushed > 0) {
                                snprintf(msg, sizeof msg, "Synced: pulled %d %s and pushed %d %s.",
                                         pulled, pulled == 1 ? "commit" : "commits",
                                         pushed, pushed == 1 ? "commit" : "commits");
                            } else if (pulled > 0) {
                                snprintf(msg, sizeof msg, "Synced: pulled %d %s and pushed changes.",
                                         pulled, pulled == 1 ? "commit" : "commits");
                            } else if (pushed > 0) {
                                snprintf(msg, sizeof msg, "Updated and pushed %d %s.",
                                         pushed, pushed == 1 ? "commit" : "commits");
                            } else {
                                snprintf(msg, sizeof msg, "Changes synced.");
                            }
                        } else if (pushed > 0 || push_changed) {
                            git_op_format_pushed(pushed, push_changed, up_name, msg, sizeof msg);
                        } else {
                            git_op_format_pulled(pulled, pull_changed, up_name, msg, sizeof msg);
                        }
                    }
                } else {
                    char push_err[200] = "";
                    extract_git_error_line(out, push_err, sizeof push_err);
                    if (pulled > 0) {
                        if (push_err[0]) {
                            snprintf(msg, sizeof msg, "Pulled %d %s, push failed: %s",
                                     pulled, pulled == 1 ? "commit" : "commits", push_err);
                        } else {
                            snprintf(msg, sizeof msg, "Pulled %d %s, push failed.",
                                     pulled, pulled == 1 ? "commit" : "commits");
                        }
                    } else if (pull_changed) {
                        if (push_err[0]) {
                            snprintf(msg, sizeof msg, "Updated, push failed: %s", push_err);
                        } else {
                            snprintf(msg, sizeof msg, "Updated, push failed.");
                        }
                    } else {
                        snprintf(msg, sizeof msg, "%s",
                                 push_err[0] ? push_err : "Sync failed during push.");
                    }
                    if (out && out[0]) app_log_warn("git sync push failed in %s: %s", op->workdir, out);
                }
                free(out);
            }
        }
    }

    mcode_mutex_lock(&op->mu);
    op->ok = ok;
    snprintf(op->message, sizeof op->message, "%s", msg);
    op->finished = true;
    mcode_cond_broadcast(&op->done_cond);
    mcode_mutex_unlock(&op->mu);
    return NULL;
}

mcode_git_op *mcode_git_op_start(mcode_git_op_kind kind, const char *workdir,
                                 const char *remote, bool has_upstream) {
    if (kind == MCODE_GIT_OP_NONE || kind == MCODE_GIT_OP_COMMIT ||
        !workdir || !workdir[0]) return NULL;
    mcode_git_op *op = calloc(1, sizeof *op);
    if (!op) return NULL;
    op->kind = kind;
    snprintf(op->workdir, sizeof op->workdir, "%s", workdir);
    snprintf(op->remote, sizeof op->remote, "%s",
             (remote && remote[0]) ? remote : "origin");
    op->has_upstream = has_upstream;
    (void)mcode_git_get_github_token(op->github_token, sizeof op->github_token);
    mcode_mutex_init(&op->mu);
    mcode_cond_init(&op->done_cond);

    if (!mcode_thread_create(&op->thread, git_op_worker_main, op)) {
        mcode_cond_destroy(&op->done_cond);
        mcode_mutex_destroy(&op->mu);
        free(op);
        return NULL;
    }
    op->thread_started = true;
    return op;
}

mcode_git_op *mcode_git_op_start_commit(const char *workdir, const char *message,
                                        bool staged_only) {
    if (!workdir || !workdir[0] || !message || !message[0]) return NULL;
    mcode_git_op *op = calloc(1, sizeof *op);
    if (!op) return NULL;
    op->kind = MCODE_GIT_OP_COMMIT;
    snprintf(op->workdir, sizeof op->workdir, "%s", workdir);
    snprintf(op->commit_msg, sizeof op->commit_msg, "%s", message);
    op->staged_only = staged_only;
    mcode_mutex_init(&op->mu);
    mcode_cond_init(&op->done_cond);

    if (!mcode_thread_create(&op->thread, git_op_worker_main, op)) {
        mcode_cond_destroy(&op->done_cond);
        mcode_mutex_destroy(&op->mu);
        free(op);
        return NULL;
    }
    op->thread_started = true;
    return op;
}

bool mcode_git_op_poll(mcode_git_op *op, bool *ok_out, char *msg_out, size_t msg_cap) {
    if (ok_out) *ok_out = false;
    if (msg_out && msg_cap > 0) msg_out[0] = '\0';
    if (!op) return true;

    mcode_mutex_lock(&op->mu);
    bool done = op->finished;
    if (done) {
        if (ok_out) *ok_out = op->ok;
        if (msg_out && msg_cap > 0) snprintf(msg_out, msg_cap, "%s", op->message);
    }
    mcode_mutex_unlock(&op->mu);
    return done;
}

void mcode_git_op_stop(mcode_git_op *op) {
    if (!op) return;
    mcode_mutex_lock(&op->mu);
    op->stop_requested = true;
    if (op->active_proc) mcode_proc_stop(op->active_proc);
    mcode_cond_broadcast(&op->done_cond);
    mcode_mutex_unlock(&op->mu);
}

static void mcode_git_op_kill(mcode_git_op *op) {
    if (!op) return;
    mcode_mutex_lock(&op->mu);
    op->stop_requested = true;
    op->kill_requested = true;
    if (op->active_proc) mcode_proc_kill(op->active_proc);
    mcode_cond_broadcast(&op->done_cond);
    mcode_mutex_unlock(&op->mu);
}

void mcode_git_op_destroy_timeout(mcode_git_op *op, int grace_ms) {
    if (!op) return;
    mcode_mutex_lock(&op->mu);
    bool done = op->finished;
    mcode_mutex_unlock(&op->mu);

    if (!done) {
        if (grace_ms > 0) {
            mcode_git_op_stop(op);
            mcode_mutex_lock(&op->mu);
            if (!op->finished) {
                (void)mcode_cond_timedwait_ms(&op->done_cond, &op->mu, grace_ms);
            }
            done = op->finished;
            mcode_mutex_unlock(&op->mu);
        }
        if (!done) {
            mcode_git_op_kill(op);
        }
    }
    if (op->thread_started) {
        mcode_thread_join(op->thread);
        op->thread_started = false;
    }
    mcode_cond_destroy(&op->done_cond);
    mcode_mutex_destroy(&op->mu);
    memset(op->github_token, 0, sizeof op->github_token);
    free(op);
}

void mcode_git_op_destroy(mcode_git_op *op) {
    mcode_git_op_destroy_timeout(op, 150);
}

mcode_git_op_kind mcode_git_op_kind_of(const mcode_git_op *op) {
    return op ? op->kind : MCODE_GIT_OP_NONE;
}

const char *mcode_git_op_workdir(const mcode_git_op *op) {
    return op ? op->workdir : "";
}

static void url_encode_append(mcode_str *s, const char *text) {
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)text; p && *p; ++p) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            char c = (char)*p;
            mcode_str_append(s, &c, 1);
        } else {
            char enc[3] = { '%', hex[*p >> 4], hex[*p & 0xF] };
            mcode_str_append(s, enc, 3);
        }
    }
}

bool mcode_git_build_pr_url(const char *remote_url, const char *base_branch,
                            const char *head_branch, const char *title,
                            char *url_out, size_t url_cap) {
    if (url_out && url_cap) url_out[0] = '\0';
    if (!remote_url || !remote_url[0] || !head_branch || !head_branch[0]) return false;

    char https_base[512] = "";
    if (strncmp(remote_url, "git@", 4) == 0) {
        const char *colon = strchr(remote_url + 4, ':');
        if (!colon) return false;
        snprintf(https_base, sizeof https_base, "https://%.*s/%s",
                 (int)(colon - (remote_url + 4)), remote_url + 4, colon + 1);
    } else if (strncmp(remote_url, "https://", 8) == 0 || strncmp(remote_url, "http://", 7) == 0) {
        snprintf(https_base, sizeof https_base, "%s", remote_url);
    } else {
        return false;
    }

    size_t len = strlen(https_base);
    if (len >= 4 && strcmp(https_base + len - 4, ".git") == 0) https_base[len - 4] = '\0';
    while (strlen(https_base) > 0 && https_base[strlen(https_base) - 1] == '/') {
        https_base[strlen(https_base) - 1] = '\0';
    }

    mcode_str u;
    mcode_str_init(&u);
    mcode_str_append_cstr(&u, https_base);
    mcode_str_append_cstr(&u, "/compare/");
    if (base_branch && base_branch[0] && strcmp(base_branch, head_branch) != 0) {
        url_encode_append(&u, base_branch);
        mcode_str_append_cstr(&u, "...");
    }
    url_encode_append(&u, head_branch);
    mcode_str_append_cstr(&u, "?expand=1");
    if (title && title[0]) {
        mcode_str_append_cstr(&u, "&title=");
        url_encode_append(&u, title);
    }

    bool ok = u.len > 0 && u.len < url_cap;
    if (ok && url_out) snprintf(url_out, url_cap, "%s", mcode_str_cstr(&u));
    mcode_str_free(&u);
    return ok;
}

static bool git_detect_default_base_branch(const char *workdir, const char *remote_name,
                                           const char *gh_slug, const char *token,
                                           char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';

    const char *rem = (remote_name && git_arg_safe(remote_name)) ? remote_name : "origin";
    char symref[128];
    snprintf(symref, sizeof symref, "refs/remotes/%s/HEAD", rem);
    const char *argv[] = { "git", "symbolic-ref", "--quiet", "--short", symref, NULL };
    int rc = -1;
    char *text = NULL;
    if (mcode_proc_run_capture(argv, workdir, false, &rc, &text, NULL) && rc == 0 && text) {
        trim_trailing(text);
        char prefix[80];
        snprintf(prefix, sizeof prefix, "%s/", rem);
        size_t plen = strlen(prefix);
        const char *br = (strncmp(text, prefix, plen) == 0) ? (text + plen) : text;
        if (br[0]) snprintf(out, cap, "%s", br);
    }
    free(text);
    if (out[0]) return true;

    if (gh_slug && gh_slug[0] && token && token[0]) {
        char api_url[320];
        snprintf(api_url, sizeof api_url, "https://api.github.com/repos/%s", gh_slug);
        app_http_response resp;
        if (app_http_https_request("GET", api_url, token, "application/vnd.github+json",
                                   NULL, NULL, 0, 256 * 1024, NULL, NULL, &resp)) {
            if (resp.status_code == 200 && resp.body) {
                (void)mcode_github_parse_default_branch(resp.body, resp.body_len, out, cap);
            }
            free(resp.body);
        }
    }
    if (!out[0]) snprintf(out, cap, "main");
    return out[0] != '\0';
}

bool mcode_git_create_pr(const char *workdir, const char *title, const char *body,
                         char *url_out, size_t url_cap, bool *created_via_api,
                         char *err, size_t err_cap) {
    if (url_out && url_cap) url_out[0] = '\0';
    if (created_via_api) *created_via_api = false;
    if (err && err_cap) err[0] = '\0';

    /* Push branch first so PR creation succeeds */
    if (!mcode_git_push(workdir, err, err_cap)) return false;

    bool is_repo = false;
    char branch[MCODE_BRANCH_MAX] = "";
    char remote[512] = "";
    if (!mcode_git_inspect_repo(workdir, &is_repo, branch, sizeof branch, remote, sizeof remote) || !remote[0]) {
        if (err && err_cap) snprintf(err, err_cap, "Could not determine Git origin URL for PR.");
        return false;
    }

    char slug[192] = "";
    char tok[APP_GITHUB_TOKEN_MAX] = "";
    if (branch[0] && mcode_github_extract_owner_repo(remote, slug, sizeof slug) &&
        mcode_git_get_github_token(tok, sizeof tok)) {
        char base_branch[MCODE_BRANCH_MAX] = "";
        git_detect_default_base_branch(workdir, "origin", slug, tok,
                                       base_branch, sizeof base_branch);
        if (base_branch[0] && strcmp(base_branch, branch) != 0) {
            yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
            if (doc && root) {
                yyjson_mut_doc_set_root(doc, root);
                yyjson_mut_obj_add_str(doc, root, "title",
                                       (title && title[0]) ? title : "Mcode changes");
                yyjson_mut_obj_add_str(doc, root, "body",
                                       (body && body[0]) ? body : "Created with Mcode.");
                yyjson_mut_obj_add_str(doc, root, "head", branch);
                yyjson_mut_obj_add_str(doc, root, "base", base_branch);
                size_t req_len = 0;
                char *req_json = yyjson_mut_write(doc, 0, &req_len);
                yyjson_mut_doc_free(doc);

                if (req_json) {
                    char api_url[320];
                    snprintf(api_url, sizeof api_url, "https://api.github.com/repos/%s/pulls", slug);
                    app_http_response resp;
                    if (app_http_https_request("POST", api_url, tok,
                                               "application/vnd.github+json",
                                               "application/json",
                                               req_json, req_len,
                                               512 * 1024, NULL, NULL, &resp)) {
                        if (resp.status_code == 201 && resp.body &&
                            mcode_github_parse_pr_url(resp.body, resp.body_len, url_out, url_cap)) {
                            if (created_via_api) *created_via_api = true;
                            free(resp.body);
                            free(req_json);
                            memset(tok, 0, sizeof tok);
                            return true;
                        }
                        char api_err[256] = "";
                        mcode_github_format_api_error(resp.status_code, resp.body, resp.body_len,
                                                      resp.error, api_err, sizeof api_err);
                        app_log_warn("GitHub PR API fallback to compare URL (%s): %s", slug, api_err);
                        free(resp.body);
                    } else if (resp.error[0]) {
                        app_log_warn("GitHub PR API request failed (%s): %s", slug, resp.error);
                    }
                    free(req_json);
                }
            } else {
                yyjson_mut_doc_free(doc);
            }
        }
        memset(tok, 0, sizeof tok);
    }

    /* Fallback: build web compare URL */
    if (!mcode_git_build_pr_url(remote, "", branch, title, url_out, url_cap)) {
        if (err && err_cap) snprintf(err, err_cap, "Unsupported Git remote URL format.");
        return false;
    }
    return true;
}

static size_t utf8_safe_prefix_len(const char *s, size_t len) {
    while (len > 0 && ((unsigned char)s[len] & 0xC0) == 0x80) {
        --len;
    }
    return len;
}

static void append_capped_section(mcode_str *dst, const char *header,
                                  const char *body, size_t max_body,
                                  size_t total_cap) {
    if (!dst || !body || !body[0] || dst->len >= total_cap) return;
    size_t hlen = header ? strlen(header) : 0;
    if (dst->len + hlen + 16 >= total_cap) return;

    if (header && hlen > 0) {
        mcode_str_append(dst, header, hlen);
    }

    size_t avail = total_cap - dst->len;
    size_t blen = strlen(body);
    size_t take = blen;
    bool truncated = false;
    if (max_body > 0 && take > max_body) {
        take = max_body;
        truncated = true;
    }
    if (take > avail) {
        take = avail;
        truncated = true;
    }
    if (truncated) {
        static const char k_trunc[] = "\n...[truncated]\n";
        size_t tlen = sizeof(k_trunc) - 1;
        if (take > tlen) {
            take = utf8_safe_prefix_len(body, take - tlen);
            mcode_str_append(dst, body, take);
            mcode_str_append(dst, k_trunc, tlen);
            return;
        }
        take = utf8_safe_prefix_len(body, take);
    }
    mcode_str_append(dst, body, take);
    if (dst->len > 0 && dst->data[dst->len - 1] != '\n' && dst->len + 1 < total_cap) {
        mcode_str_append(dst, "\n", 1);
    }
}

static bool status_short_has_untracked(const char *status_out) {
    if (!status_out) return false;
    const char *p = status_out;
    while (*p) {
        if (p[0] == '?' && p[1] == '?' && p[2] == ' ') return true;
        const char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    return false;
}

static void append_stat_and_patch(mcode_str *ctx, char *combined,
                                  const char *stat_hdr, size_t stat_cap,
                                  const char *patch_hdr, size_t max_bytes,
                                  bool reserve_untracked, bool *has_changes) {
    if (!ctx || !combined || !combined[0]) return;
    trim_trailing(combined);
    if (!combined[0]) return;
    if (has_changes) *has_changes = true;

    /* `--stat --patch` emits the stat summary followed by `\ndiff --git `. */
    char *patch = NULL;
    if (strncmp(combined, "diff --git ", 11) == 0) {
        patch = combined;
    } else {
        char *hit = strstr(combined, "\ndiff --git ");
        if (hit) {
            *hit = '\0';
            patch = hit + 1;
        }
    }

    if (patch != combined) {
        trim_trailing(combined);
        if (combined[0]) {
            append_capped_section(ctx, stat_hdr, combined, stat_cap, max_bytes);
        }
    }

    if (patch && patch[0]) {
        size_t diff_budget = (ctx->len < max_bytes) ? (max_bytes - ctx->len) : 0;
        if (reserve_untracked && diff_budget > 1536) {
            diff_budget -= 1024; /* Leave space for new/untracked file previews */
        }
        if (diff_budget > 64) {
            append_capped_section(ctx, patch_hdr, patch, diff_budget, max_bytes);
        }
    }
}

bool mcode_git_collect_commit_context(const char *workdir, bool staged_only,
                                      size_t max_bytes, char **out_context) {
    if (out_context) *out_context = NULL;
    if (!workdir || !workdir[0] || !out_context) return false;
    if (max_bytes < 512) max_bytes = 8192;

    mcode_str ctx;
    mcode_str_init(&ctx);
    bool has_changes = false;
    bool has_untracked = false;

    int rc = -1;
    char *out = NULL;

    /* 1. Recent commit subjects for style consistency (optional, ignored on unborn HEAD). */
    const char *argv_log[] = { "git", "--no-optional-locks", "log", "-n", "5", "--oneline", NULL };
    if (mcode_proc_run_capture(argv_log, workdir, false, &rc, &out, NULL) &&
        rc == 0 && out && out[0]) {
        trim_trailing(out);
        if (out[0]) {
            append_capped_section(&ctx, "Recent commits:\n", out, 480, max_bytes);
        }
    }
    free(out);
    out = NULL;

    /* 2. Changed file status, diff stat, and patch hunks (single diff invocation). */
    if (staged_only) {
        const char *argv_ns[] = {
            "git", "--no-optional-locks", "diff", "--cached", "--name-status", NULL
        };
        if (mcode_proc_run_capture(argv_ns, workdir, false, &rc, &out, NULL) &&
            rc == 0 && out && out[0]) {
            trim_trailing(out);
            if (out[0]) {
                has_changes = true;
                append_capped_section(&ctx, "\nStaged files:\n", out, 1200, max_bytes);
            }
        }
        free(out);
        out = NULL;

        const char *argv_diff[] = {
            "git", "--no-optional-locks", "diff", "--cached", "--no-color",
            "--no-ext-diff", "--stat", "--patch", "--unified=2", NULL
        };
        if (mcode_proc_run_capture(argv_diff, workdir, false, &rc, &out, NULL) &&
            rc == 0 && out && out[0]) {
            append_stat_and_patch(&ctx, out, "\nDiff stat:\n", 1200,
                                  "\nDiff:\n", max_bytes, false, &has_changes);
        }
        free(out);
        out = NULL;
    } else {
        const char *argv_st[] = { "git", "--no-optional-locks", "status", "--short", NULL };
        if (mcode_proc_run_capture(argv_st, workdir, false, &rc, &out, NULL) &&
            rc == 0 && out && out[0]) {
            trim_trailing(out);
            if (out[0]) {
                has_changes = true;
                has_untracked = status_short_has_untracked(out);
                append_capped_section(&ctx, "\nChanged files:\n", out, 1200, max_bytes);
            }
        }
        free(out);
        out = NULL;

        const char *argv_diff_head[] = {
            "git", "--no-optional-locks", "diff", "HEAD", "--no-color",
            "--no-ext-diff", "--stat", "--patch", "--unified=2", NULL
        };
        if (mcode_proc_run_capture(argv_diff_head, workdir, false, &rc, &out, NULL) &&
            rc == 0) {
            if (out && out[0]) {
                append_stat_and_patch(&ctx, out, "\nDiff stat:\n", 1200,
                                      "\nDiff:\n", max_bytes, has_untracked, &has_changes);
            }
            free(out);
            out = NULL;
        } else {
            free(out);
            out = NULL;
            /* Unborn HEAD fallback */
            const char *argv_diff_c[] = {
                "git", "--no-optional-locks", "diff", "--cached", "--no-color",
                "--no-ext-diff", "--stat", "--patch", "--unified=2", NULL
            };
            if (mcode_proc_run_capture(argv_diff_c, workdir, false, &rc, &out, NULL) &&
                rc == 0 && out && out[0]) {
                append_stat_and_patch(&ctx, out, "\nStaged diff stat:\n", 800,
                                      "\nDiff:\n", max_bytes, has_untracked, &has_changes);
            }
            free(out);
            out = NULL;

            const char *argv_diff_u[] = {
                "git", "--no-optional-locks", "diff", "--no-color",
                "--no-ext-diff", "--stat", "--patch", "--unified=2", NULL
            };
            if (mcode_proc_run_capture(argv_diff_u, workdir, false, &rc, &out, NULL) &&
                rc == 0 && out && out[0]) {
                append_stat_and_patch(&ctx, out, "\nUnstaged diff stat:\n", 800,
                                      "\nUnstaged diff:\n", max_bytes, has_untracked, &has_changes);
            }
            free(out);
            out = NULL;
        }
    }

    /* 3. Untracked file snippets when committing all changes (skipped if status saw none). */
    if (!staged_only && has_untracked && ctx.len + 128 < max_bytes) {
        const char *argv_untracked[] = {
            "git", "--no-optional-locks", "ls-files", "--others", "--exclude-standard", NULL
        };
        if (mcode_proc_run_capture(argv_untracked, workdir, false, &rc, &out, NULL) &&
            rc == 0 && out && out[0]) {
            char *p = out;
            int shown = 0;
            while (*p && shown < 5 && ctx.len + 128 < max_bytes) {
                char *nl = strchr(p, '\n');
                size_t llen = nl ? (size_t)(nl - p) : strlen(p);
                while (llen > 0 && p[llen - 1] == '\r') --llen;
                if (llen > 0 && llen < 512) {
                    char rel[512];
                    memcpy(rel, p, llen);
                    rel[llen] = '\0';
                    has_changes = true;

                    char full[MCODE_PATH_MAX + 512];
                    snprintf(full, sizeof full, "%s/%s", workdir, rel);
                    char *snippet = read_file_capped(full, 1024);
                    if (snippet && snippet[0] && strcmp(snippet, "[binary file]\n") != 0) {
                        char hdr[544];
                        snprintf(hdr, sizeof hdr, "\nNew file %s:\n", rel);
                        append_capped_section(&ctx, hdr, snippet, 900, max_bytes);
                        ++shown;
                    }
                    free(snippet);
                }
                if (!nl) break;
                p = nl + 1;
            }
        }
        free(out);
        out = NULL;
    }

    if (!has_changes || ctx.len == 0) {
        mcode_str_free(&ctx);
        return false;
    }

    char *res = strdup(mcode_str_cstr(&ctx));
    mcode_str_free(&ctx);
    if (!res) return false;
    *out_context = res;
    return true;
}

static bool git_ref_exists(const char *workdir, const char *ref) {
    if (!workdir || !ref || !ref[0]) return false;
    const char *argv[] = {
        "git", "--no-optional-locks", "rev-parse", "--verify", "--quiet", ref, NULL
    };
    int rc = -1;
    char *out = NULL;
    bool ok = mcode_proc_run_capture(argv, workdir, false, &rc, &out, NULL) && rc == 0;
    free(out);
    return ok;
}

static void git_detect_local_base_ref(const char *workdir, const char *cur_branch,
                                      char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';

    const char *argv_sym[] = {
        "git", "--no-optional-locks", "symbolic-ref", "--quiet", "--short",
        "refs/remotes/origin/HEAD", NULL
    };
    int rc = -1;
    char *text = NULL;
    if (mcode_proc_run_capture(argv_sym, workdir, false, &rc, &text, NULL) &&
        rc == 0 && text) {
        trim_trailing(text);
        if (text[0]) {
            const char *short_br = (strncmp(text, "origin/", 7) == 0) ? (text + 7) : text;
            if ((!cur_branch || strcmp(short_br, cur_branch) != 0) &&
                git_ref_exists(workdir, text)) {
                snprintf(out, cap, "%s", text);
            }
        }
    }
    free(text);
    if (out[0]) return;

    static const char *const k_cands[] = { "origin/main", "origin/master", "main", "master" };
    for (size_t i = 0; i < sizeof k_cands / sizeof k_cands[0]; ++i) {
        const char *short_br = (strncmp(k_cands[i], "origin/", 7) == 0)
            ? (k_cands[i] + 7) : k_cands[i];
        if (cur_branch && cur_branch[0] && strcmp(short_br, cur_branch) == 0) continue;
        if (git_ref_exists(workdir, k_cands[i])) {
            snprintf(out, cap, "%s", k_cands[i]);
            return;
        }
    }
}

bool mcode_git_collect_pr_context(const char *workdir, size_t max_bytes,
                                  char **out_context) {
    if (out_context) *out_context = NULL;
    if (!workdir || !workdir[0] || !out_context) return false;
    if (max_bytes < 512) max_bytes = 10240;

    bool is_repo = false;
    char branch[MCODE_BRANCH_MAX] = "";
    char remote[512] = "";
    if (!mcode_git_inspect_repo(workdir, &is_repo, branch, sizeof branch, remote, sizeof remote) ||
        !is_repo) {
        return false;
    }

    char base_ref[MCODE_BRANCH_MAX] = "";
    git_detect_local_base_ref(workdir, branch, base_ref, sizeof base_ref);

    mcode_str ctx;
    mcode_str_init(&ctx);
    bool has_content = false;

    char hdr[320];
    if (branch[0] && base_ref[0]) {
        snprintf(hdr, sizeof hdr, "Branch: %s (base: %s)\n", branch, base_ref);
    } else if (branch[0]) {
        snprintf(hdr, sizeof hdr, "Branch: %s\n", branch);
    } else {
        snprintf(hdr, sizeof hdr, "Branch: HEAD\n");
    }
    mcode_str_append_cstr(&ctx, hdr);

    int rc = -1;
    char *out = NULL;

    if (base_ref[0]) {
        char log_range[MCODE_BRANCH_MAX + 16];
        snprintf(log_range, sizeof log_range, "%s..HEAD", base_ref);
        const char *argv_log[] = {
            "git", "--no-optional-locks", "log", log_range,
            "--no-color", "--stat", "--pretty=format:%h %s%n%b", NULL
        };
        if (mcode_proc_run_capture(argv_log, workdir, false, &rc, &out, NULL) &&
            rc == 0 && out && out[0]) {
            trim_trailing(out);
            if (out[0]) {
                has_content = true;
                append_capped_section(&ctx, "\nBranch commits:\n", out, 2200, max_bytes);
            }
        }
        free(out);
        out = NULL;

        char diff_range[MCODE_BRANCH_MAX + 16];
        snprintf(diff_range, sizeof diff_range, "%s...HEAD", base_ref);
        const char *argv_diff[] = {
            "git", "--no-optional-locks", "diff", diff_range,
            "--no-color", "--no-ext-diff", "--stat", "--patch", "--unified=2", NULL
        };
        if (mcode_proc_run_capture(argv_diff, workdir, false, &rc, &out, NULL) &&
            rc == 0 && out && out[0]) {
            size_t diff_cap = (max_bytes > 2400) ? (max_bytes - 1600) : max_bytes;
            append_stat_and_patch(&ctx, out, "\nBranch diff stat:\n", 1400,
                                  "\nBranch diff:\n", diff_cap, false, &has_content);
        }
        free(out);
        out = NULL;
    }

    /* Include uncommitted working-tree changes if present (or when on the base branch). */
    size_t wt_budget = (ctx.len + 256 < max_bytes) ? (max_bytes - ctx.len - 64) : 0;
    if (wt_budget >= 512) {
        char *wt_ctx = NULL;
        if (mcode_git_collect_commit_context(workdir, false, wt_budget, &wt_ctx) && wt_ctx) {
            has_content = true;
            append_capped_section(&ctx, "\nUncommitted changes:\n", wt_ctx, wt_budget, max_bytes);
        }
        free(wt_ctx);
    }

    /* Fallback: if no base diff and clean working tree, summarize HEAD commit. */
    if (!has_content) {
        const char *argv_show[] = {
            "git", "--no-optional-locks", "show", "-n", "1", "--no-color",
            "--no-ext-diff", "--stat", "--patch", "--unified=2", "HEAD", NULL
        };
        if (mcode_proc_run_capture(argv_show, workdir, false, &rc, &out, NULL) &&
            rc == 0 && out && out[0]) {
            trim_trailing(out);
            if (out[0]) {
                has_content = true;
                append_capped_section(&ctx, "\nLatest commit:\n", out,
                                      max_bytes > ctx.len ? max_bytes - ctx.len : 0, max_bytes);
            }
        }
        free(out);
        out = NULL;
    }

    if (!has_content || ctx.len == 0) {
        mcode_str_free(&ctx);
        return false;
    }

    char *res = strdup(mcode_str_cstr(&ctx));
    mcode_str_free(&ctx);
    if (!res) return false;
    *out_context = res;
    return true;
}

static bool git_run_ok(const char *workdir, const char *const *argv,
                       const char *const *fallback_argv,
                       char *err, size_t err_cap, const char *fallback_err) {
    if (err && err_cap) err[0] = '\0';
    int rc = -1;
    char *out = NULL;
    bool ok = mcode_proc_run_capture(argv, workdir, true, &rc, &out, NULL) && rc == 0;
    if (!ok && fallback_argv) {
        free(out);
        out = NULL;
        ok = mcode_proc_run_capture(fallback_argv, workdir, true, &rc, &out, NULL) && rc == 0;
    }
    if (!ok && err && err_cap) {
        if (out && out[0]) extract_git_error_line(out, err, err_cap);
        if (!err[0] && fallback_err) snprintf(err, err_cap, "%s", fallback_err);
    }
    free(out);
    return ok;
}

static int split_tsv_line(char *line, char **cols, int max_cols) {
    size_t len = strlen(line);
    while (len > 0 && line[len - 1] == '\r') line[--len] = '\0';
    int n = 0;
    char *p = line;
    while (n < max_cols) {
        cols[n++] = p;
        char *tab = strchr(p, '\t');
        if (!tab) break;
        *tab = '\0';
        p = tab + 1;
    }
    return n;
}

static bool git_resolve_subpath(const char *workdir, const char *rev_flag,
                                const char *suffix, char *out, size_t cap) {
    const char *argv[] = { "git", "rev-parse", rev_flag, NULL };
    int rc = -1;
    char *gdir = NULL;
    if (!mcode_proc_run_capture(argv, workdir, false, &rc, &gdir, NULL) || rc != 0 || !gdir) {
        free(gdir);
        return false;
    }
    trim_trailing(gdir);
    bool is_abs = (gdir[0] == '/' || (isalpha((unsigned char)gdir[0]) && gdir[1] == ':'));
    int n = is_abs ? snprintf(out, cap, "%s/%s", gdir, suffix)
                   : snprintf(out, cap, "%s/%s/%s", workdir, gdir, suffix);
    free(gdir);
    return n > 0 && (size_t)n < cap;
}

bool mcode_git_discard_file(const char *workdir, const char *rel_path,
                            bool is_untracked, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0] || !mcode_rel_path_is_safe(rel_path)) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid file path.");
        return false;
    }
    char top[MCODE_PATH_MAX] = "";
    const char *root = git_effective_root(workdir, rel_path, top, sizeof top);
    if (is_untracked) {
        return mcode_file_delete(root, rel_path, err, err_cap);
    }
    const char *argv_r[] = { "git", "restore", "--worktree", "--", rel_path, NULL };
    const char *argv_c[] = { "git", "checkout", "--", rel_path, NULL };
    return git_run_ok(root, argv_r, argv_c, err, err_cap, "Could not discard file changes.");
}

static bool gitignore_line_matches(const char *line, size_t len, const char *pattern) {
    size_t plen = strlen(pattern);
    if (len == plen && memcmp(line, pattern, len) == 0) return true;
    if (pattern[0] == '/' && len == plen - 1 && memcmp(line, pattern + 1, len) == 0) return true;
    return false;
}

bool mcode_git_add_to_gitignore(const char *workdir, const char *rel_path,
                                char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0] || !mcode_rel_path_is_safe(rel_path)) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid file path.");
        return false;
    }

    char norm[512];
    size_t rlen = strlen(rel_path);
    if (rlen == 0 || rlen >= sizeof norm) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid file path.");
        return false;
    }
    for (size_t i = 0; i < rlen; ++i) {
        char c = rel_path[i];
        if (c == '\r' || c == '\n') {
            if (err && err_cap) snprintf(err, err_cap, "Invalid file path.");
            return false;
        }
        norm[i] = (c == '\\') ? '/' : c;
    }
    norm[rlen] = '\0';

    if (strcmp(norm, ".gitignore") == 0) {
        if (err && err_cap) snprintf(err, err_cap, "Cannot add .gitignore to itself.");
        return false;
    }
    if (strcmp(norm, ".git") == 0 || strncmp(norm, ".git/", 5) == 0) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid file path.");
        return false;
    }

    char top[MCODE_PATH_MAX] = "";
    if (!git_show_toplevel(workdir, top, sizeof top)) {
        if (err && err_cap) snprintf(err, err_cap, "Not a Git repository.");
        return false;
    }
    const char *root = top;
    {
        char wd_full[MCODE_PATH_MAX + 512], top_full[MCODE_PATH_MAX + 512];
        int wn = snprintf(wd_full, sizeof wd_full, "%s/%s", workdir, norm);
        int tn = snprintf(top_full, sizeof top_full, "%s/%s", top, norm);
        if (wn > 0 && (size_t)wn < sizeof wd_full &&
            tn > 0 && (size_t)tn < sizeof top_full &&
            !path_exists(top_full) && path_exists(wd_full)) {
            root = workdir;
        }
    }

    /* Anchor to the .gitignore directory and escape glob metacharacters and trailing spaces. */
    char pattern[1088];
    size_t pw = 0;
    pattern[pw++] = '/';
    size_t trail_start = rlen;
    while (trail_start > 0 && norm[trail_start - 1] == ' ') --trail_start;
    for (size_t i = 0; i < rlen; ++i) {
        char c = norm[i];
        bool esc = (c == '*' || c == '?' || c == '[' || i >= trail_start);
        if (pw + (esc ? 2u : 1u) >= sizeof pattern) {
            if (err && err_cap) snprintf(err, err_cap, "File path is too long for .gitignore.");
            return false;
        }
        if (esc) pattern[pw++] = '\\';
        pattern[pw++] = c;
    }
    pattern[pw] = '\0';

    char *existing = NULL;
    if (mcode_file_stat(root, ".gitignore", NULL, NULL, NULL)) {
        bool is_bin = false, truncated = false;
        if (!mcode_file_read_preview(root, ".gitignore", &existing, NULL,
                                     &is_bin, &truncated, NULL) ||
            is_bin || truncated || !existing) {
            free(existing);
            if (err && err_cap) snprintf(err, err_cap, "Could not update .gitignore safely.");
            return false;
        }
    }

    bool already_ignored = false;
    size_t elen = existing ? strlen(existing) : 0;
    if (existing && elen > 0) {
        const char *p = existing;
        bool first_line = true;
        while (*p) {
            const char *eol = strchr(p, '\n');
            size_t llen = eol ? (size_t)(eol - p) : strlen(p);
            const char *ls = p;
            if (first_line && llen >= 3 &&
                (unsigned char)ls[0] == 0xEF &&
                (unsigned char)ls[1] == 0xBB &&
                (unsigned char)ls[2] == 0xBF) {
                ls += 3;
                llen -= 3;
            }
            first_line = false;
            while (llen > 0 && ls[llen - 1] == '\r') --llen;
            if (llen > 0 && ls[0] == '!') {
                if (gitignore_line_matches(ls + 1, llen - 1, pattern)) {
                    already_ignored = false;
                }
            } else if (gitignore_line_matches(ls, llen, pattern)) {
                already_ignored = true;
            }
            if (!eol) break;
            p = eol + 1;
        }
    }

    if (!already_ignored) {
        const char *nl = (existing && strstr(existing, "\r\n") != NULL) ? "\r\n" : "\n";
        size_t nllen = strlen(nl);
        bool need_lead_nl = (elen > 0 && existing[elen - 1] != '\n');
        size_t total = elen + (need_lead_nl ? nllen : 0) + pw + nllen;
        char *next = malloc(total + 1);
        if (!next) {
            free(existing);
            if (err && err_cap) snprintf(err, err_cap, "Out of memory.");
            return false;
        }
        size_t w = 0;
        if (elen > 0) { memcpy(next + w, existing, elen); w += elen; }
        if (need_lead_nl) { memcpy(next + w, nl, nllen); w += nllen; }
        memcpy(next + w, pattern, pw); w += pw;
        memcpy(next + w, nl, nllen); w += nllen;
        next[w] = '\0';
        bool wrote = mcode_file_write(root, ".gitignore", next, w, err, err_cap);
        free(next);
        if (!wrote) {
            free(existing);
            return false;
        }
    }
    free(existing);

    const char *argv_rm[] = {
        "git", "--literal-pathspecs", "rm", "--cached", "-f", "--ignore-unmatch", "--", norm, NULL
    };
    return git_run_ok(root, argv_rm, NULL, err, err_cap,
                      "Could not remove file from Git cache.");
}

bool mcode_git_resolve_conflict(const char *workdir, const char *rel_path,
                                bool use_ours, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0] || !mcode_rel_path_is_safe(rel_path)) return false;
    char top[MCODE_PATH_MAX] = "";
    const char *root = git_effective_root(workdir, rel_path, top, sizeof top);
    const char *side = use_ours ? "--ours" : "--theirs";
    const char *argv[] = { "git", "checkout", side, "--", rel_path, NULL };
    char fb[64];
    snprintf(fb, sizeof fb, "Could not checkout %s version.", side);
    if (!git_run_ok(root, argv, NULL, err, err_cap, fb)) return false;
    return mcode_git_stage_file(root, rel_path, err, err_cap);
}

bool mcode_git_extract_ref_bytes(const char *workdir, const char *spec,
                                 size_t max_bytes, uint8_t **out_buf, size_t *out_len) {
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    if (!workdir || !workdir[0] || !git_arg_safe(spec) || !out_buf || !out_len) return false;
    if (max_bytes == 0) max_bytes = 16 * 1024 * 1024;
    const char *argv[] = { "git", "show", spec, NULL };
    int rc = -1;
    char *buf = NULL;
    size_t len = 0;
    if (!mcode_proc_run_capture_limit(argv, workdir, false, max_bytes + 1, &rc, &buf, &len) ||
        rc != 0 || !buf || len == 0 || len > max_bytes) {
        free(buf);
        return false;
    }
    *out_buf = (uint8_t *)buf;
    *out_len = len;
    return true;
}

bool mcode_git_extract_ref_to_file(const char *workdir, const char *spec,
                                   const char *dest_path, size_t max_bytes) {
    if (!dest_path || !dest_path[0]) return false;
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!mcode_git_extract_ref_bytes(workdir, spec, max_bytes, &buf, &len)) return false;

    char parent[MCODE_PATH_MAX];
    snprintf(parent, sizeof parent, "%s", dest_path);
    char *slash = strrchr(parent, '/');
#ifdef _WIN32
    char *bslash = strrchr(parent, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
    if (slash && slash > parent) { *slash = '\0'; (void)mcode_mkdir_p(parent); }

    FILE *f = fopen(dest_path, "wb");
    bool ok = f && fwrite(buf, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = false;
    free(buf);
    if (!ok) (void)remove(dest_path);
    return ok;
}

int mcode_git_list_branches(const char *workdir, mcode_git_branch *out, int max_count) {
    if (!workdir || !workdir[0] || !out || max_count <= 0) return 0;
    const char *argv[] = {
        "git", "for-each-ref", "--sort=-committerdate",
        "--format=%(HEAD)\t%(refname:short)\t%(upstream:short)\t%(refname)",
        "refs/heads", NULL
    };
    int rc = -1;
    char *text = NULL;
    if (!mcode_proc_run_capture(argv, workdir, false, &rc, &text, NULL) || rc != 0 || !text) {
        free(text);
        return 0;
    }
    int count = 0;
    for (char *p = text, *eol; *p && count < max_count; p = eol ? eol + 1 : p + strlen(p)) {
        eol = strchr(p, '\n');
        if (eol) *eol = '\0';
        char *cols[4];
        if (split_tsv_line(p, cols, 4) >= 3 && cols[1][0]) {
            mcode_git_branch *b = &out[count++];
            memset(b, 0, sizeof *b);
            b->is_current = (cols[0][0] == '*');
            snprintf(b->name, sizeof b->name, "%s", cols[1]);
            snprintf(b->upstream, sizeof b->upstream, "%s", cols[2]);
        }
        if (!eol) break;
    }
    free(text);
    return count;
}

bool mcode_git_checkout_branch(const char *workdir, const char *branch,
                               char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0] || !git_arg_safe(branch)) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid branch name.");
        return false;
    }
    const char *argv[] = { "git", "checkout", branch, "--", NULL };
    return git_run_ok(workdir, argv, NULL, err, err_cap, "git checkout failed.");
}

bool mcode_git_create_branch(const char *workdir, const char *branch,
                             const char *start_point, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0] || !git_arg_safe(branch)) {
        if (err && err_cap) snprintf(err, err_cap, "Enter a valid branch name.");
        return false;
    }
    if (start_point && start_point[0] && !git_arg_safe(start_point)) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid start point.");
        return false;
    }
    const char *argv[] = {
        "git", "checkout", "-b", branch,
        (start_point && start_point[0]) ? start_point : NULL, NULL
    };
    return git_run_ok(workdir, argv, NULL, err, err_cap, "Could not create branch.");
}

bool mcode_git_delete_branch(const char *workdir, const char *branch,
                             bool force, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0] || !git_arg_safe(branch)) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid branch name.");
        return false;
    }
    const char *argv[] = { "git", "branch", force ? "-D" : "-d", "--", branch, NULL };
    return git_run_ok(workdir, argv, NULL, err, err_cap, "Could not delete branch.");
}

int mcode_git_list_worktrees(const char *workdir, mcode_git_worktree *out, int max_count) {
    if (!workdir || !workdir[0] || !out || max_count <= 0) return 0;
    const char *argv[] = { "git", "worktree", "list", "--porcelain", NULL };
    int rc = -1;
    char *text = NULL;
    if (!mcode_proc_run_capture(argv, workdir, false, &rc, &text, NULL) || rc != 0 || !text) {
        free(text);
        return 0;
    }
    int count = 0;
    mcode_git_worktree cur;
    memset(&cur, 0, sizeof cur);
    for (char *p = text, *eol; *p; p = eol ? eol + 1 : p + strlen(p)) {
        eol = strchr(p, '\n');
        if (eol) *eol = '\0';
        size_t len = strlen(p);
        while (len > 0 && p[len - 1] == '\r') p[--len] = '\0';

        if (len == 0 || strncmp(p, "worktree ", 9) == 0) {
            if (cur.path[0] && count < max_count) {
                cur.is_main = (count == 0);
                out[count++] = cur;
            }
            memset(&cur, 0, sizeof cur);
            if (len > 0) snprintf(cur.path, sizeof cur.path, "%s", p + 9);
        } else if (strncmp(p, "HEAD ", 5) == 0) {
            snprintf(cur.head, sizeof cur.head, "%s", p + 5);
        } else if (strncmp(p, "branch ", 7) == 0) {
            const char *b = p + 7;
            if (strncmp(b, "refs/heads/", 11) == 0) b += 11;
            snprintf(cur.branch, sizeof cur.branch, "%s", b);
        } else if (strcmp(p, "bare") == 0) {
            cur.is_bare = true;
        }
        if (!eol) break;
    }
    if (cur.path[0] && count < max_count) {
        cur.is_main = (count == 0);
        out[count++] = cur;
    }
    free(text);
    return count;
}

static void ensure_git_exclude_entry(const char *repo_dir, const char *entry) {
    char excl_dir[MCODE_PATH_MAX], excl_path[MCODE_PATH_MAX];
    if (!repo_dir || !repo_dir[0] || !entry || !entry[0] ||
        !git_resolve_subpath(repo_dir, "--git-common-dir", "info", excl_dir, sizeof excl_dir)) {
        return;
    }
    (void)mcode_mkdir_p(excl_dir);
    snprintf(excl_path, sizeof excl_path, "%s/exclude", excl_dir);
    FILE *f = fopen(excl_path, "rb");
    bool found = false;
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            trim_trailing(line);
            if (strcmp(line, entry) == 0) { found = true; break; }
        }
        fclose(f);
    }
    if (!found && (f = fopen(excl_path, "ab")) != NULL) {
        fprintf(f, "\n%s\n", entry);
        fclose(f);
    }
}

static void sanitize_branch_slug(const char *in, char *out, size_t cap) {
    if (!out || cap == 0) return;
    size_t w = 0;
    for (const char *p = in; p && *p && w + 1 < cap; ++p) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '-' || c == '_') out[w++] = (char)c;
        else if ((c == '/' || c == ' ' || c == '.') && w > 0 && out[w - 1] != '-') out[w++] = '-';
    }
    while (w > 0 && out[w - 1] == '-') --w;
    out[w] = '\0';
}

static bool read_git_oid(const char *workdir, const char *const *argv, char *oid, size_t cap) {
    char *out = NULL;
    int status = -1;
    bool ok = mcode_proc_run_capture(argv, workdir, false, &status, &out, NULL) && status == 0 && out;
    if (ok) {
        trim_trailing(out);
        size_t len = strlen(out);
        ok = (len == 40 || len == 64) && len < cap && git_hash_safe(out);
        if (ok) memcpy(oid, out, len + 1);
    }
    free(out);
    return ok;
}

bool mcode_git_prepare_test_repo(const char *project_dir, const char *test_id,
                                 char *repo, size_t repo_cap, char *commit, size_t commit_cap,
                                 char *err, size_t err_cap) {
    const char *head[] = { "git", "rev-parse", "--verify", "HEAD^{commit}", NULL };
    if (read_git_oid(project_dir, head, commit, commit_cap)) {
        snprintf(repo, repo_cap, "%s", project_dir);
        return true;
    }

    char rel[96];
    snprintf(rel, sizeof rel, ".mcode-worktrees/%s.git", test_id);
    int n = snprintf(repo, repo_cap, "%s/%s", project_dir, rel);
    if (n < 0 || (size_t)n >= repo_cap) {
        snprintf(err, err_cap, "Project path is too long for test worktrees.");
        return false;
    }
    if (!mcode_dir_create(project_dir, rel, err, err_cap)) return false;

    const char *init[] = { "git", "init", "--bare", "--template=", repo, NULL };
    char git_dir[MCODE_PATH_MAX + 16], work_tree[MCODE_PATH_MAX + 16];
    snprintf(git_dir, sizeof git_dir, "--git-dir=%s", repo);
    snprintf(work_tree, sizeof work_tree, "--work-tree=%s", project_dir);
    const char *add[] = { "git", git_dir, work_tree, "-c", "core.autocrlf=false", "add", "-A",
                          "--", ".", ":(top,exclude).mcode-worktrees", NULL };
    char tree[65] = "";
    const char *write[] = { "git", "write-tree", NULL };
    const char *snapshot[] = { "git", "-c", "user.name=Mcode", "-c", "user.email=mcode@localhost",
                               "-c", "commit.gpgsign=false", "commit-tree", tree,
                               "-m", "Mcode test baseline", NULL };
    const char *pin[] = { "git", "update-ref", "HEAD", commit, NULL };
    if (git_run_ok(project_dir, init, NULL, err, err_cap, "Could not initialize test Git snapshot.") &&
        git_run_ok(project_dir, add, NULL, err, err_cap, "Could not read project files for the test.") &&
        read_git_oid(repo, write, tree, sizeof tree) && read_git_oid(repo, snapshot, commit, commit_cap) &&
        git_run_ok(repo, pin, NULL, err, err_cap, "Could not save the test Git snapshot.")) {
        ensure_git_exclude_entry(project_dir, ".mcode-worktrees/");
        return true;
    }
    if (!err[0]) snprintf(err, err_cap, "Could not create the test Git snapshot.");
    mcode_file_delete(project_dir, rel, NULL, 0);
    return false;
}

bool mcode_git_worktree_add(const char *repo_dir, const char *project_dir,
                            const char *branch_name, const char *start_commit,
                            char *out_path, size_t out_cap,
                            char *out_branch, size_t branch_cap,
                            char *err, size_t err_cap) {
    if (out_path && out_cap) out_path[0] = '\0';
    if (out_branch && branch_cap) out_branch[0] = '\0';
    if (err && err_cap) err[0] = '\0';
    if (!repo_dir || !repo_dir[0]) return false;

    char branch[MCODE_BRANCH_MAX] = "";
    if (branch_name && branch_name[0]) {
        snprintf(branch, sizeof branch, "%s", branch_name);
        trim_trailing(branch);
        if (branch[0] && !git_arg_safe(branch)) {
            if (err && err_cap) snprintf(err, err_cap, "Invalid branch name.");
            return false;
        }
    }
    if (start_commit && (!branch[0] || !git_hash_safe(start_commit))) {
        if (err && err_cap) snprintf(err, err_cap, "A new branch name and starting commit are required.");
        return false;
    }
    if (!branch[0]) {
        char id[MCODE_ID_MAX];
        mcode_gen_id(id, sizeof id, "wt");
        snprintf(branch, sizeof branch, "mcode/%s", id);
    }
    char slug[96];
    sanitize_branch_slug(branch, slug, sizeof slug);
    if (!slug[0]) snprintf(slug, sizeof slug, "worktree");

    char base_dir[MCODE_PATH_MAX], wt_path[MCODE_PATH_MAX];
    int bn = snprintf(base_dir, sizeof base_dir, "%s/.mcode-worktrees", project_dir ? project_dir : repo_dir);
    if (bn <= 0 || (size_t)bn >= sizeof base_dir) {
        if (err && err_cap) snprintf(err, err_cap, "Repository path is too long.");
        return false;
    }
    int wn = snprintf(wt_path, sizeof wt_path, "%s/%s", base_dir, slug);
    if (wn <= 0 || (size_t)wn >= sizeof wt_path) {
        if (err && err_cap) snprintf(err, err_cap, "Worktree path is too long.");
        return false;
    }
    if (path_exists(wt_path)) {
        if (start_commit) {
            if (err && err_cap) snprintf(err, err_cap, "Worktree path already exists.");
            return false;
        }
        char id[MCODE_ID_MAX];
        mcode_gen_id(id, sizeof id, "w");
        wn = snprintf(wt_path, sizeof wt_path, "%s/%s-%s", base_dir, slug, id);
        if (wn <= 0 || (size_t)wn >= sizeof wt_path) return false;
    }

    char ref_spec[MCODE_BRANCH_MAX + 32];
    snprintf(ref_spec, sizeof ref_spec, "refs/heads/%s", branch);
    const char *argv_check[] = { "git", "show-ref", "--verify", "--quiet", ref_spec, NULL };
    bool branch_exists = !start_commit && git_run_ok(repo_dir, argv_check, NULL, NULL, 0, NULL);

    ensure_git_exclude_entry(repo_dir, ".mcode-worktrees/");
    (void)mcode_mkdir_p(base_dir);

    const char *argv_existing[] = { "git", "worktree", "add", wt_path, branch, NULL };
    const char *argv_new[] = { "git", "worktree", "add", "-b", branch, wt_path, start_commit, NULL };
    if (!git_run_ok(repo_dir, branch_exists ? argv_existing : argv_new, NULL,
                    err, err_cap, "Could not create Git worktree.")) {
        /* A failed post-checkout hook can leave a registered worktree. */
        if (start_commit && mcode_git_worktree_remove(repo_dir, wt_path, false, NULL, 0)) {
            mcode_git_delete_branch(repo_dir, branch, false, NULL, 0);
        }
        return false;
    }
    if (out_path && out_cap) snprintf(out_path, out_cap, "%s", wt_path);
    if (out_branch && branch_cap) snprintf(out_branch, branch_cap, "%s", branch);
    return true;
}

bool mcode_git_worktree_remove(const char *repo_dir, const char *wt_path,
                               bool force, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!repo_dir || !repo_dir[0] || !git_arg_safe(wt_path)) return false;
    const char *argv_norm[] = { "git", "worktree", "remove", "--", wt_path, NULL };
    const char *argv_force[] = { "git", "worktree", "remove", "--force", "--", wt_path, NULL };
    return git_run_ok(repo_dir, force ? argv_force : argv_norm, NULL,
                      err, err_cap, "Could not remove Git worktree.");
}

int mcode_git_stash_list(const char *workdir, mcode_git_stash_entry *out, int max_count) {
    if (!workdir || !workdir[0] || !out || max_count <= 0) return 0;
    const char *argv[] = { "git", "stash", "list", "--format=%gd\t%gs\t%cr", NULL };
    int rc = -1;
    char *text = NULL;
    if (!mcode_proc_run_capture(argv, workdir, false, &rc, &text, NULL) || rc != 0 || !text) {
        free(text);
        return 0;
    }
    int count = 0;
    for (char *p = text, *eol; *p && count < max_count; p = eol ? eol + 1 : p + strlen(p)) {
        eol = strchr(p, '\n');
        if (eol) *eol = '\0';
        char *cols[3];
        if (split_tsv_line(p, cols, 3) == 3) {
            mcode_git_stash_entry *e = &out[count++];
            memset(e, 0, sizeof *e);
            snprintf(e->ref, sizeof e->ref, "%s", cols[0]);
            snprintf(e->message, sizeof e->message, "%s", cols[1]);
            snprintf(e->date, sizeof e->date, "%s", cols[2]);
        }
        if (!eol) break;
    }
    free(text);
    return count;
}

bool mcode_git_stash_push(const char *workdir, const char *message,
                          bool include_untracked, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0]) return false;
    const char *argv[8];
    int n = 0;
    argv[n++] = "git";
    argv[n++] = "stash";
    argv[n++] = "push";
    if (include_untracked) argv[n++] = "-u";
    if (message && message[0]) { argv[n++] = "-m"; argv[n++] = message; }
    argv[n] = NULL;
    return git_run_ok(workdir, argv, NULL, err, err_cap, "git stash push failed.");
}

static bool run_stash_ref_cmd(const char *workdir, const char *subcmd, const char *ref,
                              char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0]) return false;
    if (ref && ref[0] && !git_arg_safe(ref)) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid stash reference.");
        return false;
    }
    const char *argv[] = { "git", "stash", subcmd, (ref && ref[0]) ? ref : NULL, NULL };
    char fb[64];
    snprintf(fb, sizeof fb, "git stash %s failed.", subcmd);
    return git_run_ok(workdir, argv, NULL, err, err_cap, fb);
}

bool mcode_git_stash_pop(const char *w, const char *r, char *e, size_t c)   { return run_stash_ref_cmd(w, "pop", r, e, c); }
bool mcode_git_stash_apply(const char *w, const char *r, char *e, size_t c) { return run_stash_ref_cmd(w, "apply", r, e, c); }
bool mcode_git_stash_drop(const char *w, const char *r, char *e, size_t c)  { return run_stash_ref_cmd(w, "drop", r, e, c); }

int mcode_git_log(const char *workdir, int max_count, mcode_git_commit *out) {
    if (!workdir || !workdir[0] || !out || max_count <= 0) return 0;
    char nbuf[24];
    snprintf(nbuf, sizeof nbuf, "%d", max_count);
    const char *argv[] = { "git", "log", "-n", nbuf, "--format=%H\t%h\t%s\t%an\t%cr", NULL };
    int rc = -1;
    char *text = NULL;
    if (!mcode_proc_run_capture(argv, workdir, false, &rc, &text, NULL) || rc != 0 || !text) {
        free(text);
        return 0;
    }
    int count = 0;
    for (char *p = text, *eol; *p && count < max_count; p = eol ? eol + 1 : p + strlen(p)) {
        eol = strchr(p, '\n');
        if (eol) *eol = '\0';
        char *cols[5];
        if (split_tsv_line(p, cols, 5) == 5) {
            mcode_git_commit *c = &out[count++];
            memset(c, 0, sizeof *c);
            snprintf(c->hash, sizeof c->hash, "%s", cols[0]);
            snprintf(c->short_hash, sizeof c->short_hash, "%s", cols[1]);
            snprintf(c->subject, sizeof c->subject, "%s", cols[2]);
            snprintf(c->author, sizeof c->author, "%s", cols[3]);
            snprintf(c->date, sizeof c->date, "%s", cols[4]);
        }
        if (!eol) break;
    }
    free(text);
    return count;
}

bool mcode_git_show_commit(const char *workdir, const char *hash,
                           size_t max_bytes, char **out_patch) {
    if (out_patch) *out_patch = NULL;
    if (!workdir || !workdir[0] || !git_hash_safe(hash) || !out_patch) return false;
    if (max_bytes == 0) max_bytes = 512 * 1024;
    const char *argv[] = { "git", "-c", "core.quotepath=false", "show", "--stat", "--patch", "--no-color", hash, "--", NULL };
    int rc = -1;
    char *text = NULL;
    size_t len = 0;
    if (!mcode_proc_run_capture_limit(argv, workdir, false, max_bytes + 1, &rc, &text, &len) || rc != 0 || !text) {
        free(text);
        return false;
    }
    if (len > max_bytes) text[max_bytes] = '\0';
    *out_patch = text;
    return true;
}

static bool git_show_toplevel(const char *workdir, char *out, size_t cap) {
    if (!workdir || !workdir[0] || !out || cap < 2) return false;
    const char *argv[] = { "git", "rev-parse", "--show-toplevel", NULL };
    int rc = -1;
    char *top = NULL;
    if (!mcode_proc_run_capture(argv, workdir, false, &rc, &top, NULL) || rc != 0 || !top) {
        free(top);
        return false;
    }
    trim_trailing(top);
    int n = snprintf(out, cap, "%s", top);
    free(top);
    return n > 0 && (size_t)n < cap;
}

static void remove_file_and_empty_parents(const char *root, const char *rel) {
    if (!root || !root[0] || !rel || !rel[0]) return;
    if (!mcode_rel_path_is_safe(rel)) return;
    if (strcmp(rel, ".git") == 0 || strncmp(rel, ".git/", 5) == 0) return;
    size_t rlen = strlen(rel);
    if (rlen == 0 || rel[rlen - 1] == '/') return;

    char full[MCODE_PATH_MAX + 512];
    int n = snprintf(full, sizeof full, "%s/%s", root, rel);
    if (n <= 0 || (size_t)n >= sizeof full) return;
    size_t root_len = strlen(root);
    while (root_len > 1 && (root[root_len - 1] == '/' || root[root_len - 1] == '\\')) --root_len;

#ifdef _WIN32
    wchar_t wfull[MCODE_PATH_MAX + 560];
    if (git_win32_u8_to_w(full, wfull, sizeof wfull / sizeof wfull[0])) {
        if (_wunlink(wfull) != 0) (void)_wremove(wfull);
    }
#else
    (void)unlink(full);
#endif

    /* Prune empty parent directories left behind inside root. */
    for (;;) {
        char *slash = strrchr(full, '/');
        if (!slash || (size_t)(slash - full) <= root_len) break;
        *slash = '\0';
#ifdef _WIN32
        wchar_t wdir[MCODE_PATH_MAX + 560];
        if (!git_win32_u8_to_w(full, wdir, sizeof wdir / sizeof wdir[0]) || _wrmdir(wdir) != 0) break;
#else
        if (rmdir(full) != 0) break;
#endif
    }
}

bool mcode_git_capture_tree(const char *workdir, char *out_tree, size_t out_cap) {
    if (out_tree && out_cap) out_tree[0] = '\0';
    if (!workdir || !workdir[0] || !out_tree || out_cap < 41) return false;

    char top[MCODE_PATH_MAX];
    const char *root = git_show_toplevel(workdir, top, sizeof top) ? top : workdir;

    char id[MCODE_ID_MAX], suffix[96], tmp_idx[MCODE_PATH_MAX];
    mcode_gen_id(id, sizeof id, "idx");
    snprintf(suffix, sizeof suffix, "mcode-ckpt-%s", id);
    if (!git_resolve_subpath(root, "--git-dir", suffix, tmp_idx, sizeof tmp_idx)) return false;

    char env_idx[MCODE_PATH_MAX + 32];
    snprintf(env_idx, sizeof env_idx, "GIT_INDEX_FILE=%s", tmp_idx);
    const char *env[] = { env_idx, NULL };

    int rc = -1;
    /* Seed from HEAD when present (preserving tracked gitignored files), then snapshot
     * all tracked edits, deletions, and non-ignored untracked files via `git add -A`. */
    const char *argv_rt[] = { "git", "read-tree", "HEAD", NULL };
    (void)mcode_proc_run_capture_env(argv_rt, root, env, true, &rc, NULL, NULL);

    /* Disable autocrlf so checkpoints snapshot exact working-tree bytes on Windows. */
    const char *argv_aa[] = { "git", "-c", "core.autocrlf=false", "add", "-A", NULL };
    const char *argv_wt[] = { "git", "write-tree", NULL };
    char *tree = NULL;
    bool ok = mcode_proc_run_capture_env(argv_aa, root, env, true, &rc, NULL, NULL) && rc == 0 &&
              mcode_proc_run_capture_env(argv_wt, root, env, true, &rc, &tree, NULL) && rc == 0 && tree;
    (void)remove(tmp_idx);
    if (ok) {
        trim_trailing(tree);
        if (strlen(tree) >= 40 && git_hash_safe(tree)) {
            /* Pin checkpoint tree under a private ref so `git gc` will not prune it. */
            char ref_name[128];
            snprintf(ref_name, sizeof ref_name, "refs/mcode/checkpoints/%s", tree);
            const char *argv_pin[] = { "git", "update-ref", ref_name, tree, NULL };
            (void)mcode_proc_run_capture(argv_pin, root, true, &rc, NULL, NULL);

            snprintf(out_tree, out_cap, "%s", tree);
            free(tree);
            return true;
        }
    }
    free(tree);
    return false;
}

bool mcode_git_restore_tree(const char *workdir, const char *tree_hash,
                            char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!workdir || !workdir[0] || !git_hash_safe(tree_hash)) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid checkpoint hash.");
        return false;
    }

    char top[MCODE_PATH_MAX];
    const char *root = git_show_toplevel(workdir, top, sizeof top) ? top : workdir;

    char id[MCODE_ID_MAX], suffix[96], tmp_idx[MCODE_PATH_MAX];
    mcode_gen_id(id, sizeof id, "rst");
    snprintf(suffix, sizeof suffix, "mcode-ckpt-%s", id);
    if (!git_resolve_subpath(root, "--git-dir", suffix, tmp_idx, sizeof tmp_idx)) {
        if (err && err_cap) snprintf(err, err_cap, "Could not resolve Git directory.");
        return false;
    }

    char env_idx[MCODE_PATH_MAX + 32];
    snprintf(env_idx, sizeof env_idx, "GIT_INDEX_FILE=%s", tmp_idx);
    const char *env[] = { env_idx, NULL };

    int rc = -1;
    char *out = NULL;
    const char *argv_rt[] = { "git", "read-tree", tree_hash, NULL };
    if (!mcode_proc_run_capture_env(argv_rt, root, env, true, &rc, &out, NULL) || rc != 0) {
        (void)remove(tmp_idx);
        if (err && err_cap) {
            if (out) trim_trailing(out);
            snprintf(err, err_cap, "%s",
                     (out && out[0]) ? out : "Checkpoint tree is no longer available.");
        }
        free(out);
        return false;
    }
    free(out);

    /* Remove non-ignored working-tree files created after the checkpoint while leaving
     * .gitignored files and the repository's real index untouched. */
    char *extras = NULL;
    size_t extras_len = 0;
    const char *argv_ls[] = { "git", "ls-files", "--others", "--exclude-standard", "-z", NULL };
    if (mcode_proc_run_capture_env(argv_ls, root, env, false, &rc, &extras, &extras_len) &&
        rc == 0 && extras && extras_len > 0) {
        size_t pos = 0;
        while (pos < extras_len) {
            const char *rel = extras + pos;
            size_t slen = strlen(rel);
            if (slen > 0) remove_file_and_empty_parents(root, rel);
            pos += slen + 1;
        }
    }
    free(extras);

    /* Restore exact bytes from the checkpoint tree without CRLF rewriting. */
    out = NULL;
    const char *argv_co[] = { "git", "-c", "core.autocrlf=false", "checkout-index", "-a", "-f", NULL };
    bool ok = mcode_proc_run_capture_env(argv_co, root, env, true, &rc, &out, NULL) && rc == 0;
    (void)remove(tmp_idx);
    if (!ok && err && err_cap) {
        if (out) trim_trailing(out);
        snprintf(err, err_cap, "%s",
                 (out && out[0]) ? out : "Could not restore checkpoint.");
    }
    free(out);
    return ok;
}

static void github_copy_single_line(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    size_t j = 0;
    bool prev_space = true;
    for (size_t i = 0; src[i] && j + 1 < cap; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_space) {
                dst[j++] = ' ';
                prev_space = true;
            }
        } else if (c >= 0x20) {
            dst[j++] = (char)c;
            prev_space = false;
        }
    }
    while (j > 0 && dst[j - 1] == ' ') --j;
    dst[j] = '\0';
}

bool mcode_github_parse_user_info(const char *json, size_t len, mcode_github_user *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!json || len == 0) return false;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool ok = false;
    if (yyjson_is_obj(root)) {
        yyjson_val *v = yyjson_obj_get(root, "login");
        if (yyjson_is_str(v)) {
            const char *s = yyjson_get_str(v);
            if (s && s[0]) {
                github_copy_single_line(s, out->login, sizeof out->login);
                ok = out->login[0] != '\0';
            }
        }
        yyjson_val *v_name = yyjson_obj_get(root, "name");
        if (yyjson_is_str(v_name)) {
            github_copy_single_line(yyjson_get_str(v_name), out->name, sizeof out->name);
        }
        yyjson_val *v_email = yyjson_obj_get(root, "email");
        if (yyjson_is_str(v_email)) {
            github_copy_single_line(yyjson_get_str(v_email), out->email, sizeof out->email);
        }
        yyjson_val *v_id = yyjson_obj_get(root, "id");
        if (yyjson_is_int(v_id)) {
            out->id = yyjson_get_sint(v_id);
        }
    }
    yyjson_doc_free(doc);
    return ok;
}

bool mcode_github_parse_user_json(const char *json, size_t len,
                                  char *login_out, size_t login_cap) {
    if (login_out && login_cap) login_out[0] = '\0';
    if (!login_out || login_cap == 0) return false;
    mcode_github_user u;
    if (!mcode_github_parse_user_info(json, len, &u)) return false;
    snprintf(login_out, login_cap, "%s", u.login);
    return login_out[0] != '\0';
}

int mcode_github_parse_repos_json(const char *json, size_t len,
                                  mcode_github_repo *out, int max_count) {
    if (!json || len == 0 || !out || max_count <= 0) return 0;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return 0;
    yyjson_val *root = yyjson_doc_get_root(doc);
    int count = 0;
    if (yyjson_is_arr(root)) {
        size_t idx, max;
        yyjson_val *item;
        yyjson_arr_foreach(root, idx, max, item) {
            if (count >= max_count) break;
            if (!yyjson_is_obj(item)) continue;
            yyjson_val *v_name = yyjson_obj_get(item, "name");
            yyjson_val *v_full = yyjson_obj_get(item, "full_name");
            if (!yyjson_is_str(v_name) || !yyjson_is_str(v_full)) continue;
            const char *name = yyjson_get_str(v_name);
            const char *full_name = yyjson_get_str(v_full);
            if (!name || !name[0] || !full_name || !full_name[0]) continue;

            mcode_github_repo *r = &out[count];
            memset(r, 0, sizeof *r);
            github_copy_single_line(name, r->name, sizeof r->name);
            github_copy_single_line(full_name, r->full_name, sizeof r->full_name);

            yyjson_val *v_desc = yyjson_obj_get(item, "description");
            if (yyjson_is_str(v_desc)) {
                github_copy_single_line(yyjson_get_str(v_desc), r->description, sizeof r->description);
            }
            yyjson_val *v_clone = yyjson_obj_get(item, "clone_url");
            if (yyjson_is_str(v_clone)) {
                github_copy_single_line(yyjson_get_str(v_clone), r->clone_url, sizeof r->clone_url);
            }
            yyjson_val *v_ssh = yyjson_obj_get(item, "ssh_url");
            if (yyjson_is_str(v_ssh)) {
                github_copy_single_line(yyjson_get_str(v_ssh), r->ssh_url, sizeof r->ssh_url);
            }
            yyjson_val *v_lang = yyjson_obj_get(item, "language");
            if (yyjson_is_str(v_lang)) {
                github_copy_single_line(yyjson_get_str(v_lang), r->language, sizeof r->language);
            }
            yyjson_val *v_pushed = yyjson_obj_get(item, "pushed_at");
            if (yyjson_is_str(v_pushed)) {
                github_copy_single_line(yyjson_get_str(v_pushed), r->pushed_at, sizeof r->pushed_at);
            }
            yyjson_val *v_stars = yyjson_obj_get(item, "stargazers_count");
            if (yyjson_is_int(v_stars)) r->stars = (int)yyjson_get_int(v_stars);
            yyjson_val *v_priv = yyjson_obj_get(item, "private");
            if (yyjson_is_bool(v_priv)) r->is_private = yyjson_get_bool(v_priv);
            yyjson_val *v_fork = yyjson_obj_get(item, "fork");
            if (yyjson_is_bool(v_fork)) r->is_fork = yyjson_get_bool(v_fork);
            yyjson_val *v_arch = yyjson_obj_get(item, "archived");
            if (yyjson_is_bool(v_arch)) r->is_archived = yyjson_get_bool(v_arch);
            ++count;
        }
    }
    yyjson_doc_free(doc);
    return count;
}

bool mcode_github_parse_pr_url(const char *json, size_t len,
                               char *url_out, size_t url_cap) {
    if (url_out && url_cap) url_out[0] = '\0';
    if (!json || len == 0 || !url_out || url_cap == 0) return false;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool ok = false;
    if (yyjson_is_obj(root)) {
        yyjson_val *v = yyjson_obj_get(root, "html_url");
        if (yyjson_is_str(v)) {
            const char *s = yyjson_get_str(v);
            if (s && strncmp(s, "https://", 8) == 0) {
                github_copy_single_line(s, url_out, url_cap);
                ok = url_out[0] != '\0';
            }
        }
    }
    yyjson_doc_free(doc);
    return ok;
}

static bool github_branch_name_valid(const char *s) {
    if (!s || !s[0] || !git_arg_safe(s)) return false;
    if (s[0] == '/' || s[0] == '.') return false;
    size_t len = strlen(s);
    if (len >= 256 || s[len - 1] == '/' || s[len - 1] == '.') return false;
    if (strstr(s, "..") || strstr(s, "//") || strstr(s, "@{")) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c == 0x7f || c == '~' || c == '^' || c == ':' ||
            c == '?' || c == '*' || c == '[' || c == '\\') {
            return false;
        }
    }
    return true;
}

bool mcode_github_parse_default_branch(const char *json, size_t len,
                                       char *branch_out, size_t branch_cap) {
    if (branch_out && branch_cap) branch_out[0] = '\0';
    if (!json || len == 0 || !branch_out || branch_cap == 0) return false;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool ok = false;
    if (yyjson_is_obj(root)) {
        yyjson_val *v = yyjson_obj_get(root, "default_branch");
        if (yyjson_is_str(v)) {
            const char *s = yyjson_get_str(v);
            if (github_branch_name_valid(s)) {
                github_copy_single_line(s, branch_out, branch_cap);
                ok = branch_out[0] != '\0';
            }
        }
    }
    yyjson_doc_free(doc);
    return ok;
}

void mcode_github_format_api_error(int status_code, const char *body, size_t body_len,
                                   const char *transport_err, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (status_code == 401) {
        snprintf(out, cap, "Invalid or expired GitHub token. Update it in Settings.");
        return;
    }
    char api_msg[192] = "";
    char detail_msg[192] = "";
    if (body && body_len > 0) {
        yyjson_doc *doc = yyjson_read(body, body_len, 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            if (yyjson_is_obj(root)) {
                yyjson_val *mv = yyjson_obj_get(root, "message");
                if (yyjson_is_str(mv)) {
                    github_copy_single_line(yyjson_get_str(mv), api_msg, sizeof api_msg);
                }
                yyjson_val *errs = yyjson_obj_get(root, "errors");
                if (yyjson_is_arr(errs) && yyjson_arr_size(errs) > 0) {
                    yyjson_val *e0 = yyjson_arr_get_first(errs);
                    if (yyjson_is_obj(e0)) {
                        yyjson_val *em = yyjson_obj_get(e0, "message");
                        if (yyjson_is_str(em)) {
                            github_copy_single_line(yyjson_get_str(em), detail_msg, sizeof detail_msg);
                        }
                    } else if (yyjson_is_str(e0)) {
                        github_copy_single_line(yyjson_get_str(e0), detail_msg, sizeof detail_msg);
                    }
                }
            }
            yyjson_doc_free(doc);
        }
    }
    if (detail_msg[0]) {
        if (status_code > 0) {
            snprintf(out, cap, "GitHub API error (%d): %s", status_code, detail_msg);
        } else {
            snprintf(out, cap, "%s", detail_msg);
        }
    } else if (api_msg[0]) {
        if (status_code > 0) {
            snprintf(out, cap, "GitHub API error (%d): %s", status_code, api_msg);
        } else {
            snprintf(out, cap, "%s", api_msg);
        }
    } else if (status_code > 0) {
        snprintf(out, cap, "GitHub API returned HTTP %d.", status_code);
    } else if (transport_err && transport_err[0]) {
        snprintf(out, cap, "%s", transport_err);
    } else {
        snprintf(out, cap, "Could not connect to GitHub.");
    }
}

bool mcode_github_api_get_user(const char *token,
                               app_updater_abort_fn should_abort, void *abort_user,
                               mcode_github_user *out_user,
                               int *out_status, char *err, size_t err_cap) {
    if (out_user) memset(out_user, 0, sizeof *out_user);
    if (out_status) *out_status = 0;
    if (err && err_cap) err[0] = '\0';

    char tok[APP_GITHUB_TOKEN_MAX] = "";
    if (!github_token_trim_validate(token, tok, sizeof tok)) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid GitHub token.");
        return false;
    }

    app_http_response resp;
    bool got = app_http_https_request("GET", "https://api.github.com/user", tok,
                                      "application/vnd.github+json", NULL, NULL, 0,
                                      256 * 1024, should_abort, abort_user, &resp);
    memset(tok, 0, sizeof tok);
    if (out_status) *out_status = resp.status_code;
    if (!got || resp.status_code != 200) {
        mcode_github_format_api_error(resp.status_code, resp.body, resp.body_len,
                                      resp.error, err, err_cap);
        free(resp.body);
        return false;
    }

    mcode_github_user parsed;
    bool ok = resp.body && mcode_github_parse_user_info(resp.body, resp.body_len, &parsed);
    free(resp.body);
    if (!ok) {
        if (err && err_cap) snprintf(err, err_cap, "Unexpected response from GitHub API.");
        return false;
    }
    if (out_user) *out_user = parsed;
    return true;
}

int mcode_github_api_list_repos(const char *token,
                                app_updater_abort_fn should_abort, void *abort_user,
                                mcode_github_repo *out_repos, int max_count,
                                int *out_status, char *err, size_t err_cap) {
    if (out_status) *out_status = 0;
    if (err && err_cap) err[0] = '\0';
    if (!out_repos || max_count <= 0) return -1;

    char tok[APP_GITHUB_TOKEN_MAX] = "";
    if (!github_token_trim_validate(token, tok, sizeof tok)) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid GitHub token.");
        return -1;
    }

    static const char *k_url =
        "https://api.github.com/user/repos?sort=pushed&direction=desc&per_page=100"
        "&affiliation=owner,collaborator,organization_member";
    app_http_response resp;
    bool got = app_http_https_request("GET", k_url, tok,
                                      "application/vnd.github+json", NULL, NULL, 0,
                                      4 * 1024 * 1024, should_abort, abort_user, &resp);
    memset(tok, 0, sizeof tok);
    if (out_status) *out_status = resp.status_code;
    if (!got || resp.status_code != 200) {
        mcode_github_format_api_error(resp.status_code, resp.body, resp.body_len,
                                      resp.error, err, err_cap);
        free(resp.body);
        return -1;
    }

    int count = resp.body ? mcode_github_parse_repos_json(resp.body, resp.body_len, out_repos, max_count) : 0;
    free(resp.body);
    return count;
}

bool mcode_github_extract_owner_repo(const char *remote_url, char *out, size_t cap) {
    if (out && cap) out[0] = '\0';
    if (!remote_url || !remote_url[0] || !out || cap == 0) return false;

    while (*remote_url && isspace((unsigned char)*remote_url)) ++remote_url;
    size_t len = strlen(remote_url);
    while (len > 0 && isspace((unsigned char)remote_url[len - 1])) --len;
    if (len == 0 || len >= 512) return false;

    char buf[512];
    memcpy(buf, remote_url, len);
    buf[len] = '\0';

    const char *rest = NULL;
    if (strncmp(buf, "https://", 8) == 0 || strncmp(buf, "http://", 7) == 0 ||
        strncmp(buf, "ssh://", 6) == 0) {
        const char *host = strstr(buf, "://") + 3;
        const char *slash = strchr(host, '/');
        if (!slash) return false;
        const char *at = strchr(host, '@');
        if (at && at < slash) host = at + 1;
        size_t hlen = (size_t)(slash - host);
        if (hlen != 10) return false;
        const char *gh = "github.com";
        for (size_t i = 0; i < 10; ++i) {
            if (tolower((unsigned char)host[i]) != gh[i]) return false;
        }
        rest = slash + 1;
    } else if (strncmp(buf, "git@", 4) == 0) {
        const char *host = buf + 4;
        const char *colon = strchr(host, ':');
        if (!colon) return false;
        size_t hlen = (size_t)(colon - host);
        if (hlen != 10) return false;
        const char *gh = "github.com";
        for (size_t i = 0; i < 10; ++i) {
            if (tolower((unsigned char)host[i]) != gh[i]) return false;
        }
        rest = colon + 1;
    } else {
        return false;
    }

    size_t rlen = strlen(rest);
    while (rlen > 0 && rest[rlen - 1] == '/') --rlen;
    if (rlen >= 4 &&
        tolower((unsigned char)rest[rlen - 4]) == '.' &&
        tolower((unsigned char)rest[rlen - 3]) == 'g' &&
        tolower((unsigned char)rest[rlen - 2]) == 'i' &&
        tolower((unsigned char)rest[rlen - 1]) == 't') {
        rlen -= 4;
    }
    while (rlen > 0 && rest[rlen - 1] == '/') --rlen;
    if (rlen == 0 || rlen >= cap) return false;

    const char *sep = memchr(rest, '/', rlen);
    if (!sep || sep == rest || sep == rest + rlen - 1) return false;
    if (memchr(sep + 1, '/', (size_t)((rest + rlen) - (sep + 1))) != NULL) return false;

    size_t owner_len = (size_t)(sep - rest);
    const char *repo = sep + 1;
    size_t repo_len = rlen - owner_len - 1;
    if ((owner_len == 1 && rest[0] == '.') ||
        (owner_len == 2 && rest[0] == '.' && rest[1] == '.') ||
        (repo_len == 1 && repo[0] == '.') ||
        (repo_len == 2 && repo[0] == '.' && repo[1] == '.')) {
        return false;
    }

    for (size_t i = 0; i < rlen; ++i) {
        unsigned char c = (unsigned char)rest[i];
        if (rest + i != sep && !(isalnum(c) || c == '-' || c == '_' || c == '.')) {
            return false;
        }
        out[i] = (char)tolower(c);
    }
    out[rlen] = '\0';
    return true;
}
