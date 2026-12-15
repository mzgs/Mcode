#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_serve.h"
#include "app_chrome.h"
#include "app_log.h"
#include "mcode_agent.h"
#include "mcode_cli_updates.h"
#include "mcode_files.h"
#include "mcode_git.h"
#include "mcode_net.h"
#include "mcode_proc.h"
#include "mcode_remote_proto.h"
#include "mcode_store.h"
#include "mcode_thread.h"
#include "settings.h"
#include <yyjson.h>
#include <ctype.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
static void serve_sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <time.h>
static void serve_sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

typedef struct serve_msg {
    char *json;
    size_t len;
    struct serve_msg *next;
} serve_msg;

struct mcode_serve {
    mcode_serve_opts opts;
    char host[256];
    int port;
    char worker_id[64];
    char worker_name[96];
    char hostname[96];
    char db_path[MCODE_PATH_MAX];

    app_settings settings;
    mcode_store store;
    mcode_cli_status cli_status;
    mcode_cli_updates cli_updates;
    int8_t cli_auth[APP_AGENT_COUNT]; /* -1 unknown, 0 signed out, 1 signed in */
    bool gh_installed;
    bool gh_installing;
    int8_t gh_auth; /* -1 unknown, 0 signed out, 1 signed in */
    char gh_user[64];
    uint64_t auth_state_gen;
    bool auth_check_running;
    bool auth_check_done;
    uint64_t auth_check_result_gen;
    int8_t auth_check_results[APP_AGENT_COUNT];
    bool auth_check_gh_installed;
    int8_t auth_check_gh_auth;
    char auth_check_gh_user[64];
    mcode_thread_handle auth_check_thread;
    bool auth_check_thread_joinable;
    double last_auth_check_mono;
    double last_cli_update_check_mono;

    /* Active interactive remote CLI login (e.g. `agy login --no-browser` or `gh auth login --web`) */
    mcode_proc *login_proc;
    bool login_is_github;
    app_agent_kind login_agent;
    char login_requester[64];
    char login_url[1024];
    char login_code[32];
    bool login_url_sent;
    bool login_exited;
    int login_exit_code;
    mcode_str login_buf;

    /* Active remote GitHub CLI install */
    mcode_proc *gh_install_proc;
    bool gh_install_exited;
    int gh_install_exit_code;
    char gh_install_requester[64];

    /* Active remote git/gh clone */
    mcode_proc *clone_proc;
    char clone_requester[64];
    char clone_dest[MCODE_PATH_MAX];
    char clone_target[192];
    char clone_status[256];
    char clone_err[256];
    bool clone_status_dirty;
    bool clone_exited;
    int clone_exit_code;
    bool clone_canceled;
    double last_clone_push_mono;

    mcode_model_catalog models;
    mcode_command_catalog commands;
    mcode_usage_tracker usage;
    bool store_dirty;
    double last_save_mono;
    double last_stream_push_mono;

    mcode_mutex mu;
    bool stop;
    bool connected;
    mcode_conn conn;
    bool conn_active;

    serve_msg *inbox_head;
    serve_msg *inbox_tail;

    mcode_thread_handle net_thread;
    mcode_thread_handle work_thread;
    bool net_started;
    bool work_started;
};

static volatile sig_atomic_t g_cli_stop = 0;

static void serve_sig_handler(int sig) {
    (void)sig;
    g_cli_stop = 1;
}

static void inbox_push(mcode_serve *s, char *json, size_t len) {
    serve_msg *m = (serve_msg *)malloc(sizeof *m);
    if (!m) { free(json); return; }
    m->json = json;
    m->len = len;
    m->next = NULL;
    mcode_mutex_lock(&s->mu);
    if (s->inbox_tail) s->inbox_tail->next = m;
    else s->inbox_head = m;
    s->inbox_tail = m;
    mcode_mutex_unlock(&s->mu);
}

static serve_msg *inbox_pop_all(mcode_serve *s) {
    mcode_mutex_lock(&s->mu);
    serve_msg *head = s->inbox_head;
    s->inbox_head = NULL;
    s->inbox_tail = NULL;
    mcode_mutex_unlock(&s->mu);
    return head;
}

static bool serve_send_doc(mcode_serve *s, yyjson_mut_doc *doc) {
    size_t len = 0;
    char *wire = yyjson_mut_write(doc, 0, &len);
    if (!wire) return false;
    bool ok = false;
    mcode_mutex_lock(&s->mu);
    if (s->connected && s->conn_active) {
        ok = mcode_conn_send(&s->conn, wire, len);
    }
    mcode_mutex_unlock(&s->mu);
    free(wire);
    return ok;
}

static void serve_send_error(mcode_serve *s, const char *to, const char *req_id,
                             const char *message) {
    if (!to || !to[0]) return;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "error");
    yyjson_mut_obj_add_strcpy(doc, root, "to", to);
    if (req_id && req_id[0]) yyjson_mut_obj_add_strcpy(doc, root, "req_id", req_id);
    yyjson_mut_obj_add_strcpy(doc, root, "message", message ? message : "Request failed.");
    (void)serve_send_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

static void serve_send_notice(mcode_serve *s, const char *to, const char *tone,
                              const char *message) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "notice");
    yyjson_mut_obj_add_strcpy(doc, root, "to", (to && to[0]) ? to : "*");
    yyjson_mut_obj_add_strcpy(doc, root, "tone", (tone && tone[0]) ? tone : "info");
    yyjson_mut_obj_add_strcpy(doc, root, "message", message ? message : "");
    (void)serve_send_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

static const char *serve_home_dir(const mcode_serve *s) {
    if (s && s->opts.home_override[0]) return s->opts.home_override;
    return mcode_home_dir();
}

static bool env_vars_has_key(const char *env_vars, const char *key) {
    if (!env_vars || !key || !key[0]) return false;
    size_t klen = strlen(key);
    const char *p = env_vars;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (!*p) break;
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') ++eol;
        if ((size_t)(eol - p) > klen + 1 && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *val = p + klen + 1;
            while (val < eol && (*val == ' ' || *val == '\t')) ++val;
            if (val < eol) return true;
        }
        p = *eol ? eol + 1 : eol;
    }
    return false;
}

static void env_vars_upsert(char *buf, size_t cap, const char *key, const char *val) {
    if (!buf || cap == 0 || !key || !key[0] || !val) return;
    size_t klen = strlen(key);
    char out[2048];
    size_t pos = 0;
    bool replaced = false;
    const char *p = buf;
    while (*p) {
        const char *eol = p;
        while (*eol && *eol != '\n') ++eol;
        size_t llen = (size_t)(eol - p);
        while (llen > 0 && p[llen - 1] == '\r') --llen;
        const char *trim = p;
        while (trim < p + llen && (*trim == ' ' || *trim == '\t')) ++trim;
        size_t tlen = (size_t)((p + llen) - trim);
        if (tlen > klen && strncmp(trim, key, klen) == 0 && trim[klen] == '=') {
            if (!replaced) {
                pos += (size_t)snprintf(out + pos, sizeof out - pos, "%s%s=%s",
                                        pos ? "\n" : "", key, val);
                replaced = true;
            }
        } else if (llen > 0) {
            pos += (size_t)snprintf(out + pos, sizeof out - pos, "%s%.*s",
                                    pos ? "\n" : "", (int)llen, p);
        }
        p = (*eol == '\n') ? (eol + 1) : eol;
    }
    if (!replaced) {
        pos += (size_t)snprintf(out + pos, sizeof out - pos, "%s%s=%s",
                                pos ? "\n" : "", key, val);
    }
    snprintf(buf, cap, "%s", out);
}

static bool file_nonempty_json(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (n < 2) return false;
    buf[n] = '\0';
    for (size_t i = 0; i < n; ++i) {
        if (!isspace((unsigned char)buf[i])) return buf[i] == '{';
    }
    return false;
}

static int8_t probe_codex_auth(const mcode_serve *s) {
    if (env_vars_has_key(s->settings.mcode.env_vars, "OPENAI_API_KEY") ||
        (getenv("OPENAI_API_KEY") && getenv("OPENAI_API_KEY")[0])) {
        return 1;
    }
    const char *home = serve_home_dir(s);
    if (home && home[0]) {
        char p[MCODE_PATH_MAX];
        snprintf(p, sizeof p, "%s/.codex/auth.json", home);
        if (file_nonempty_json(p)) return 1;
    }
    return 0;
}

typedef struct {
    mcode_serve *srv;
    uint64_t start_gen;
    bool has_claude;
    bool has_agy;
    char claude_bin[APP_CLI_PATH_MAX];
    char agy_bin[APP_CLI_PATH_MAX];
    char env_vars[2048];
    char home[MCODE_PATH_MAX];
    bool has_home_override;
} auth_check_arg;

static void *auth_check_thread_fn(void *arg) {
    auth_check_arg *a = (auth_check_arg *)arg;
    mcode_serve *s = a->srv;
    int8_t res[APP_AGENT_COUNT] = { 0, 0, 0 };
    bool gh_inst = false;
    int8_t gh_auth = 0;
    char gh_user[64] = "";

    /* Codex: file / env check */
    res[APP_AGENT_CODEX] = probe_codex_auth(s);

    /* Claude: env / credentials file / `claude auth status` */
    if (env_vars_has_key(a->env_vars, "ANTHROPIC_API_KEY") ||
        env_vars_has_key(a->env_vars, "CLAUDE_CODE_OAUTH_TOKEN") ||
        (getenv("ANTHROPIC_API_KEY") && getenv("ANTHROPIC_API_KEY")[0]) ||
        (getenv("CLAUDE_CODE_OAUTH_TOKEN") && getenv("CLAUDE_CODE_OAUTH_TOKEN")[0])) {
        res[APP_AGENT_CLAUDE] = 1;
    } else if (a->home[0]) {
        char cp[MCODE_PATH_MAX];
        snprintf(cp, sizeof cp, "%s/.claude/.credentials.json", a->home);
        if (file_nonempty_json(cp)) res[APP_AGENT_CLAUDE] = 1;
    }
    if (res[APP_AGENT_CLAUDE] == 0 && a->has_claude && a->claude_bin[0]) {
        const char *argv[] = { a->claude_bin, "auth", "status", NULL };
        int ec = -1;
        char *out = NULL;
        size_t olen = 0;
        if (mcode_proc_run_capture(argv, NULL, true, &ec, &out, &olen) && out) {
            mcode_provider_quota q;
            memset(&q, 0, sizeof q);
            if (mcode_agent_parse_claude_auth_json(out, olen, &q) && q.logged_in) {
                res[APP_AGENT_CLAUDE] = 1;
            }
            free(out);
        }
    }

    /* Antigravity: GEMINI_API_KEY or `agy login --status` */
    if (env_vars_has_key(a->env_vars, "GEMINI_API_KEY") ||
        (getenv("GEMINI_API_KEY") && getenv("GEMINI_API_KEY")[0])) {
        res[APP_AGENT_AGY] = 1;
    } else if (a->has_agy && a->agy_bin[0]) {
        const char *argv[] = { a->agy_bin, "login", "--status", NULL };
        int ec = -1;
        char *out = NULL;
        size_t olen = 0;
        if (mcode_proc_run_capture(argv, NULL, true, &ec, &out, &olen)) {
            free(out);
            if (ec == 0) res[APP_AGENT_AGY] = 1;
        }
    }

    /* GitHub CLI: check presence + login status */
    {
        char gh_bin[512] = "";
        gh_inst = mcode_find_executable("gh", gh_bin, sizeof gh_bin);
        if (a->has_home_override && a->home[0]) {
            char tp[MCODE_PATH_MAX];
            snprintf(tp, sizeof tp, "%s/.gh_token_test", a->home);
            FILE *tf = fopen(tp, "rb");
            if (tf) {
                fclose(tf);
                gh_auth = 1;
                snprintf(gh_user, sizeof gh_user, "remote-gh-user");
            }
        } else if (gh_inst && gh_bin[0]) {
            const char *argv[] = { gh_bin, "api", "user", NULL };
            const char *env[] = { "GH_NO_UPDATE_NOTIFIER=1", "GH_PROMPT_DISABLED=1", NULL };
            int ec = -1;
            char *out = NULL;
            size_t olen = 0;
            if (mcode_proc_run_capture_env(argv, NULL, env, false, &ec, &out, &olen)) {
                if (ec == 0 && out && olen > 0) {
                    gh_auth = 1;
                    (void)mcode_github_parse_user_json(out, olen, gh_user, sizeof gh_user);
                }
                free(out);
            }
        }
    }

    mcode_mutex_lock(&s->mu);
    memcpy(s->auth_check_results, res, sizeof res);
    s->auth_check_gh_installed = gh_inst;
    s->auth_check_gh_auth = gh_auth;
    snprintf(s->auth_check_gh_user, sizeof s->auth_check_gh_user, "%s", gh_user);
    s->auth_check_result_gen = a->start_gen;
    s->auth_check_done = true;
    mcode_mutex_unlock(&s->mu);
    free(a);
    return NULL;
}

static void serve_start_auth_check(mcode_serve *s, bool force) {
    if (!s) return;
    double now = mcode_now_mono();
    if (!force && (now - s->last_auth_check_mono) < 15.0) return;
    mcode_mutex_lock(&s->mu);
    bool running = s->auth_check_running;
    mcode_mutex_unlock(&s->mu);
    if (running) return;
    if (s->auth_check_thread_joinable) {
        mcode_thread_join(s->auth_check_thread);
        s->auth_check_thread_joinable = false;
    }
    auth_check_arg *a = (auth_check_arg *)calloc(1, sizeof *a);
    if (!a) return;
    a->srv = s;
    a->start_gen = s->auth_state_gen;
    a->has_claude = s->cli_status.available[APP_AGENT_CLAUDE];
    a->has_agy = s->cli_status.available[APP_AGENT_AGY];
    snprintf(a->claude_bin, sizeof a->claude_bin, "%s", s->cli_status.resolved_path[APP_AGENT_CLAUDE]);
    snprintf(a->agy_bin, sizeof a->agy_bin, "%s", s->cli_status.resolved_path[APP_AGENT_AGY]);
    snprintf(a->env_vars, sizeof a->env_vars, "%s", s->settings.mcode.env_vars);
    const char *h = serve_home_dir(s);
    if (h) snprintf(a->home, sizeof a->home, "%s", h);
    a->has_home_override = (s->opts.home_override[0] != '\0');

    s->last_auth_check_mono = now;
    mcode_mutex_lock(&s->mu);
    s->auth_check_running = true;
    s->auth_check_done = false;
    mcode_mutex_unlock(&s->mu);
    if (mcode_thread_create(&s->auth_check_thread, auth_check_thread_fn, a)) {
        s->auth_check_thread_joinable = true;
    } else {
        mcode_mutex_lock(&s->mu);
        s->auth_check_running = false;
        mcode_mutex_unlock(&s->mu);
        free(a);
    }
}

static void extract_first_https_url(const char *text, char *out, size_t cap) {
    if (!text || !out || cap < 16) return;
    const char *p = strstr(text, "https://");
    if (!p) return;
    size_t i = 0;
    while (p[i] && i + 1 < cap) {
        unsigned char c = (unsigned char)p[i];
        if (isspace(c) || c == '"' || c == '\'' || c == '>' || c == ')' || c == ']' || c == 0x1b) {
            break;
        }
        out[i++] = (char)c;
    }
    out[i] = '\0';
}

static void login_proc_on_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    (void)is_stderr;
    mcode_serve *s = (mcode_serve *)user;
    if (!s || !data || len == 0) return;
    mcode_mutex_lock(&s->mu);
    if (s->login_buf.len < 16384) {
        mcode_str_append(&s->login_buf, data, len);
    }
    if (s->login_is_github) {
        mcode_github_parse_device_login(mcode_str_cstr(&s->login_buf),
                                        s->login_code, sizeof s->login_code,
                                        s->login_url, sizeof s->login_url);
    } else if (!s->login_url[0]) {
        extract_first_https_url(mcode_str_cstr(&s->login_buf), s->login_url, sizeof s->login_url);
    }
    mcode_mutex_unlock(&s->mu);
}

static void login_proc_on_exit(int exit_code, bool killed, void *user) {
    mcode_serve *s = (mcode_serve *)user;
    if (!s) return;
    mcode_mutex_lock(&s->mu);
    s->login_exit_code = killed ? -1 : exit_code;
    s->login_exited = true;
    mcode_mutex_unlock(&s->mu);
}

static void serve_stop_login_proc(mcode_serve *s) {
    if (!s || !s->login_proc) return;
    mcode_proc_kill(s->login_proc);
    mcode_proc_destroy(s->login_proc);
    s->login_proc = NULL;
    mcode_mutex_lock(&s->mu);
    s->login_is_github = false;
    s->login_url[0] = '\0';
    s->login_code[0] = '\0';
    s->login_url_sent = false;
    s->login_exited = false;
    mcode_str_clear(&s->login_buf);
    mcode_mutex_unlock(&s->mu);
}

static void gh_install_on_exit(int exit_code, bool killed, void *user) {
    mcode_serve *s = (mcode_serve *)user;
    if (!s) return;
    mcode_mutex_lock(&s->mu);
    s->gh_install_exit_code = killed ? -1 : exit_code;
    s->gh_install_exited = true;
    mcode_mutex_unlock(&s->mu);
}

static void serve_stop_gh_install_proc(mcode_serve *s) {
    if (!s || !s->gh_install_proc) return;
    mcode_proc_kill(s->gh_install_proc);
    mcode_proc_destroy(s->gh_install_proc);
    s->gh_install_proc = NULL;
    s->gh_installing = false;
    mcode_mutex_lock(&s->mu);
    s->gh_install_exited = false;
    mcode_mutex_unlock(&s->mu);
}

static void clone_proc_on_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    (void)is_stderr;
    mcode_serve *s = (mcode_serve *)user;
    if (!s || !data || len == 0) return;
    mcode_mutex_lock(&s->mu);
    size_t seg = 0;
    for (size_t i = 0; i <= len; ++i) {
        if (i == len || data[i] == '\r' || data[i] == '\n') {
            size_t a = seg, b = i;
            while (a < b && isspace((unsigned char)data[a])) ++a;
            while (b > a && isspace((unsigned char)data[b - 1])) --b;
            if (b > a) {
                size_t n = b - a;
                if (n >= sizeof s->clone_status) n = sizeof s->clone_status - 1;
                memcpy(s->clone_status, data + a, n);
                s->clone_status[n] = '\0';
                s->clone_status_dirty = true;
                if (strstr(s->clone_status, "fatal:") || strstr(s->clone_status, "ERROR:") ||
                    strstr(s->clone_status, "error:") || strstr(s->clone_status, "Permission denied") ||
                    strstr(s->clone_status, "Authentication failed") ||
                    strstr(s->clone_status, "could not read Username") ||
                    strstr(s->clone_status, "not found")) {
                    snprintf(s->clone_err, sizeof s->clone_err, "%s", s->clone_status);
                }
            }
            seg = i + 1;
        }
    }
    mcode_mutex_unlock(&s->mu);
}

static void clone_proc_on_exit(int exit_code, bool killed, void *user) {
    mcode_serve *s = (mcode_serve *)user;
    if (!s) return;
    mcode_mutex_lock(&s->mu);
    s->clone_exit_code = killed ? -1 : exit_code;
    s->clone_exited = true;
    mcode_mutex_unlock(&s->mu);
}

static void serve_stop_clone_proc(mcode_serve *s) {
    if (!s || !s->clone_proc) return;
    mcode_proc_kill(s->clone_proc);
    mcode_proc_destroy(s->clone_proc);
    s->clone_proc = NULL;
    mcode_mutex_lock(&s->mu);
    s->clone_exited = false;
    s->clone_status_dirty = false;
    s->clone_canceled = false;
    s->clone_status[0] = '\0';
    s->clone_err[0] = '\0';
    mcode_mutex_unlock(&s->mu);
}

static void serve_send_clone_done(mcode_serve *s, const char *to, bool ok,
                                  bool canceled, const char *err_msg) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "project.clone_done");
    yyjson_mut_obj_add_strcpy(doc, root, "to", (to && to[0]) ? to : "*");
    yyjson_mut_obj_add_bool(doc, root, "ok", ok);
    yyjson_mut_obj_add_bool(doc, root, "canceled", canceled);
    if (err_msg && err_msg[0]) yyjson_mut_obj_add_strcpy(doc, root, "error", err_msg);
    (void)serve_send_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

typedef struct {
    mcode_mutex mu;
    bool done;
    int exit_code;
    char last_err[256];
} stdin_run_state;

static void stdin_run_on_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    (void)is_stderr;
    stdin_run_state *st = (stdin_run_state *)user;
    if (!st || !data || len == 0) return;
    mcode_mutex_lock(&st->mu);
    size_t a = 0, b = len;
    while (a < b && isspace((unsigned char)data[a])) ++a;
    while (b > a && isspace((unsigned char)data[b - 1])) --b;
    if (b > a) {
        size_t n = b - a;
        if (n >= sizeof st->last_err) n = sizeof st->last_err - 1;
        memcpy(st->last_err, data + a, n);
        st->last_err[n] = '\0';
    }
    mcode_mutex_unlock(&st->mu);
}

static void stdin_run_on_exit(int exit_code, bool killed, void *user) {
    stdin_run_state *st = (stdin_run_state *)user;
    if (!st) return;
    mcode_mutex_lock(&st->mu);
    st->exit_code = killed ? -1 : exit_code;
    st->done = true;
    mcode_mutex_unlock(&st->mu);
}

static bool serve_run_with_stdin(const char *const *argv, const char *const *env,
                                 const char *stdin_data, size_t stdin_len,
                                 int *out_exit, char *err_out, size_t err_cap) {
    if (out_exit) *out_exit = -1;
    if (err_out && err_cap) err_out[0] = '\0';
    stdin_run_state st;
    memset(&st, 0, sizeof st);
    mcode_mutex_init(&st.mu);
    mcode_proc *p = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .env = env,
        .merge_stderr = true,
        .open_stdin = true,
        .on_bytes = stdin_run_on_bytes,
        .on_exit = stdin_run_on_exit,
        .user = &st,
    });
    if (!p) {
        mcode_mutex_destroy(&st.mu);
        return false;
    }
    if (stdin_data && stdin_len > 0) {
        (void)mcode_proc_write(p, stdin_data, stdin_len);
    }
    mcode_proc_close_stdin(p);
    for (int i = 0; i < 400; ++i) {
        mcode_mutex_lock(&st.mu);
        bool done = st.done;
        mcode_mutex_unlock(&st.mu);
        if (done) break;
        serve_sleep_ms(25);
    }
    mcode_proc_destroy_timeout(p, 500);
    mcode_mutex_lock(&st.mu);
    if (out_exit) *out_exit = st.done ? st.exit_code : -1;
    if (err_out && err_cap && st.last_err[0]) snprintf(err_out, err_cap, "%s", st.last_err);
    bool done = st.done;
    mcode_mutex_unlock(&st.mu);
    mcode_mutex_destroy(&st.mu);
    return done;
}

static void serve_send_state(mcode_serve *s, const char *to, const char *req_id) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "state.snapshot");
    yyjson_mut_obj_add_strcpy(doc, root, "to", (to && to[0]) ? to : "*");
    if (req_id && req_id[0]) yyjson_mut_obj_add_strcpy(doc, root, "req_id", req_id);

    mcode_cli_updates_snapshot upd;
    mcode_cli_updates_snapshot_get(&s->cli_updates, &upd);

    yyjson_mut_val *wk = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, wk, "id", s->worker_id);
    yyjson_mut_obj_add_strcpy(doc, wk, "name", s->worker_name);
    yyjson_mut_obj_add_str(doc, wk, "os", mcode_remote_os_tag());
    yyjson_mut_obj_add_strcpy(doc, wk, "hostname", s->hostname);
    yyjson_mut_val *clis = yyjson_mut_arr(doc);
    yyjson_mut_val *cli_inst = yyjson_mut_arr(doc);
    yyjson_mut_val *cli_upd = yyjson_mut_arr(doc);
    yyjson_mut_val *cli_upd_avail = yyjson_mut_arr(doc);
    yyjson_mut_val *cli_ver = yyjson_mut_arr(doc);
    yyjson_mut_val *cli_lat = yyjson_mut_arr(doc);
    yyjson_mut_val *cli_auth = yyjson_mut_arr(doc);
    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        yyjson_mut_arr_add_bool(doc, clis, s->cli_status.available[i]);
        yyjson_mut_arr_add_bool(doc, cli_inst, upd.items[i].installing);
        yyjson_mut_arr_add_bool(doc, cli_upd, upd.items[i].updating);
        yyjson_mut_arr_add_bool(doc, cli_upd_avail, upd.items[i].update_available);
        yyjson_mut_arr_add_strcpy(doc, cli_ver, upd.items[i].installed_version);
        yyjson_mut_arr_add_strcpy(doc, cli_lat, upd.items[i].latest_version);
        yyjson_mut_arr_add_int(doc, cli_auth, (int)s->cli_auth[i]);
    }
    yyjson_mut_obj_add_val(doc, wk, "clis", clis);
    yyjson_mut_obj_add_val(doc, wk, "cli_installing", cli_inst);
    yyjson_mut_obj_add_val(doc, wk, "cli_updating", cli_upd);
    yyjson_mut_obj_add_val(doc, wk, "cli_update_available", cli_upd_avail);
    yyjson_mut_obj_add_val(doc, wk, "cli_version", cli_ver);
    yyjson_mut_obj_add_val(doc, wk, "cli_latest", cli_lat);
    yyjson_mut_obj_add_val(doc, wk, "cli_auth", cli_auth);
    char def_dir[MCODE_PATH_MAX] = "";
    mcode_git_default_projects_dir(def_dir, sizeof def_dir);
    yyjson_mut_obj_add_strcpy(doc, wk, "default_project_dir", def_dir);
    yyjson_mut_obj_add_bool(doc, wk, "gh_installed", s->gh_installed);
    yyjson_mut_obj_add_bool(doc, wk, "gh_installing", s->gh_installing);
    yyjson_mut_obj_add_int(doc, wk, "gh_auth", (int)s->gh_auth);
    yyjson_mut_obj_add_strcpy(doc, wk, "gh_user", s->gh_user);
    yyjson_mut_obj_add_val(doc, root, "worker", wk);

    yyjson_mut_val *projs = yyjson_mut_arr(doc);
    for (int i = 0; i < s->store.project_count; ++i) {
        if (mcode_project_is_remote(&s->store.projects[i])) continue;
        yyjson_mut_arr_append(projs, mcode_remote_json_project(doc, &s->store.projects[i]));
    }
    yyjson_mut_obj_add_val(doc, root, "projects", projs);

    yyjson_mut_val *thrs = yyjson_mut_arr(doc);
    for (int i = 0; i < s->store.thread_count; ++i) {
        const mcode_thread *t = &s->store.threads[i];
        if (t->is_draft || mcode_thread_is_remote(t) || mcode_thread_is_comparison_child(t)) continue;
        yyjson_mut_arr_append(thrs, mcode_remote_json_thread_header(doc, t));
    }
    yyjson_mut_obj_add_val(doc, root, "threads", thrs);

    (void)serve_send_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

static void serve_send_thread_snapshot(mcode_serve *s, const mcode_thread *t,
                                       const char *to, const char *req_id) {
    if (!t) return;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "thread.snapshot");
    yyjson_mut_obj_add_strcpy(doc, root, "to", (to && to[0]) ? to : "*");
    if (req_id && req_id[0]) yyjson_mut_obj_add_strcpy(doc, root, "req_id", req_id);
    yyjson_mut_obj_add_val(doc, root, "thread", mcode_remote_json_thread_full(doc, t));
    (void)serve_send_doc(s, doc);
    yyjson_mut_doc_free(doc);
}

static void serve_save_store(mcode_serve *s, bool force) {
    if (!s->store_dirty && !force) return;
    double now = mcode_now_mono();
    if (!force && (now - s->last_save_mono) < 1.0) return;
    if (s->db_path[0]) {
        (void)mcode_store_save(&s->store, s->db_path);
    }
    s->store_dirty = false;
    s->last_save_mono = now;
}

static bool serve_start_turn(mcode_serve *s, mcode_thread *t, const char *prompt,
                             bool is_steer, char *err, size_t err_cap) {
    if (!t || !prompt || !prompt[0]) {
        if (err && err_cap) snprintf(err, err_cap, "Prompt is empty.");
        return false;
    }
    if (t->active_run) {
        if (err && err_cap) snprintf(err, err_cap, "Thread already has an active turn.");
        return false;
    }
    (void)mcode_store_ensure_turns_loaded(&s->store, t);

    bool should_auto_title = (t->turn_count == 0 &&
        (strcmp(t->title, "New thread") == 0 || t->title[0] == '\0'));
    t->state = MCODE_THREAD_ACTIVE;
    t->stop_requested = false;
    t->queue_paused = false;

    const mcode_project *proj = mcode_store_find_project(&s->store, t->project_id);
    if (!mcode_agent_start_ex(t, &s->settings, proj, &s->commands,
                              prompt, NULL, 0, err, err_cap)) {
        return false;
    }
    if (is_steer && t->turn_count > 0) {
        t->turns[t->turn_count - 1].steered = true;
    }
    if (should_auto_title) {
        const char *p = prompt;
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
        size_t n = 0;
        while (p[n] && p[n] != '\n' && p[n] != '\r' && n < 56) ++n;
        while (n > 0 && ((unsigned char)p[n] & 0xC0) == 0x80) --n;
        if (n > 0) {
            snprintf(t->title, sizeof t->title, "%.*s%s", (int)n, p, p[n] ? "..." : "");
        }
    }
    t->updated_at = mcode_now_epoch();
    t->turns_dirty = true;
    s->store_dirty = true;
    serve_save_store(s, true);
    return true;
}

static const char *jstr_or(yyjson_val *o, const char *k, const char *def) {
    yyjson_val *v = yyjson_obj_get(o, k);
    return yyjson_is_str(v) ? yyjson_get_str(v) : def;
}

static void handle_rpc(mcode_serve *s, const char *json, size_t len) {
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *type = jstr_or(root, "type", "");
    const char *from = jstr_or(root, "from", "");
    const char *req_id = jstr_or(root, "req_id", "");

    if (strcmp(type, "state.get") == 0) {
        mcode_agent_detect_clis(&s->settings, &s->cli_status);
        s->cli_auth[APP_AGENT_CODEX] = probe_codex_auth(s);
        serve_start_auth_check(s, false);
        double now = mcode_now_mono();
        if (!s->opts.skip_update_check &&
            (s->last_cli_update_check_mono <= 0.0 || (now - s->last_cli_update_check_mono) >= 1800.0)) {
            mcode_cli_updates_check_all(&s->cli_updates, &s->cli_status, false);
            s->last_cli_update_check_mono = now;
        }
        serve_send_state(s, from, req_id);
    } else if (strcmp(type, "cli.check_updates") == 0) {
        mcode_agent_detect_clis(&s->settings, &s->cli_status);
        s->cli_auth[APP_AGENT_CODEX] = probe_codex_auth(s);
        serve_start_auth_check(s, true);
        if (!s->opts.skip_update_check) {
            mcode_cli_updates_check_all(&s->cli_updates, &s->cli_status, false);
            s->last_cli_update_check_mono = mcode_now_mono();
        }
        serve_send_state(s, "*", NULL);
    } else if (strcmp(type, "cli.update") == 0) {
        yyjson_val *av = yyjson_obj_get(root, "agent");
        int ag = yyjson_is_int(av) ? yyjson_get_int(av) : -1;
        if (ag < 0 || ag >= APP_AGENT_COUNT) {
            serve_send_error(s, from, req_id, "Invalid CLI provider.");
        } else if (!mcode_cli_updates_start_install(&s->cli_updates, &s->cli_status,
                                                    (app_agent_kind)ag)) {
            char emsg[160];
            snprintf(emsg, sizeof emsg, "Could not start %s update on %s.",
                     mcode_agent_label((app_agent_kind)ag), s->worker_name);
            serve_send_error(s, from, req_id, emsg);
        } else {
            char msg[160];
            snprintf(msg, sizeof msg, "Updating %s on %s...",
                     mcode_agent_label((app_agent_kind)ag), s->worker_name);
            serve_send_notice(s, from, "info", msg);
            serve_send_state(s, "*", NULL);
        }
    } else if (strcmp(type, "cli.install") == 0) {
        yyjson_val *av = yyjson_obj_get(root, "agent");
        int ag = yyjson_is_int(av) ? yyjson_get_int(av) : -1;
        if (ag < 0 || ag >= APP_AGENT_COUNT) {
            serve_send_error(s, from, req_id, "Invalid CLI provider.");
        } else if (!mcode_cli_updates_start_fresh_install(&s->cli_updates, &s->settings,
                                                          (app_agent_kind)ag)) {
            char emsg[160];
            snprintf(emsg, sizeof emsg, "Could not start %s installer on %s.",
                     mcode_agent_label((app_agent_kind)ag), s->worker_name);
            serve_send_error(s, from, req_id, emsg);
        } else {
            char msg[160];
            snprintf(msg, sizeof msg, "Installing %s on %s...",
                     mcode_agent_label((app_agent_kind)ag), s->worker_name);
            serve_send_notice(s, from, "info", msg);
            serve_send_state(s, "*", NULL);
        }
    } else if (strcmp(type, "auth.sync_codex") == 0) {
        yyjson_val *cv = yyjson_obj_get(root, "content");
        const char *content = yyjson_is_str(cv) ? yyjson_get_str(cv) : NULL;
        size_t clen = yyjson_is_str(cv) ? yyjson_get_len(cv) : 0;
        if (!content || clen == 0 || clen > 256 * 1024) {
            serve_send_error(s, from, req_id, "Invalid Codex auth.json payload.");
        } else {
            yyjson_doc *check = yyjson_read(content, clen, 0);
            if (!check || !yyjson_is_obj(yyjson_doc_get_root(check))) {
                if (check) yyjson_doc_free(check);
                serve_send_error(s, from, req_id, "Codex auth.json must be a valid JSON object.");
            } else {
                yyjson_doc_free(check);
                const char *home = serve_home_dir(s);
                if (!home || !home[0]) {
                    serve_send_error(s, from, req_id, "Could not resolve remote home directory.");
                } else {
                    char dir[MCODE_PATH_MAX], dst[MCODE_PATH_MAX], tmp[MCODE_PATH_MAX];
                    snprintf(dir, sizeof dir, "%s/.codex", home);
                    snprintf(dst, sizeof dst, "%s/.codex/auth.json", home);
                    snprintf(tmp, sizeof tmp, "%s/.codex/auth.json.tmp", home);
                    bool ok = mcode_mkdir_p(dir);
                    if (ok) {
                        FILE *f = fopen(tmp, "wb");
                        ok = f && fwrite(content, 1, clen, f) == clen;
                        if (f && fclose(f) != 0) ok = false;
#ifndef _WIN32
                        if (ok) (void)chmod(tmp, 0600);
#endif
                        if (ok) {
#ifdef _WIN32
                            ok = MoveFileExA(tmp, dst, MOVEFILE_REPLACE_EXISTING) != 0;
#else
                            ok = rename(tmp, dst) == 0;
#endif
                        }
                        if (!ok) (void)remove(tmp);
                    }
                    if (!ok) {
                        serve_send_error(s, from, req_id, "Failed to write ~/.codex/auth.json on remote host.");
                    } else {
                        s->cli_auth[APP_AGENT_CODEX] = 1;
                        s->auth_state_gen++;
                        char msg[160];
                        snprintf(msg, sizeof msg, "Synced Codex auth.json to %s.", s->worker_name);
                        serve_send_notice(s, from, "success", msg);
                        serve_send_state(s, "*", NULL);
                    }
                }
            }
        }
    } else if (strcmp(type, "auth.sync_agy") == 0) {
        const char *cred = jstr_or(root, "credential", "");
        if (!cred[0]) {
            serve_send_error(s, from, req_id, "Antigravity credential payload is empty.");
        } else {
            bool ok = false;
            char kerr[192] = "";
            if (s->opts.home_override[0]) {
                /* Test isolation: validate + decode without mutating the developer's live Keychain */
                uint8_t dec[2560];
                size_t dlen = 0;
                if (mcode_agy_cred_decode(cred, dec, sizeof dec, &dlen)) {
                    char tp[MCODE_PATH_MAX];
                    snprintf(tp, sizeof tp, "%s/.agy_keyring_test", s->opts.home_override);
                    FILE *tf = fopen(tp, "wb");
                    ok = tf && fwrite(dec, 1, dlen, tf) == dlen;
                    if (tf && fclose(tf) != 0) ok = false;
                    memset(dec, 0, sizeof dec);
                } else {
                    snprintf(kerr, sizeof kerr, "Invalid Antigravity credential payload.");
                }
            } else {
                ok = mcode_agy_keyring_write(cred, kerr, sizeof kerr);
            }
            if (!ok) {
                serve_send_error(s, from, req_id,
                                 kerr[0] ? kerr : "Failed to import Antigravity credential on remote host.");
            } else {
                s->cli_auth[APP_AGENT_AGY] = 1;
                s->auth_state_gen++;
                char msg[160];
                snprintf(msg, sizeof msg, "Synced Antigravity auth to %s.", s->worker_name);
                serve_send_notice(s, from, "success", msg);
                serve_send_state(s, "*", NULL);
            }
        }
    } else if (strcmp(type, "auth.set_claude_token") == 0) {
        const char *tok = jstr_or(root, "token", "");
        while (*tok == ' ' || *tok == '\t' || *tok == '\r' || *tok == '\n') ++tok;
        if (!tok[0] || strlen(tok) > 1024) {
            serve_send_error(s, from, req_id, "Claude token is empty or too long.");
        } else {
            const char *var_name = (strncmp(tok, "sk-ant-api", 10) == 0)
                ? "ANTHROPIC_API_KEY" : "CLAUDE_CODE_OAUTH_TOKEN";
            env_vars_upsert(s->settings.mcode.env_vars, sizeof s->settings.mcode.env_vars,
                            var_name, tok);
            const char *spath = s->opts.settings_path[0] ? s->opts.settings_path : NULL;
            (void)app_settings_save(&s->settings, spath);
            s->cli_auth[APP_AGENT_CLAUDE] = 1;
            s->auth_state_gen++;
            char msg[160];
            snprintf(msg, sizeof msg, "Saved Claude token (%s) on %s.", var_name, s->worker_name);
            serve_send_notice(s, from, "success", msg);
            serve_send_state(s, "*", NULL);
        }
    } else if (strcmp(type, "auth.login_start") == 0) {
        yyjson_val *av = yyjson_obj_get(root, "agent");
        int ag = yyjson_is_int(av) ? yyjson_get_int(av) : -1;
        if (ag != APP_AGENT_AGY && ag != APP_AGENT_CODEX) {
            serve_send_error(s, from, req_id, "Interactive remote sign-in is only supported for Antigravity and Codex.");
        } else {
            mcode_agent_detect_clis(&s->settings, &s->cli_status);
            if (!s->cli_status.available[ag]) {
                serve_send_error(s, from, req_id, "Install the CLI on the remote machine first.");
            } else {
                serve_stop_login_proc(s);
                const char *bin = s->cli_status.resolved_path[ag];
                const char *argv_agy[] = { bin, "login", "--no-browser", NULL };
                const char *argv_codex[] = { bin, "login", "--device-auth", NULL };
                mcode_proc_desc pd;
                memset(&pd, 0, sizeof pd);
                pd.argv = (ag == APP_AGENT_AGY) ? argv_agy : argv_codex;
                pd.merge_stderr = true;
                pd.open_stdin = true;
                pd.on_bytes = login_proc_on_bytes;
                pd.on_exit = login_proc_on_exit;
                pd.user = s;
                s->login_agent = (app_agent_kind)ag;
                snprintf(s->login_requester, sizeof s->login_requester, "%s", from);
                s->login_proc = mcode_proc_spawn(&pd);
                if (!s->login_proc) {
                    serve_send_error(s, from, req_id, "Failed to launch remote login command.");
                }
            }
        }
    } else if (strcmp(type, "auth.login_code") == 0) {
        const char *code = jstr_or(root, "code", "");
        if (!s->login_proc) {
            serve_send_error(s, from, req_id, "No active remote sign-in session.");
        } else if (!code[0]) {
            serve_send_error(s, from, req_id, "Authorization code is empty.");
        } else {
            char line[1024];
            int n = snprintf(line, sizeof line, "%s\n", code);
            if (n > 0 && (size_t)n < sizeof line) {
                (void)mcode_proc_write(s->login_proc, line, (size_t)n);
            }
        }
    } else if (strcmp(type, "auth.login_cancel") == 0) {
        serve_stop_login_proc(s);
    } else if (strcmp(type, "gh.install") == 0) {
        char gh_bin[512] = "";
        if (s->gh_installing && s->gh_install_proc) {
            serve_send_notice(s, from, "info", "GitHub CLI installation is already in progress.");
        } else if (mcode_find_executable("gh", gh_bin, sizeof gh_bin)) {
            s->gh_installed = true;
            serve_start_auth_check(s, true);
            serve_send_notice(s, from, "info", "GitHub CLI is already installed on this machine.");
            serve_send_state(s, "*", NULL);
        } else {
            mcode_github_install_plan plan;
            mcode_github_detect_install_plan(&plan);
            if (!plan.can_run_direct || !plan.exe_path[0]) {
                char emsg[256];
                if (plan.cmd_display[0]) {
                    snprintf(emsg, sizeof emsg,
                             "Install GitHub CLI on %s by running: %s",
                             s->worker_name, plan.cmd_display);
                } else {
                    snprintf(emsg, sizeof emsg,
                             "Install GitHub CLI on %s from https://cli.github.com.",
                             s->worker_name);
                }
                serve_send_error(s, from, req_id, emsg);
            } else {
                const char *argv[10] = { NULL };
                const char *env[4] = { NULL };
#ifdef _WIN32
                if (strstr(plan.cmd_display, "winget") != NULL) {
                    argv[0] = plan.exe_path;
                    argv[1] = "install";
                    argv[2] = "--id";
                    argv[3] = "GitHub.cli";
                    argv[4] = "-e";
                    argv[5] = "--accept-source-agreements";
                    argv[6] = "--accept-package-agreements";
                    argv[7] = NULL;
                } else {
                    argv[0] = plan.exe_path;
                    argv[1] = "install";
                    argv[2] = "gh";
                    argv[3] = NULL;
                }
#else
                argv[0] = plan.exe_path;
                argv[1] = "install";
                argv[2] = "gh";
                argv[3] = NULL;
                env[0] = "HOMEBREW_NO_AUTO_UPDATE=1";
                env[1] = NULL;
#endif
                serve_stop_gh_install_proc(s);
                snprintf(s->gh_install_requester, sizeof s->gh_install_requester, "%s", from);
                s->gh_install_proc = mcode_proc_spawn(&(mcode_proc_desc){
                    .argv = argv,
                    .env = env[0] ? env : NULL,
                    .merge_stderr = true,
                    .on_exit = gh_install_on_exit,
                    .user = s,
                });
                if (!s->gh_install_proc) {
                    serve_send_error(s, from, req_id, "Could not start GitHub CLI installer.");
                } else {
                    s->gh_installing = true;
                    char msg[160];
                    snprintf(msg, sizeof msg, "Installing GitHub CLI on %s...", s->worker_name);
                    serve_send_notice(s, from, "info", msg);
                    serve_send_state(s, "*", NULL);
                }
            }
        }
    } else if (strcmp(type, "auth.sync_github") == 0) {
        const char *tok_in = jstr_or(root, "token", "");
        while (*tok_in && isspace((unsigned char)*tok_in)) ++tok_in;
        size_t tlen = strlen(tok_in);
        while (tlen > 0 && isspace((unsigned char)tok_in[tlen - 1])) --tlen;
        bool bad_tok = (tlen == 0 || tlen > 512);
        for (size_t i = 0; !bad_tok && i < tlen; ++i) {
            if (tok_in[i] == '\r' || tok_in[i] == '\n') bad_tok = true;
        }
        if (bad_tok) {
            serve_send_error(s, from, req_id, "Invalid GitHub token.");
        } else if (s->opts.home_override[0]) {
            /* Test isolation: store marker in home_override without mutating developer's gh keyring */
            char tp[MCODE_PATH_MAX];
            snprintf(tp, sizeof tp, "%s/.gh_token_test", s->opts.home_override);
            FILE *tf = fopen(tp, "wb");
            bool ok = tf && fwrite(tok_in, 1, tlen, tf) == tlen;
            if (tf && fclose(tf) != 0) ok = false;
#ifndef _WIN32
            if (ok) (void)chmod(tp, 0600);
#endif
            if (!ok) {
                serve_send_error(s, from, req_id, "Failed to save GitHub token on remote host.");
            } else {
                s->gh_installed = true;
                s->gh_auth = 1;
                snprintf(s->gh_user, sizeof s->gh_user, "remote-gh-user");
                s->auth_state_gen++;
                char msg[160];
                snprintf(msg, sizeof msg, "Synced GitHub auth to %s.", s->worker_name);
                serve_send_notice(s, from, "success", msg);
                serve_send_state(s, "*", NULL);
            }
        } else {
            char gh_bin[512] = "";
            if (!mcode_find_executable("gh", gh_bin, sizeof gh_bin)) {
                char emsg[192];
                snprintf(emsg, sizeof emsg,
                         "GitHub CLI (gh) is not installed on %s. Click Install gh first.",
                         s->worker_name);
                serve_send_error(s, from, req_id, emsg);
            } else {
                char line[520];
                snprintf(line, sizeof line, "%.*s\n", (int)tlen, tok_in);
                const char *argv[] = {
                    gh_bin, "auth", "login",
                    "--hostname", "github.com",
                    "--git-protocol", "https",
                    "--with-token", NULL
                };
                const char *env[] = { "GH_NO_UPDATE_NOTIFIER=1", "GH_PROMPT_DISABLED=1", NULL };
                int ec = -1;
                char gerr[256] = "";
                bool ran = serve_run_with_stdin(argv, env, line, strlen(line), &ec, gerr, sizeof gerr);
                memset(line, 0, sizeof line);
                if (!ran || ec != 0) {
                    serve_send_error(s, from, req_id,
                                     gerr[0] ? gerr : "Failed to save GitHub auth on remote host.");
                } else {
                    const char *sg_argv[] = { gh_bin, "auth", "setup-git", "--hostname", "github.com", NULL };
                    int sgec = -1;
                    char *sgout = NULL;
                    size_t sglen = 0;
                    if (mcode_proc_run_capture_env(sg_argv, NULL, env, true, &sgec, &sgout, &sglen)) {
                        free(sgout);
                    }
                    s->gh_installed = true;
                    s->gh_auth = 1;
                    s->auth_state_gen++;
                    serve_start_auth_check(s, true);
                    char msg[160];
                    snprintf(msg, sizeof msg, "Synced GitHub auth to %s.", s->worker_name);
                    serve_send_notice(s, from, "success", msg);
                    serve_send_state(s, "*", NULL);
                }
            }
        }
    } else if (strcmp(type, "auth.github_login_start") == 0) {
        char gh_bin[512] = "";
        if (!mcode_find_executable("gh", gh_bin, sizeof gh_bin)) {
            char emsg[192];
            snprintf(emsg, sizeof emsg,
                     "GitHub CLI (gh) is not installed on %s. Click Install gh first.",
                     s->worker_name);
            serve_send_error(s, from, req_id, emsg);
        } else {
            serve_stop_login_proc(s);
            const char *argv[] = {
                gh_bin, "auth", "login",
                "--hostname", "github.com",
                "--git-protocol", "https",
                "--web", NULL
            };
            const char *env[] = { "GH_NO_UPDATE_NOTIFIER=1", NULL };
            mcode_proc_desc pd;
            memset(&pd, 0, sizeof pd);
            pd.argv = argv;
            pd.env = env;
            pd.merge_stderr = true;
            pd.open_stdin = true;
            pd.on_bytes = login_proc_on_bytes;
            pd.on_exit = login_proc_on_exit;
            pd.user = s;
            s->login_is_github = true;
            snprintf(s->login_requester, sizeof s->login_requester, "%s", from);
            s->login_proc = mcode_proc_spawn(&pd);
            if (!s->login_proc) {
                s->login_is_github = false;
                serve_send_error(s, from, req_id, "Failed to start GitHub sign-in on remote machine.");
            }
        }
    } else if (strcmp(type, "project.clone") == 0) {
        const char *url_in = jstr_or(root, "url", "");
        const char *full_in = jstr_or(root, "full_name", "");
        const char *parent_in = jstr_or(root, "parent_dir", "");
        const char *folder_in = jstr_or(root, "folder_name", "");
        if (s->clone_proc) {
            serve_send_clone_done(s, from, false, false, "A clone is already in progress on this machine.");
        } else {
            char url[384] = "", full_name[192] = "", parent[MCODE_PATH_MAX] = "", folder[MCODE_NAME_MAX] = "";
            while (*url_in && isspace((unsigned char)*url_in)) ++url_in;
            size_t ulen = strlen(url_in);
            while (ulen > 0 && isspace((unsigned char)url_in[ulen - 1])) --ulen;
            snprintf(url, sizeof url, "%.*s", (int)ulen, url_in);

            while (*full_in && isspace((unsigned char)*full_in)) ++full_in;
            size_t flen = strlen(full_in);
            while (flen > 0 && isspace((unsigned char)full_in[flen - 1])) --flen;
            snprintf(full_name, sizeof full_name, "%.*s", (int)flen, full_in);

            while (*parent_in && isspace((unsigned char)*parent_in)) ++parent_in;
            size_t plen = strlen(parent_in);
            while (plen > 0 && isspace((unsigned char)parent_in[plen - 1])) --plen;
            if (plen > 0) snprintf(parent, sizeof parent, "%.*s", (int)plen, parent_in);
            else mcode_git_default_projects_dir(parent, sizeof parent);

            while (*folder_in && isspace((unsigned char)*folder_in)) ++folder_in;
            size_t follen = strlen(folder_in);
            while (follen > 0 && isspace((unsigned char)folder_in[follen - 1])) --follen;
            if (follen > 0) snprintf(folder, sizeof folder, "%.*s", (int)follen, folder_in);
            else if (url[0]) mcode_git_repo_name_from_url(url, folder, sizeof folder);
            else if (full_name[0]) {
                const char *sl = strrchr(full_name, '/');
                snprintf(folder, sizeof folder, "%s", sl ? sl + 1 : full_name);
            }

            if ((!url[0] && !full_name[0]) || url[0] == '-' || full_name[0] == '-') {
                serve_send_clone_done(s, from, false, false, "Invalid repository URL or identifier.");
            } else if (!parent[0]) {
                serve_send_clone_done(s, from, false, false, "Choose a destination folder.");
            } else if (!folder[0] || strcmp(folder, ".") == 0 || strcmp(folder, "..") == 0 ||
                       strchr(folder, '/') != NULL || strchr(folder, '\\') != NULL) {
                serve_send_clone_done(s, from, false, false, "Invalid folder name.");
            } else {
                char base[MCODE_PATH_MAX];
                if (parent[0] == '~' && (parent[1] == '/' || parent[1] == '\\' || parent[1] == '\0')) {
                    const char *h = serve_home_dir(s);
                    if (!h || !h[0]) {
                        base[0] = '\0';
                    } else {
                        snprintf(base, sizeof base, "%s%s", h, parent + 1);
                    }
                } else {
                    snprintf(base, sizeof base, "%s", parent);
                }
                size_t blen = strlen(base);
                while (blen > 1 && !(blen == 3 && base[1] == ':') &&
                       (base[blen - 1] == '/' || base[blen - 1] == '\\')) {
                    base[--blen] = '\0';
                }
                bool ends_sep = (blen > 0 && (base[blen - 1] == '/' || base[blen - 1] == '\\'));
#ifdef _WIN32
                const char *sep = ends_sep ? "" : "\\";
#else
                const char *sep = ends_sep ? "" : "/";
#endif
                char dest[MCODE_PATH_MAX];
                int dn = base[0] ? snprintf(dest, sizeof dest, "%s%s%s", base, sep, folder) : -1;
                if (dn <= 0 || (size_t)dn >= sizeof dest) {
                    serve_send_clone_done(s, from, false, false, "Destination path is invalid or too long.");
                } else {
                    struct stat st;
                    if (stat(dest, &st) == 0) {
                        bool matched_existing = false;
                        if (full_name[0]) {
                            bool is_repo = false;
                            char br[MCODE_BRANCH_MAX] = "", rem[512] = "";
                            char eslug[192] = "", tslug[192] = "";
                            for (size_t i = 0; full_name[i] && i + 1 < sizeof tslug; ++i) {
                                tslug[i] = (char)tolower((unsigned char)full_name[i]);
                                tslug[i + 1] = '\0';
                            }
                            if (mcode_git_inspect_repo(dest, &is_repo, br, sizeof br, rem, sizeof rem) &&
                                is_repo && mcode_github_extract_owner_repo(rem, eslug, sizeof eslug) &&
                                strcmp(eslug, tslug) == 0) {
                                matched_existing = true;
                            }
                        }
                        if (matched_existing) {
                            mcode_project *p = mcode_store_add_project(&s->store, dest, NULL);
                            if (p) {
                                (void)mcode_git_inspect_repo(p->path, &p->is_git_repo,
                                                             p->default_branch, sizeof p->default_branch,
                                                             p->remote_url, sizeof p->remote_url);
                                s->store_dirty = true;
                                serve_save_store(s, true);
                                serve_send_state(s, "*", req_id);
                                serve_send_clone_done(s, from, true, false, NULL);
                                char msg[256];
                                snprintf(msg, sizeof msg, "Opened existing %s on %s.", p->name, s->worker_name);
                                serve_send_notice(s, from, "success", msg);
                            } else {
                                serve_send_clone_done(s, from, false, false, "Could not register project.");
                            }
                        } else {
                            char emsg[256];
                            snprintf(emsg, sizeof emsg,
                                     "Folder already exists: %s (choose another location or use Open Folder).",
                                     folder);
                            serve_send_clone_done(s, from, false, false, emsg);
                        }
                    } else if (!mcode_mkdir_p(base)) {
                        serve_send_clone_done(s, from, false, false, "Could not create parent folder.");
                    } else {
                        char gh_bin[512] = "";
                        bool use_gh = full_name[0] &&
                                      mcode_find_executable("gh", gh_bin, sizeof gh_bin) &&
                                      (s->gh_auth == 1 || !url[0]);
                        const char *gh_argv[] = {
                            gh_bin, "repo", "clone", full_name, dest, "--", "--progress", NULL
                        };
                        const char *git_argv[] = {
                            "git", "clone", "--progress", "--", url, dest, NULL
                        };
                        const char *env[] = {
                            "GH_NO_UPDATE_NOTIFIER=1",
                            "GIT_TERMINAL_PROMPT=0",
                            NULL
                        };
                        mcode_mutex_lock(&s->mu);
                        snprintf(s->clone_requester, sizeof s->clone_requester, "%s", from);
                        snprintf(s->clone_dest, sizeof s->clone_dest, "%s", dest);
                        snprintf(s->clone_target, sizeof s->clone_target, "%s",
                                 full_name[0] ? full_name : folder);
                        snprintf(s->clone_status, sizeof s->clone_status, "Cloning %s...", s->clone_target);
                        s->clone_err[0] = '\0';
                        s->clone_status_dirty = true;
                        s->clone_exited = false;
                        s->clone_canceled = false;
                        mcode_mutex_unlock(&s->mu);
                        s->last_clone_push_mono = 0.0;

                        s->clone_proc = mcode_proc_spawn(&(mcode_proc_desc){
                            .argv = use_gh ? gh_argv : git_argv,
                            .env = env,
                            .merge_stderr = true,
                            .on_bytes = clone_proc_on_bytes,
                            .on_exit = clone_proc_on_exit,
                            .user = s,
                        });
                        if (!s->clone_proc) {
                            serve_send_clone_done(s, from, false, false,
                                                  "Could not start git/gh clone on remote machine.");
                        }
                    }
                }
            }
        }
    } else if (strcmp(type, "project.clone_cancel") == 0) {
        if (s->clone_proc) {
            mcode_mutex_lock(&s->mu);
            s->clone_canceled = true;
            mcode_mutex_unlock(&s->mu);
            mcode_proc_stop(s->clone_proc);
        }
    } else if (strcmp(type, "project.add") == 0) {
        const char *path = jstr_or(root, "path", "");
        const char *name = jstr_or(root, "name", "");
        if (!path[0]) {
            serve_send_error(s, from, req_id, "Project path is required.");
        } else {
            mcode_project *p = mcode_store_add_project(&s->store, path, name);
            if (!p) {
                serve_send_error(s, from, req_id, "Could not add project.");
            } else {
                (void)mcode_git_inspect_repo(p->path, &p->is_git_repo,
                                             p->default_branch, sizeof p->default_branch,
                                             p->remote_url, sizeof p->remote_url);
                s->store_dirty = true;
                serve_save_store(s, true);
                serve_send_state(s, "*", req_id);
            }
        }
    } else if (strcmp(type, "project.create") == 0) {
        const char *parent_in = jstr_or(root, "parent_dir", "");
        const char *name = jstr_or(root, "name", "");
        yyjson_val *igv = yyjson_obj_get(root, "init_git");
        bool init_git = yyjson_is_bool(igv) ? yyjson_get_bool(igv) : true;
        char parent_buf[MCODE_PATH_MAX] = "";
        const char *parent = parent_in;
        if (!parent[0]) {
            mcode_git_default_projects_dir(parent_buf, sizeof parent_buf);
            parent = parent_buf;
        }
        char created_path[MCODE_PATH_MAX] = "";
        char err[256] = "";
        if (!mcode_git_create_project_dir(parent, name, init_git,
                                          created_path, sizeof created_path,
                                          err, sizeof err)) {
            serve_send_error(s, from, req_id, err[0] ? err : "Could not create project folder.");
        } else {
            while (*name == ' ' || *name == '\t' || *name == '\r' || *name == '\n') ++name;
            size_t nlen = strlen(name);
            while (nlen > 0 && (name[nlen - 1] == ' ' || name[nlen - 1] == '\t' ||
                                name[nlen - 1] == '\r' || name[nlen - 1] == '\n')) {
                --nlen;
            }
            char clean_name[MCODE_NAME_MAX];
            snprintf(clean_name, sizeof clean_name, "%.*s", (int)nlen, name);
            mcode_project *p = mcode_store_add_project(&s->store, created_path, clean_name);
            if (!p) {
                serve_send_error(s, from, req_id, "Could not add created project.");
            } else {
                (void)mcode_git_inspect_repo(p->path, &p->is_git_repo,
                                             p->default_branch, sizeof p->default_branch,
                                             p->remote_url, sizeof p->remote_url);
                s->store_dirty = true;
                serve_save_store(s, true);
                serve_send_state(s, "*", req_id);
                char msg[256];
                snprintf(msg, sizeof msg, "Created project %s on %s.", p->name, s->worker_name);
                serve_send_notice(s, from, "success", msg);
            }
        }
    } else if (strcmp(type, "project.remove") == 0) {
        const char *pid = jstr_or(root, "project_id", "");
        if (pid[0] && mcode_store_remove_project(&s->store, pid)) {
            for (int i = s->store.thread_count - 1; i >= 0; --i) {
                if (strcmp(s->store.threads[i].project_id, pid) == 0) {
                    if (s->store.threads[i].active_run) {
                        mcode_agent_destroy(s->store.threads[i].active_run);
                        s->store.threads[i].active_run = NULL;
                    }
                    mcode_store_remove_thread(&s->store, s->store.threads[i].id);
                }
            }
            s->store_dirty = true;
            serve_save_store(s, true);
            serve_send_state(s, "*", req_id);
        }
    } else if (strcmp(type, "project.rename") == 0) {
        const char *pid = jstr_or(root, "project_id", "");
        const char *name = jstr_or(root, "name", "");
        while (*name == ' ' || *name == '\t' || *name == '\r' || *name == '\n') ++name;
        size_t nlen = strlen(name);
        while (nlen > 0 && (name[nlen - 1] == ' ' || name[nlen - 1] == '\t' ||
                            name[nlen - 1] == '\r' || name[nlen - 1] == '\n')) {
            --nlen;
        }
        mcode_project *p = pid[0] ? mcode_store_find_project(&s->store, pid) : NULL;
        if (!p) {
            serve_send_error(s, from, req_id, "Project not found on remote host.");
        } else if (nlen == 0) {
            serve_send_error(s, from, req_id, "Project name cannot be empty.");
        } else {
            snprintf(p->name, sizeof p->name, "%.*s", (int)nlen, name);
            s->store.revision++;
            s->store_dirty = true;
            serve_save_store(s, true);
            serve_send_state(s, "*", req_id);
        }
    } else if (strcmp(type, "thread.create") == 0) {
        const char *pid = jstr_or(root, "project_id", "");
        const char *title = jstr_or(root, "title", "New thread");
        const char *model = jstr_or(root, "model", "");
        const char *effort = jstr_or(root, "reasoning_effort", "");
        const char *prompt = jstr_or(root, "prompt", "");
        yyjson_val *av = yyjson_obj_get(root, "agent");
        app_agent_kind agent = (yyjson_is_int(av) && yyjson_get_int(av) >= 0 &&
                                yyjson_get_int(av) < APP_AGENT_COUNT)
            ? (app_agent_kind)yyjson_get_int(av)
            : (s->cli_status.available[APP_AGENT_CODEX] ? APP_AGENT_CODEX : s->settings.mcode.default_agent);
        yyjson_val *pmv = yyjson_obj_get(root, "perm_mode");
        mcode_permission_mode pm = (yyjson_is_int(pmv) && yyjson_get_int(pmv) >= 0 &&
                                    yyjson_get_int(pmv) < APP_PERM_COUNT)
            ? (mcode_permission_mode)yyjson_get_int(pmv)
            : app_settings_effective_perm_mode(&s->settings);
        mcode_project *proj = mcode_store_find_project(&s->store, pid);
        if (!proj) {
            serve_send_error(s, from, req_id, "Project not found on remote host.");
        } else {
            mcode_thread *t = mcode_store_add_thread(&s->store, proj, title, agent, model,
                                                     pm == MCODE_PERM_FULL_ACCESS,
                                                     proj->path, proj->default_branch);
            if (!t) {
                serve_send_error(s, from, req_id, "Could not create thread.");
            } else {
                t->perm_mode = pm;
                if (effort[0]) {
                    snprintf(t->reasoning_effort, sizeof t->reasoning_effort, "%s", effort);
                }
                if (prompt[0]) {
                    char err[256] = "";
                    if (!serve_start_turn(s, t, prompt, false, err, sizeof err)) {
                        mcode_store_remove_thread(&s->store, t->id);
                        serve_send_error(s, from, req_id, err[0] ? err : "Could not start agent turn.");
                    } else {
                        serve_send_thread_snapshot(s, t, "*", req_id);
                        serve_send_state(s, "*", NULL);
                    }
                } else {
                    s->store_dirty = true;
                    serve_save_store(s, true);
                    serve_send_state(s, "*", NULL);
                    serve_send_thread_snapshot(s, t, from, req_id);
                }
            }
        }
    } else if (strcmp(type, "thread.get") == 0) {
        const char *tid = jstr_or(root, "thread_id", "");
        mcode_thread *t = mcode_store_find_or_load_thread(&s->store, tid);
        if (!t) {
            serve_send_error(s, from, req_id, "Thread not found on remote host.");
        } else {
            (void)mcode_store_ensure_turns_loaded(&s->store, t);
            serve_send_thread_snapshot(s, t, from, req_id);
        }
    } else if (strcmp(type, "thread.delete") == 0) {
        const char *tid = jstr_or(root, "thread_id", "");
        mcode_thread *t = mcode_store_find_thread(&s->store, tid);
        if (t) {
            if (t->active_run) {
                mcode_agent_destroy(t->active_run);
                t->active_run = NULL;
            }
            mcode_store_remove_thread(&s->store, tid);
            s->store_dirty = true;
            serve_save_store(s, true);
            serve_send_state(s, "*", req_id);
        }
    } else if (strcmp(type, "turn.start") == 0) {
        const char *tid = jstr_or(root, "thread_id", "");
        const char *prompt = jstr_or(root, "prompt", "");
        mcode_thread *t = mcode_store_find_or_load_thread(&s->store, tid);
        if (!t) {
            serve_send_error(s, from, req_id, "Thread not found on remote host.");
        } else {
            yyjson_val *av = yyjson_obj_get(root, "agent");
            if (yyjson_is_int(av) && yyjson_get_int(av) >= 0 && yyjson_get_int(av) < APP_AGENT_COUNT) {
                t->agent = (app_agent_kind)yyjson_get_int(av);
            }
            yyjson_val *mv = yyjson_obj_get(root, "model");
            if (yyjson_is_str(mv)) snprintf(t->model, sizeof t->model, "%s", yyjson_get_str(mv));
            yyjson_val *ev = yyjson_obj_get(root, "reasoning_effort");
            if (yyjson_is_str(ev)) snprintf(t->reasoning_effort, sizeof t->reasoning_effort, "%s", yyjson_get_str(ev));
            yyjson_val *pmv = yyjson_obj_get(root, "perm_mode");
            if (yyjson_is_int(pmv) && yyjson_get_int(pmv) >= 0 && yyjson_get_int(pmv) < APP_PERM_COUNT) {
                t->perm_mode = (mcode_permission_mode)yyjson_get_int(pmv);
                t->auto_approve = (t->perm_mode == MCODE_PERM_FULL_ACCESS);
            }
            char err[256] = "";
            if (!serve_start_turn(s, t, prompt, false, err, sizeof err)) {
                serve_send_error(s, from, req_id, err[0] ? err : "Could not start agent turn.");
            } else {
                serve_send_thread_snapshot(s, t, "*", req_id);
                serve_send_state(s, "*", NULL);
            }
        }
    } else if (strcmp(type, "turn.steer") == 0) {
        const char *tid = jstr_or(root, "thread_id", "");
        const char *prompt = jstr_or(root, "prompt", "");
        mcode_thread *t = mcode_store_find_thread(&s->store, tid);
        if (!t) {
            serve_send_error(s, from, req_id, "Thread not found.");
        } else if (!t->active_run) {
            char err[256] = "";
            if (!serve_start_turn(s, t, prompt, false, err, sizeof err)) {
                serve_send_error(s, from, req_id, err[0] ? err : "Could not start agent turn.");
            } else {
                serve_send_thread_snapshot(s, t, "*", req_id);
                serve_send_state(s, "*", NULL);
            }
        } else {
            mcode_steer_result res = mcode_agent_steer(t->active_run, t, &s->commands, prompt, NULL, 0);
            if (res == MCODE_STEER_INJECTED) {
                if (t->turn_count > 0) {
                    mcode_turn *ct = &t->turns[t->turn_count - 1];
                    mcode_turn_finish_reasoning(ct);
                    mcode_block *b = mcode_turn_add_block(ct, MCODE_BLOCK_STEER);
                    if (b) mcode_str_set(&b->text, prompt);
                }
                snprintf(t->status_text, sizeof t->status_text, "Steering...");
                t->turns_dirty = true;
                s->store_dirty = true;
            } else if (res == MCODE_STEER_INTERRUPTING) {
                mcode_str_set(&t->pending_steer, prompt);
                t->steer_pending = true;
                snprintf(t->status_text, sizeof t->status_text, "Steering — redirecting...");
            }
            serve_send_thread_snapshot(s, t, "*", req_id);
        }
    } else if (strcmp(type, "turn.stop") == 0) {
        const char *tid = jstr_or(root, "thread_id", "");
        mcode_thread *t = mcode_store_find_thread(&s->store, tid);
        if (t && t->active_run) {
            t->stop_requested = true;
            t->steer_pending = false;
            mcode_str_clear(&t->pending_steer);
            mcode_agent_stop(t->active_run);
            snprintf(t->status_text, sizeof t->status_text, "Stopping...");
            serve_send_thread_snapshot(s, t, "*", req_id);
        }
    } else if (strcmp(type, "turn.approve") == 0) {
        const char *tid = jstr_or(root, "thread_id", "");
        yyjson_val *dv = yyjson_obj_get(root, "decision");
        mcode_approval_decision dec = yyjson_is_int(dv)
            ? (mcode_approval_decision)yyjson_get_int(dv)
            : MCODE_APPROVAL_DENY;
        mcode_thread *t = mcode_store_find_thread(&s->store, tid);
        if (t && t->active_run && t->pending_approval.active) {
            (void)mcode_agent_respond_approval(t->active_run, t, dec);
            serve_send_thread_snapshot(s, t, "*", req_id);
            serve_send_state(s, "*", NULL);
        }
    } else if (strcmp(type, "turn.question") == 0) {
        const char *tid = jstr_or(root, "thread_id", "");
        bool submit = yyjson_is_bool(yyjson_obj_get(root, "submit"))
            ? yyjson_get_bool(yyjson_obj_get(root, "submit")) : false;
        mcode_thread *t = mcode_store_find_thread(&s->store, tid);
        if (t && t->pending_question.active) {
            mcode_remote_apply_question_answers(&t->pending_question,
                                                yyjson_obj_get(root, "answers"));
            if (submit && t->pending_question.is_async) {
                mcode_str ans;
                mcode_str_init(&ans);
                bool has_ans = mcode_question_format_answers(&t->pending_question, &ans);
                memset(&t->pending_question, 0, sizeof t->pending_question);
                if (has_ans && t->active_run) {
                    (void)mcode_agent_steer(t->active_run, t, &s->commands,
                                            mcode_str_cstr(&ans), NULL, 0);
                } else if (has_ans) {
                    char err[128] = "";
                    (void)serve_start_turn(s, t, mcode_str_cstr(&ans), false, err, sizeof err);
                }
                mcode_str_free(&ans);
            } else if (t->active_run) {
                (void)mcode_agent_respond_question(t->active_run, t, submit);
            } else {
                memset(&t->pending_question, 0, sizeof t->pending_question);
            }
            serve_send_thread_snapshot(s, t, "*", req_id);
            serve_send_state(s, "*", NULL);
        }
    }

    yyjson_doc_free(doc);
}

static void *serve_net_thread_fn(void *arg) {
    mcode_serve *s = (mcode_serve *)arg;
    int backoff_ms = 1000;

    for (;;) {
        mcode_mutex_lock(&s->mu);
        bool stopping = s->stop;
        mcode_mutex_unlock(&s->mu);
        if (stopping) break;

        char err[160] = "";
        mcode_sock fd = mcode_net_connect(s->host, s->port, 5000, err, sizeof err);
        if (fd == MCODE_SOCK_INVALID) {
            if (s->opts.verbose) {
                fprintf(stderr, "[mcode-serve] connect %s:%d failed (%s); retrying in %ds\n",
                        s->host, s->port, err, backoff_ms / 1000);
            }
            for (int waited = 0; waited < backoff_ms; waited += 100) {
                mcode_mutex_lock(&s->mu);
                stopping = s->stop;
                mcode_mutex_unlock(&s->mu);
                if (stopping) return NULL;
                serve_sleep_ms(100);
            }
            if (backoff_ms < 15000) backoff_ms *= 2;
            if (backoff_ms > 15000) backoff_ms = 15000;
            continue;
        }

        mcode_conn c;
        if (!mcode_conn_handshake_client(fd, s->opts.auth_key, 5000, &c, err, sizeof err)) {
            if (s->opts.verbose) {
                fprintf(stderr, "[mcode-serve] handshake failed: %s\n", err);
            }
            for (int waited = 0; waited < backoff_ms; waited += 100) {
                mcode_mutex_lock(&s->mu);
                stopping = s->stop;
                mcode_mutex_unlock(&s->mu);
                if (stopping) return NULL;
                serve_sleep_ms(100);
            }
            if (backoff_ms < 15000) backoff_ms *= 2;
            continue;
        }

        /* Send worker hello */
        yyjson_mut_doc *hdoc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *hroot = yyjson_mut_obj(hdoc);
        yyjson_mut_doc_set_root(hdoc, hroot);
        yyjson_mut_obj_add_str(hdoc, hroot, "type", "hello");
        yyjson_mut_obj_add_str(hdoc, hroot, "role", "worker");
        yyjson_mut_obj_add_strcpy(hdoc, hroot, "id", s->worker_id);
        yyjson_mut_obj_add_strcpy(hdoc, hroot, "name", s->worker_name);
        yyjson_mut_obj_add_str(hdoc, hroot, "os", mcode_remote_os_tag());
        yyjson_mut_obj_add_strcpy(hdoc, hroot, "hostname", s->hostname);
        size_t hlen = 0;
        char *hjson = yyjson_mut_write(hdoc, 0, &hlen);
        yyjson_mut_doc_free(hdoc);
        bool sent = hjson && mcode_conn_send(&c, hjson, hlen);
        free(hjson);

        if (!sent) {
            mcode_conn_destroy(&c);
            continue;
        }

        backoff_ms = 1000;
        mcode_mutex_lock(&s->mu);
        s->conn = c;
        s->conn_active = true;
        s->connected = true;
        mcode_mutex_unlock(&s->mu);

        if (s->opts.verbose) {
            fprintf(stderr, "[mcode-serve] connected to relay %s:%d as '%s' (id=%s)\n",
                    s->host, s->port, s->worker_name, s->worker_id);
            fflush(stderr);
        }

        int idle_ms = 0;
        for (;;) {
            mcode_mutex_lock(&s->mu);
            stopping = s->stop;
            mcode_mutex_unlock(&s->mu);
            if (stopping) break;

            char *buf = NULL;
            size_t len = 0;
            int r = mcode_conn_recv(&s->conn, 250, &buf, &len);
            if (r == 0) {
                idle_ms += 250;
                if (idle_ms >= 20000) {
                    static const char ping_msg[] = "{\"type\":\"ping\"}";
                    if (!mcode_conn_send(&s->conn, ping_msg, sizeof(ping_msg) - 1)) break;
                    idle_ms = 0;
                }
                continue;
            }
            if (r < 0 || !buf) break;
            idle_ms = 0;

            /* Fast-path ping/pong right on net thread */
            if (len < 64 && strstr(buf, "\"ping\"")) {
                static const char pong_msg[] = "{\"type\":\"pong\"}";
                (void)mcode_conn_send(&s->conn, pong_msg, sizeof(pong_msg) - 1);
                free(buf);
                continue;
            }
            if (len < 64 && strstr(buf, "\"pong\"")) {
                free(buf);
                continue;
            }
            inbox_push(s, buf, len);
        }

        mcode_mutex_lock(&s->mu);
        s->connected = false;
        s->conn_active = false;
        mcode_conn_destroy(&s->conn);
        stopping = s->stop;
        mcode_mutex_unlock(&s->mu);

        if (!stopping && s->opts.verbose) {
            fprintf(stderr, "[mcode-serve] disconnected from relay; reconnecting...\n");
        }
    }
    return NULL;
}

static void *serve_work_thread_fn(void *arg) {
    mcode_serve *s = (mcode_serve *)arg;

    for (;;) {
        mcode_mutex_lock(&s->mu);
        bool stopping = s->stop;
        mcode_mutex_unlock(&s->mu);
        if (stopping) break;

        /* 1. Drain incoming RPCs */
        serve_msg *msgs = inbox_pop_all(s);
        while (msgs) {
            serve_msg *next = msgs->next;
            handle_rpc(s, msgs->json, msgs->len);
            free(msgs->json);
            free(msgs);
            msgs = next;
        }

        /* 2. Poll active agent runs (continues even while relay is disconnected!) */
        double now = mcode_now_mono();
        for (int i = 0; i < s->store.thread_count; ++i) {
            mcode_thread *t = &s->store.threads[i];
            if (!t->active_run) continue;

            bool had_approval = t->pending_approval.active;
            bool had_question = t->pending_question.active;
            bool finished = false;
            bool changed = mcode_agent_poll(t->active_run, t, &s->usage, &s->commands, &finished);
            bool urgent = finished ||
                          (had_approval != t->pending_approval.active) ||
                          (had_question != t->pending_question.active);

            if (finished) {
                mcode_agent_destroy(t->active_run);
                t->active_run = NULL;
                bool was_stopped = t->stop_requested;
                t->stop_requested = false;
                t->turns_dirty = true;
                s->store_dirty = true;

                if (!was_stopped && t->steer_pending && t->pending_steer.len > 0) {
                    char *sp = strdup(mcode_str_cstr(&t->pending_steer));
                    t->steer_pending = false;
                    mcode_str_clear(&t->pending_steer);
                    if (sp) {
                        char err[128] = "";
                        (void)serve_start_turn(s, t, sp, true, err, sizeof err);
                        free(sp);
                    }
                }
                serve_save_store(s, true);
            } else if (changed) {
                t->turns_dirty = true;
                s->store_dirty = true;
            }

            if (urgent) {
                serve_send_thread_snapshot(s, t, "*", NULL);
                serve_send_state(s, "*", NULL);
                s->last_stream_push_mono = now;
            } else if (changed && (now - s->last_stream_push_mono) >= 0.065) {
                serve_send_thread_snapshot(s, t, "*", NULL);
                s->last_stream_push_mono = now;
            }
        }

        /* 3. Poll CLI fresh-install / update jobs, async auth status check, and interactive login */
        if (mcode_cli_updates_poll(&s->cli_updates, &s->cli_status)) {
            mcode_cli_update_result res;
            while (mcode_cli_updates_take_result(&s->cli_updates, &res)) {
                mcode_agent_detect_clis(&s->settings, &s->cli_status);
                s->cli_auth[APP_AGENT_CODEX] = probe_codex_auth(s);
                serve_start_auth_check(s, true);
                char msg[256];
                snprintf(msg, sizeof msg, "%s: %s", s->worker_name,
                         res.message[0] ? res.message
                                        : (res.ok ? (res.fresh_install ? "CLI installed." : "CLI updated.")
                                                  : "CLI operation failed."));
                serve_send_notice(s, "*", res.ok ? "success" : "danger", msg);
            }
            serve_send_state(s, "*", NULL);
        }

        bool auth_ready = false;
        uint64_t auth_gen = 0;
        int8_t auth_res[APP_AGENT_COUNT] = {0};
        bool gh_inst_res = false;
        int8_t gh_auth_res = -1;
        char gh_user_res[64] = "";
        mcode_mutex_lock(&s->mu);
        if (s->auth_check_done) {
            memcpy(auth_res, s->auth_check_results, sizeof auth_res);
            gh_inst_res = s->auth_check_gh_installed;
            gh_auth_res = s->auth_check_gh_auth;
            snprintf(gh_user_res, sizeof gh_user_res, "%s", s->auth_check_gh_user);
            auth_gen = s->auth_check_result_gen;
            s->auth_check_done = false;
            s->auth_check_running = false;
            auth_ready = true;
        }
        mcode_mutex_unlock(&s->mu);
        if (auth_ready && auth_gen == s->auth_state_gen) {
            bool auth_changed = memcmp(s->cli_auth, auth_res, sizeof auth_res) != 0 ||
                                s->gh_installed != gh_inst_res ||
                                s->gh_auth != gh_auth_res ||
                                strcmp(s->gh_user, gh_user_res) != 0;
            memcpy(s->cli_auth, auth_res, sizeof auth_res);
            s->gh_installed = gh_inst_res;
            s->gh_auth = gh_auth_res;
            snprintf(s->gh_user, sizeof s->gh_user, "%s", gh_user_res);
            if (auth_changed) serve_send_state(s, "*", NULL);
        }

        if (s->login_proc) {
            char send_url[1024] = "";
            char send_code[32] = "";
            bool is_gh = false;
            bool exited = false;
            int exit_code = -1;
            mcode_mutex_lock(&s->mu);
            is_gh = s->login_is_github;
            if (is_gh) {
                if (s->login_code[0] && !s->login_url_sent) {
                    snprintf(send_code, sizeof send_code, "%s", s->login_code);
                    snprintf(send_url, sizeof send_url, "%s",
                             s->login_url[0] ? s->login_url : "https://github.com/login/device");
                    s->login_url_sent = true;
                }
            } else if (s->login_url[0] && !s->login_url_sent) {
                snprintf(send_url, sizeof send_url, "%s", s->login_url);
                s->login_url_sent = true;
            }
            if (s->login_exited) {
                exited = true;
                exit_code = s->login_exit_code;
            }
            mcode_mutex_unlock(&s->mu);

            if (send_url[0]) {
                yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *proot = yyjson_mut_obj(pdoc);
                yyjson_mut_doc_set_root(pdoc, proot);
                yyjson_mut_obj_add_str(pdoc, proot, "type", "auth.login_prompt");
                yyjson_mut_obj_add_strcpy(pdoc, proot, "to", s->login_requester);
                yyjson_mut_obj_add_bool(pdoc, proot, "is_github", is_gh);
                if (!is_gh) yyjson_mut_obj_add_int(pdoc, proot, "agent", (int)s->login_agent);
                yyjson_mut_obj_add_strcpy(pdoc, proot, "url", send_url);
                if (send_code[0]) yyjson_mut_obj_add_strcpy(pdoc, proot, "code", send_code);
                yyjson_mut_obj_add_bool(pdoc, proot, "needs_code", !is_gh && s->login_agent == APP_AGENT_AGY);
                (void)serve_send_doc(s, pdoc);
                yyjson_mut_doc_free(pdoc);
            }
            if (exited) {
                app_agent_kind ag = s->login_agent;
                char req_to[64];
                snprintf(req_to, sizeof req_to, "%s", s->login_requester);
                serve_stop_login_proc(s);
                bool ok = (exit_code == 0);
                if (is_gh) {
                    if (ok) {
                        char gh_bin[512] = "";
                        if (mcode_find_executable("gh", gh_bin, sizeof gh_bin)) {
                            const char *sg_argv[] = { gh_bin, "auth", "setup-git", "--hostname", "github.com", NULL };
                            const char *sg_env[] = { "GH_NO_UPDATE_NOTIFIER=1", "GH_PROMPT_DISABLED=1", NULL };
                            int sgec = -1;
                            char *sgout = NULL;
                            size_t sglen = 0;
                            if (mcode_proc_run_capture_env(sg_argv, NULL, sg_env, true, &sgec, &sgout, &sglen)) {
                                free(sgout);
                            }
                        }
                        s->gh_installed = true;
                        s->gh_auth = 1;
                        s->auth_state_gen++;
                    }
                } else if (ok) {
                    s->cli_auth[ag] = 1;
                    s->auth_state_gen++;
                }
                serve_start_auth_check(s, true);
                yyjson_mut_doc *ddoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *droot = yyjson_mut_obj(ddoc);
                yyjson_mut_doc_set_root(ddoc, droot);
                yyjson_mut_obj_add_str(ddoc, droot, "type", "auth.login_done");
                yyjson_mut_obj_add_strcpy(ddoc, droot, "to", req_to);
                yyjson_mut_obj_add_bool(ddoc, droot, "is_github", is_gh);
                if (!is_gh) yyjson_mut_obj_add_int(ddoc, droot, "agent", (int)ag);
                yyjson_mut_obj_add_bool(ddoc, droot, "ok", ok);
                char msg[160];
                if (is_gh) {
                    snprintf(msg, sizeof msg, ok ? "Signed in to GitHub on %s."
                                                 : "GitHub sign-in on %s failed.",
                             s->worker_name);
                } else {
                    snprintf(msg, sizeof msg, ok ? "Signed in to %s on %s."
                                                 : "Sign-in to %s on %s failed.",
                             mcode_agent_label(ag), s->worker_name);
                }
                yyjson_mut_obj_add_strcpy(ddoc, droot, "message", msg);
                (void)serve_send_doc(s, ddoc);
                yyjson_mut_doc_free(ddoc);
                serve_send_state(s, "*", NULL);
            }
        }

        if (s->gh_install_proc) {
            bool gi_exited = false;
            int gi_code = -1;
            mcode_mutex_lock(&s->mu);
            if (s->gh_install_exited) {
                gi_exited = true;
                gi_code = s->gh_install_exit_code;
            }
            mcode_mutex_unlock(&s->mu);
            if (gi_exited) {
                char req_to[64];
                snprintf(req_to, sizeof req_to, "%s", s->gh_install_requester);
                serve_stop_gh_install_proc(s);
                char gh_bin[512] = "";
                s->gh_installed = mcode_find_executable("gh", gh_bin, sizeof gh_bin);
                bool ok = (gi_code == 0 && s->gh_installed);
                serve_start_auth_check(s, true);
                char msg[160];
                snprintf(msg, sizeof msg, ok ? "Installed GitHub CLI on %s."
                                             : "GitHub CLI installation failed on %s.",
                         s->worker_name);
                serve_send_notice(s, req_to[0] ? req_to : "*", ok ? "success" : "danger", msg);
                serve_send_state(s, "*", NULL);
            }
        }

        if (s->clone_proc) {
            char st_line[256] = "";
            char err_line[256] = "";
            bool dirty = false;
            bool exited = false;
            bool canceled = false;
            int exit_code = -1;
            mcode_mutex_lock(&s->mu);
            if (s->clone_status_dirty && (now - s->last_clone_push_mono) >= 0.12) {
                snprintf(st_line, sizeof st_line, "%s", s->clone_status);
                s->clone_status_dirty = false;
                dirty = true;
            }
            if (s->clone_exited) {
                exited = true;
                exit_code = s->clone_exit_code;
                canceled = s->clone_canceled;
                snprintf(err_line, sizeof err_line, "%s",
                         s->clone_err[0] ? s->clone_err : s->clone_status);
            }
            mcode_mutex_unlock(&s->mu);

            if (dirty && st_line[0] && !exited) {
                yyjson_mut_doc *sdoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *sroot = yyjson_mut_obj(sdoc);
                yyjson_mut_doc_set_root(sdoc, sroot);
                yyjson_mut_obj_add_str(sdoc, sroot, "type", "project.clone_status");
                yyjson_mut_obj_add_strcpy(sdoc, sroot, "to", s->clone_requester);
                yyjson_mut_obj_add_strcpy(sdoc, sroot, "status", st_line);
                (void)serve_send_doc(s, sdoc);
                yyjson_mut_doc_free(sdoc);
                s->last_clone_push_mono = now;
            }
            if (exited) {
                char req_to[64], dest[MCODE_PATH_MAX], tgt[192];
                snprintf(req_to, sizeof req_to, "%s", s->clone_requester);
                snprintf(dest, sizeof dest, "%s", s->clone_dest);
                snprintf(tgt, sizeof tgt, "%s", s->clone_target);
                serve_stop_clone_proc(s);
                if (canceled) {
                    serve_send_clone_done(s, req_to, false, true, NULL);
                } else if (exit_code == 0) {
                    mcode_project *p = mcode_store_add_project(&s->store, dest, NULL);
                    if (p) {
                        (void)mcode_git_inspect_repo(p->path, &p->is_git_repo,
                                                     p->default_branch, sizeof p->default_branch,
                                                     p->remote_url, sizeof p->remote_url);
                        s->store_dirty = true;
                        serve_save_store(s, true);
                        serve_send_state(s, "*", NULL);
                        serve_send_clone_done(s, req_to, true, false, NULL);
                        char msg[256];
                        snprintf(msg, sizeof msg, "Cloned %s on %s.", p->name, s->worker_name);
                        serve_send_notice(s, req_to, "success", msg);
                    } else {
                        serve_send_clone_done(s, req_to, false, false,
                                              "Cloned repository, but could not register project.");
                    }
                } else {
                    char emsg[300];
                    snprintf(emsg, sizeof emsg, "%s",
                             err_line[0] ? err_line : "Clone failed on remote machine.");
                    serve_send_clone_done(s, req_to, false, false, emsg);
                }
            }
        }

        serve_save_store(s, false);
        serve_sleep_ms(25);
    }

    serve_stop_clone_proc(s);
    serve_stop_gh_install_proc(s);
    serve_stop_login_proc(s);
    mcode_cli_updates_begin_shutdown(&s->cli_updates);

    /* Clean shutdown: stop all running agents and save DB */
    for (int i = 0; i < s->store.thread_count; ++i) {
        if (s->store.threads[i].active_run) {
            mcode_agent_stop(s->store.threads[i].active_run);
        }
    }
    for (int i = 0; i < s->store.thread_count; ++i) {
        if (s->store.threads[i].active_run) {
            mcode_agent_destroy_timeout(s->store.threads[i].active_run, 1500);
            s->store.threads[i].active_run = NULL;
        }
    }
    serve_save_store(s, true);
    return NULL;
}

bool mcode_serve_parse_cli(int argc, char **argv, mcode_serve_opts *out,
                           bool *out_help, char *err, size_t err_cap) {
    if (out_help) *out_help = false;
    bool serve = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--serve") == 0) {
            serve = true;
            break;
        }
    }
    if (!serve) return false;

    if (out) memset(out, 0, sizeof *out);
    if (out) out->verbose = true;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--serve") == 0) {
            continue;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            if (out_help) *out_help = true;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            if (out) out->verbose = false;
        } else if (strcmp(argv[i], "--relay") == 0 && i + 1 < argc) {
            if (out) snprintf(out->relay_addr, sizeof out->relay_addr, "%s", argv[++i]);
        } else if (strcmp(argv[i], "--key") == 0 && i + 1 < argc) {
            if (out) snprintf(out->auth_key, sizeof out->auth_key, "%s", argv[++i]);
        } else if (strcmp(argv[i], "--key-file") == 0 && i + 1 < argc) {
            if (out) snprintf(out->key_file, sizeof out->key_file, "%s", argv[++i]);
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            if (out) snprintf(out->worker_name, sizeof out->worker_name, "%s", argv[++i]);
        } else if (strcmp(argv[i], "--id") == 0 && i + 1 < argc) {
            if (out) snprintf(out->worker_id, sizeof out->worker_id, "%s", argv[++i]);
        } else if (strcmp(argv[i], "--settings") == 0 && i + 1 < argc) {
            if (out) snprintf(out->settings_path, sizeof out->settings_path, "%s", argv[++i]);
        } else if (strcmp(argv[i], "--db") == 0 && i + 1 < argc) {
            if (out) snprintf(out->db_path, sizeof out->db_path, "%s", argv[++i]);
        } else {
            if (err && err_cap) snprintf(err, err_cap, "Unknown --serve option: %s", argv[i]);
            return true;
        }
    }
    return true;
}

mcode_serve *mcode_serve_start(const mcode_serve_opts *opts, char *err, size_t err_cap) {
    if (!opts) return NULL;
    mcode_serve *s = (mcode_serve *)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->opts = *opts;

    /* Load settings first so relay_addr / auth_key / worker_name can fall back to saved config */
    memset(&s->settings, 0, sizeof s->settings);
    s->settings.mcode.default_agent = APP_AGENT_CODEX;
    s->settings.mcode.default_permission_mode = APP_PERM_ACCEPT_EDITS;
    snprintf(s->settings.mcode.claude_bin, sizeof s->settings.mcode.claude_bin, "claude");
    snprintf(s->settings.mcode.codex_bin, sizeof s->settings.mcode.codex_bin, "codex");
    snprintf(s->settings.mcode.agy_bin, sizeof s->settings.mcode.agy_bin, "agy");
    const char *spath = s->opts.settings_path[0] ? s->opts.settings_path : NULL;
    (void)app_settings_load(&s->settings, spath);

    if (!s->opts.relay_addr[0]) {
        const char *env = getenv("MCODE_RELAY_URL");
        if (env && env[0]) snprintf(s->opts.relay_addr, sizeof s->opts.relay_addr, "%s", env);
        else if (s->settings.mcode.remote_relay_url[0]) {
            snprintf(s->opts.relay_addr, sizeof s->opts.relay_addr, "%s", s->settings.mcode.remote_relay_url);
        }
    }
    if (!s->opts.auth_key[0] && s->opts.key_file[0]) {
        FILE *kf = fopen(s->opts.key_file, "rb");
        if (!kf) {
            if (err && err_cap) snprintf(err, err_cap, "Could not open key file: %s", s->opts.key_file);
            free(s);
            return NULL;
        }
        size_t n = fread(s->opts.auth_key, 1, sizeof s->opts.auth_key - 1, kf);
        fclose(kf);
        s->opts.auth_key[n] = '\0';
        while (n > 0 && (s->opts.auth_key[n - 1] == '\n' || s->opts.auth_key[n - 1] == '\r' ||
                         s->opts.auth_key[n - 1] == ' ' || s->opts.auth_key[n - 1] == '\t')) {
            s->opts.auth_key[--n] = '\0';
        }
    }
    if (!s->opts.auth_key[0]) {
        const char *env = getenv("MCODE_RELAY_KEY");
        if (env && env[0]) snprintf(s->opts.auth_key, sizeof s->opts.auth_key, "%s", env);
        else if (s->settings.mcode.remote_relay_key[0]) {
            snprintf(s->opts.auth_key, sizeof s->opts.auth_key, "%s", s->settings.mcode.remote_relay_key);
        }
    }
    if (!s->opts.worker_name[0]) {
        const char *env = getenv("MCODE_WORKER_NAME");
        if (env && env[0]) snprintf(s->opts.worker_name, sizeof s->opts.worker_name, "%s", env);
        else if (s->settings.mcode.remote_worker_name[0]) {
            snprintf(s->opts.worker_name, sizeof s->opts.worker_name, "%s", s->settings.mcode.remote_worker_name);
        }
    }

    if (!s->opts.relay_addr[0] || !mcode_net_parse_addr(s->opts.relay_addr, s->host, sizeof s->host, &s->port)) {
        if (err && err_cap) snprintf(err, err_cap, "Relay address required (--relay host:port).");
        free(s);
        return NULL;
    }
    if (!s->opts.auth_key[0]) {
        if (err && err_cap) snprintf(err, err_cap, "Relay auth key required (--key mcr_...).");
        free(s);
        return NULL;
    }

    mcode_remote_hostname(s->hostname, sizeof s->hostname);
    snprintf(s->worker_name, sizeof s->worker_name, "%s",
             s->opts.worker_name[0] ? s->opts.worker_name : s->hostname);

    if (s->opts.worker_id[0]) {
        snprintf(s->worker_id, sizeof s->worker_id, "%s", s->opts.worker_id);
    } else {
        /* Derive deterministic stable ID from worker name so reconnects replace the same entry */
        size_t j = 0;
        for (size_t i = 0; s->worker_name[i] && j + 1 < sizeof s->worker_id; ++i) {
            unsigned char c = (unsigned char)s->worker_name[i];
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
                s->worker_id[j++] = (char)c;
            } else if (c >= 'A' && c <= 'Z') {
                s->worker_id[j++] = (char)(c - 'A' + 'a');
            } else if (c == ' ' || c == '.') {
                s->worker_id[j++] = '-';
            }
        }
        s->worker_id[j] = '\0';
        if (!s->worker_id[0]) snprintf(s->worker_id, sizeof s->worker_id, "worker");
    }

    /* Resolve DB path */
    if (s->opts.db_path[0]) {
        snprintf(s->db_path, sizeof s->db_path, "%s", s->opts.db_path);
    } else {
        char dir[MCODE_PATH_MAX] = "";
        if (app_settings_dir(dir, sizeof dir, spath, true)) {
            snprintf(s->db_path, sizeof s->db_path, "%s/mcode.db", dir);
        }
    }

    mcode_store_init(&s->store);
    if (s->db_path[0]) {
        (void)mcode_store_load(&s->store, s->db_path);
    }
    mcode_agent_detect_clis(&s->settings, &s->cli_status);
    mcode_cli_updates_init(&s->cli_updates);
    for (int i = 0; i < APP_AGENT_COUNT; ++i) s->cli_auth[i] = -1;
    s->cli_auth[APP_AGENT_CODEX] = probe_codex_auth(s);
    {
        char gh_bin[512] = "";
        s->gh_installed = mcode_find_executable("gh", gh_bin, sizeof gh_bin);
        s->gh_auth = -1;
    }
    mcode_str_init(&s->login_buf);
    mcode_model_catalog_init(&s->models);
    mcode_command_catalog_init(&s->commands);
    mcode_usage_tracker_init(&s->usage);

    mcode_mutex_init(&s->mu);

    if (!mcode_thread_create(&s->work_thread, serve_work_thread_fn, s)) {
        if (err && err_cap) snprintf(err, err_cap, "Failed to start worker thread.");
        mcode_mutex_destroy(&s->mu);
        mcode_store_free(&s->store);
        free(s);
        return NULL;
    }
    s->work_started = true;

    if (!mcode_thread_create(&s->net_thread, serve_net_thread_fn, s)) {
        mcode_mutex_lock(&s->mu);
        s->stop = true;
        mcode_mutex_unlock(&s->mu);
        mcode_thread_join(s->work_thread);
        mcode_mutex_destroy(&s->mu);
        mcode_store_free(&s->store);
        free(s);
        if (err && err_cap) snprintf(err, err_cap, "Failed to start relay network thread.");
        return NULL;
    }
    s->net_started = true;
    return s;
}

bool mcode_serve_is_connected(const mcode_serve *srv) {
    if (!srv) return false;
    mcode_serve *s = (mcode_serve *)srv;
    mcode_mutex_lock(&s->mu);
    bool c = s->connected;
    mcode_mutex_unlock(&s->mu);
    return c;
}

void mcode_serve_stop(mcode_serve *s) {
    if (!s) return;
    mcode_mutex_lock(&s->mu);
    s->stop = true;
    if (s->conn_active) mcode_conn_abort(&s->conn);
    mcode_mutex_unlock(&s->mu);

    if (s->net_started) {
        mcode_thread_join(s->net_thread);
        s->net_started = false;
    }
    if (s->work_started) {
        mcode_thread_join(s->work_thread);
        s->work_started = false;
    }
    if (s->auth_check_thread_joinable) {
        mcode_thread_join(s->auth_check_thread);
        s->auth_check_thread_joinable = false;
    }

    serve_msg *m = inbox_pop_all(s);
    while (m) {
        serve_msg *next = m->next;
        free(m->json);
        free(m);
        m = next;
    }

    mcode_str_free(&s->login_buf);
    mcode_cli_updates_free(&s->cli_updates);
    mcode_command_catalog_free(&s->commands);
    mcode_model_catalog_free(&s->models);
    mcode_usage_tracker_free(&s->usage);
    mcode_store_free(&s->store);
    mcode_mutex_destroy(&s->mu);
    memset(s->opts.auth_key, 0, sizeof s->opts.auth_key);
    free(s);
}

int mcode_serve_run(const mcode_serve_opts *opts) {
#ifdef _WIN32
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE *f = NULL;
        (void)freopen_s(&f, "CONOUT$", "w", stdout);
        (void)freopen_s(&f, "CONOUT$", "w", stderr);
    }
#endif
    g_cli_stop = 0;
    signal(SIGINT, serve_sig_handler);
    signal(SIGTERM, serve_sig_handler);

    char err[256] = "";
    mcode_serve *srv = mcode_serve_start(opts, err, sizeof err);
    if (!srv) {
        fprintf(stderr, "mcode --serve failed: %s\n", err[0] ? err : "unknown error");
        return 1;
    }

    fprintf(stderr, "[mcode-serve] worker '%s' started (relay %s:%d, db %s)\n",
            srv->worker_name, srv->host, srv->port, srv->db_path);
    fflush(stderr);

    while (!g_cli_stop) {
        serve_sleep_ms(100);
    }

    fprintf(stderr, "[mcode-serve] shutting down...\n");
    mcode_serve_stop(srv);
    return 0;
}
