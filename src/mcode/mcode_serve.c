#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_serve.h"
#include "app_chrome.h"
#include "app_config.h"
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
#include "platform.h"
#include "settings.h"
#include "updater.h"
#include <cui/cui_vterm.h>
#include <yyjson.h>
#include <ctype.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
static void serve_sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <unistd.h>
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

enum {
    MCODE_SERVE_MAX_TERMS = 16,
    MCODE_SERVE_MAX_UPLOADS = 32,
    MCODE_SERVE_UPLOAD_TTL_SEC = 120,
};

typedef struct {
    bool active;
    bool complete;
    char from[64];
    char upload_id[64];
    char name[128];
    char saved_path[MCODE_PATH_MAX];
    int next_chunk;
    int chunk_count;
    uint8_t *buf;
    size_t len;
    size_t cap;
    double updated_mono;
} serve_image_upload;

typedef struct {
    bool active;
    struct mcode_serve *serve;
    cui_vterm_session *session;
    char term_id[32];
    char owner[64];
    char project_id[MCODE_ID_MAX];
    bool exited_sent;
} serve_term_slot;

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
    int8_t github_auth; /* -1 unknown, 0 not configured, 1 configured */
    char github_user[64];
    uint64_t auth_state_gen;
    bool auth_check_running;
    bool auth_check_done;
    uint64_t auth_check_result_gen;
    int8_t auth_check_results[APP_AGENT_COUNT];
    int8_t auth_check_github_auth;
    char auth_check_github_user[64];
    mcode_thread_handle auth_check_thread;
    bool auth_check_thread_joinable;
    double last_auth_check_mono;
    double last_cli_update_check_mono;

    /* Active interactive remote CLI login (e.g. `agy login --no-browser`) */
    mcode_proc *login_proc;
    app_agent_kind login_agent;
    char login_requester[64];
    char login_url[1024];
    char login_code[32];
    bool login_url_sent;
    bool login_exited;
    int login_exit_code;
    mcode_str login_buf;

    /* Active remote git clone */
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

    /* Active async remote Git network op (sync / publish / push / pull / fetch) */
    mcode_git_op *git_op;
    char git_op_requester[64];
    char git_op_project_id[MCODE_ID_MAX];
    char git_op_thread_id[MCODE_ID_MAX];
    char git_op_req_id[32];

    /* Active async remote PR creation */
    mcode_thread_handle pr_thread;
    bool pr_thread_joinable;
    bool pr_running;
    bool pr_done;
    bool pr_ok;
    bool pr_created_via_api;
    char pr_requester[64];
    char pr_project_id[MCODE_ID_MAX];
    char pr_thread_id[MCODE_ID_MAX];
    char pr_req_id[32];
    char pr_url[1024];
    char pr_err[256];

    mcode_model_catalog models;
    mcode_command_catalog commands;
    mcode_usage_tracker usage;
    bool store_dirty;
    double last_save_mono;
    double last_stream_push_mono;
    size_t last_send_bytes;
    double last_send_dur;
    size_t last_stream_bytes;
    double last_stream_send_dur;

    mcode_mutex mu;
    mcode_cond work_cv;
    bool work_wake;
    bool stop;
    bool connected;
    bool was_connected;
    mcode_conn conn;
    bool conn_active;

    serve_term_slot terms[MCODE_SERVE_MAX_TERMS];
    uint64_t term_seq;

    serve_image_upload uploads[MCODE_SERVE_MAX_UPLOADS];
    uint64_t upload_seq;
    double last_upload_prune_mono;

    serve_msg *inbox_head;
    serve_msg *inbox_tail;

    /* Automatic daily & on-demand Mcode self-update */
    app_updater *app_updater;
    char update_stamp_path[MCODE_PATH_MAX];
    int64_t last_app_update_check_epoch;
    double next_app_update_retry_mono;
    double last_app_update_poll_mono;
    int app_update_backoff_sec;
    bool app_update_check_in_flight;
    bool app_update_install_in_flight;
    bool app_update_waiting_idle_logged;
    bool app_update_manual;
    bool app_update_waiting_notified;
    bool app_update_restarting;
    bool app_update_last_up_to_date;
    char app_update_requester[64];
    char app_update_last_error[192];
    bool update_relaunch_pending;
    char update_relaunch_path[4096];
    const char *busy_reason;
    int active_term_count;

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
    s->work_wake = true;
    mcode_cond_broadcast(&s->work_cv);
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
    mcode_mutex_lock(&s->mu);
    bool active = s->connected && s->conn_active;
    mcode_mutex_unlock(&s->mu);
    if (!active) return false;

    size_t len = 0;
    yyjson_write_err werr;
    char *wire = yyjson_mut_write_opts(doc, 0, NULL, &len, &werr);
    if (!wire) {
        app_log_error("Remote worker JSON serialize failed (%u): %s",
                      (unsigned)werr.code, werr.msg ? werr.msg : "unknown");
        return false;
    }
    double t0 = mcode_now_mono();
    bool ok = false;
    mcode_mutex_lock(&s->mu);
    if (s->connected && s->conn_active) {
        ok = mcode_conn_send(&s->conn, wire, len);
    }
    mcode_mutex_unlock(&s->mu);
    double dur = mcode_now_mono() - t0;
    if (ok) {
        s->last_send_bytes = len;
        s->last_send_dur = dur;
    }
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
        (!s->opts.home_override[0] && getenv("OPENAI_API_KEY") && getenv("OPENAI_API_KEY")[0])) {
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
    char github_token[APP_GITHUB_TOKEN_MAX];
    char home[MCODE_PATH_MAX];
    bool has_home_override;
} auth_check_arg;

static void *auth_check_thread_fn(void *arg) {
    auth_check_arg *a = (auth_check_arg *)arg;
    mcode_serve *s = a->srv;
    int8_t res[APP_AGENT_COUNT] = { 0, 0, 0 };
    int8_t github_auth = 0;
    char github_user[64] = "";

    /* Codex: file / env check */
    res[APP_AGENT_CODEX] = probe_codex_auth(s);

    /* Claude: env / credentials file / `claude auth status` */
    if (env_vars_has_key(a->env_vars, "ANTHROPIC_API_KEY") ||
        env_vars_has_key(a->env_vars, "CLAUDE_CODE_OAUTH_TOKEN") ||
        (!a->has_home_override && getenv("ANTHROPIC_API_KEY") && getenv("ANTHROPIC_API_KEY")[0]) ||
        (!a->has_home_override && getenv("CLAUDE_CODE_OAUTH_TOKEN") && getenv("CLAUDE_CODE_OAUTH_TOKEN")[0])) {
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
        (!a->has_home_override && getenv("GEMINI_API_KEY") && getenv("GEMINI_API_KEY")[0])) {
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

    /* GitHub token: check configured token via GitHub REST API */
    if (a->github_token[0]) {
        if (a->has_home_override) {
            github_auth = 1;
            snprintf(github_user, sizeof github_user, "remote-github-user");
        } else {
            mcode_github_user u;
            int status = 0;
            if (mcode_github_api_get_user(a->github_token, NULL, NULL, &u, &status, NULL, 0)) {
                github_auth = 1;
                snprintf(github_user, sizeof github_user, "%s", u.login);
                const char *id_name = u.name[0] ? u.name : u.login;
                char id_email[192] = "";
                if (u.email[0]) {
                    snprintf(id_email, sizeof id_email, "%s", u.email);
                } else if (u.id > 0 && u.login[0]) {
                    snprintf(id_email, sizeof id_email, "%lld+%s@users.noreply.github.com",
                             (long long)u.id, u.login);
                } else if (u.login[0]) {
                    snprintf(id_email, sizeof id_email, "%s@users.noreply.github.com", u.login);
                }
                mcode_git_set_github_identity(id_name, id_email);
            } else if (status == 401) {
                github_auth = 0;
            } else {
                github_auth = 1;
            }
        }
    }

    mcode_mutex_lock(&s->mu);
    memcpy(s->auth_check_results, res, sizeof res);
    s->auth_check_github_auth = github_auth;
    snprintf(s->auth_check_github_user, sizeof s->auth_check_github_user, "%s", github_user);
    s->auth_check_result_gen = a->start_gen;
    s->auth_check_done = true;
    mcode_mutex_unlock(&s->mu);
    memset(a->github_token, 0, sizeof a->github_token);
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
    if (s->settings.mcode.github_token[0]) {
        snprintf(a->github_token, sizeof a->github_token, "%s", s->settings.mcode.github_token);
    } else if (!s->opts.home_override[0]) {
        const char *env_tok = getenv("GITHUB_TOKEN");
        if (env_tok && env_tok[0]) {
            snprintf(a->github_token, sizeof a->github_token, "%s", env_tok);
        }
    }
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
    if (!s->login_url[0]) {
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
    s->login_requester[0] = '\0';
    mcode_mutex_lock(&s->mu);
    s->login_url[0] = '\0';
    s->login_code[0] = '\0';
    s->login_url_sent = false;
    s->login_exited = false;
    mcode_str_clear(&s->login_buf);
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

static const char *serve_app_update_state_str(mcode_serve *s, char *target_out, size_t target_cap,
                                              char *err_out, size_t err_cap) {
    if (target_out && target_cap) target_out[0] = '\0';
    if (err_out && err_cap) err_out[0] = '\0';
    if (!s) return "idle";

    mcode_mutex_lock(&s->mu);
    bool relaunching = s->update_relaunch_pending;
    mcode_mutex_unlock(&s->mu);
    if (s->app_update_restarting || relaunching) return "restarting";

    if (!s->app_updater) {
        if (s->app_update_last_error[0]) {
            if (err_out && err_cap) snprintf(err_out, err_cap, "%s", s->app_update_last_error);
            return "error";
        }
        return "idle";
    }

    app_update_snapshot snap;
    app_updater_snapshot(s->app_updater, &snap);
    const char *ver = snap.latest_tag[0] ? snap.latest_tag : snap.latest_version;
    if (ver[0] && target_out && target_cap) {
        snprintf(target_out, target_cap, "%s", ver);
    }

    if (s->app_update_check_in_flight || snap.state == APP_UPDATE_CHECKING) {
        return "checking";
    }
    if (s->app_update_install_in_flight || snap.state == APP_UPDATE_UPDATING) {
        return "updating";
    }
    if (s->app_update_last_error[0]) {
        if (err_out && err_cap) snprintf(err_out, err_cap, "%s", s->app_update_last_error);
        return "error";
    }
    if (snap.state == APP_UPDATE_READY_TO_RELAUNCH ||
        (snap.state == APP_UPDATE_AVAILABLE && snap.has_update)) {
        return "queued";
    }
    if (snap.state == APP_UPDATE_UP_TO_DATE && s->app_update_last_up_to_date) {
        return "up_to_date";
    }
    return "idle";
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
    yyjson_mut_obj_add_int(doc, wk, "github_auth", (int)s->github_auth);
    yyjson_mut_obj_add_strcpy(doc, wk, "github_user", s->github_user);
    yyjson_mut_obj_add_bool(doc, wk, "workspace_rpc", true);
    yyjson_mut_obj_add_bool(doc, wk, "terminal_rpc", true);
    yyjson_mut_obj_add_bool(doc, wk, "image_rpc", true);
    yyjson_mut_obj_add_bool(doc, wk, "prompt_image_rpc", true);
    yyjson_mut_obj_add_bool(doc, wk, "project_config_rpc", true);
    yyjson_mut_obj_add_str(doc, wk, "app_version", APP_VERSION);
    yyjson_mut_obj_add_bool(doc, wk, "app_update_rpc", true);
    yyjson_mut_obj_add_bool(doc, wk, "queue_rpc", true);
    yyjson_mut_obj_add_bool(doc, wk, "can_self_update", s->app_updater != NULL);
    {
        char upd_target[64] = "";
        char upd_err[192] = "";
        const char *upd_state = serve_app_update_state_str(s, upd_target, sizeof upd_target,
                                                           upd_err, sizeof upd_err);
        yyjson_mut_obj_add_str(doc, wk, "app_update_state", upd_state);
        if (upd_target[0]) yyjson_mut_obj_add_strcpy(doc, wk, "app_update_target", upd_target);
        if (upd_err[0]) yyjson_mut_obj_add_strcpy(doc, wk, "app_update_error", upd_err);
    }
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

static double serve_stream_push_interval(size_t bytes, double send_dur) {
    double iv = 0.10;
    if (bytes > 256 * 1024) iv = 0.50;
    else if (bytes > 64 * 1024) iv = 0.30;
    else if (bytes > 16 * 1024) iv = 0.18;
    if (send_dur > 0.05) {
        double bp = send_dur * 4.0;
        if (bp > 1.5) bp = 1.5;
        if (bp > iv) iv = bp;
    }
    return iv;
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
    if (serve_send_doc(s, doc)) {
        s->last_stream_bytes = s->last_send_bytes;
        s->last_stream_send_dur = s->last_send_dur;
    }
    yyjson_mut_doc_free(doc);
}

static void serve_save_store(mcode_serve *s, bool force) {
    if (!s->store_dirty && !force) return;
    double now = mcode_now_mono();
    if (!force && (now - s->last_save_mono) < 1.0) return;
    bool ok = true;
    if (s->db_path[0]) {
        ok = mcode_store_save(&s->store, s->db_path);
    }
    s->store_dirty = !ok;
    s->last_save_mono = now;
}

bool mcode_serve_app_update_due(int64_t last_checked_epoch, int64_t now_epoch,
                                double now_mono, double retry_after_mono) {
    if (retry_after_mono > 0.0 && now_mono < retry_after_mono) return false;
    return app_updater_check_due(last_checked_epoch, now_epoch);
}

static void serve_build_update_stamp_path(const mcode_serve *s, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!s) return;
    if (s->db_path[0]) {
        const char *slash = strrchr(s->db_path, '/');
        const char *bslash = strrchr(s->db_path, '\\');
        if (bslash && (!slash || bslash > slash)) slash = bslash;
        if (slash && slash > s->db_path) {
            int n = snprintf(out, cap, "%.*s/worker-last-update-check",
                             (int)(slash - s->db_path), s->db_path);
            if (n > 0 && (size_t)n < cap) return;
            out[0] = '\0';
        }
    }
    char dir[MCODE_PATH_MAX] = "";
    const char *spath = s->opts.settings_path[0] ? s->opts.settings_path : NULL;
    if (app_settings_dir(dir, sizeof dir, spath, true) && dir[0]) {
        int n = snprintf(out, cap, "%s/worker-last-update-check", dir);
        if (n <= 0 || (size_t)n >= cap) out[0] = '\0';
    }
}

static int64_t serve_read_update_stamp(const char *path) {
    if (!path || !path[0]) return 0;
#ifdef _WIN32
    wchar_t wpath[MCODE_PATH_MAX];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, (int)(sizeof wpath / sizeof wpath[0])) <= 0) {
        return 0;
    }
    FILE *f = _wfopen(wpath, L"rb");
#else
    FILE *f = fopen(path, "rb");
#endif
    if (!f) return 0;
    char buf[64] = "";
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    char *end = NULL;
    long long v = strtoll(buf, &end, 10);
    if (end == buf || v <= 0) return 0;
    return (int64_t)v;
}

static void serve_write_update_stamp(const char *path, int64_t epoch) {
    if (!path || !path[0] || epoch <= 0) return;
    char tmp[MCODE_PATH_MAX + 16];
    int n = snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof tmp) return;
#ifdef _WIN32
    wchar_t wtmp[MCODE_PATH_MAX + 16], wdst[MCODE_PATH_MAX];
    if (MultiByteToWideChar(CP_UTF8, 0, tmp, -1, wtmp, (int)(sizeof wtmp / sizeof wtmp[0])) <= 0 ||
        MultiByteToWideChar(CP_UTF8, 0, path, -1, wdst, (int)(sizeof wdst / sizeof wdst[0])) <= 0) {
        return;
    }
    FILE *f = _wfopen(wtmp, L"wb");
    if (!f) return;
    bool ok = fprintf(f, "%lld\n", (long long)epoch) > 0;
    if (fclose(f) != 0) ok = false;
    if (!ok || !MoveFileExW(wtmp, wdst, MOVEFILE_REPLACE_EXISTING)) {
        (void)DeleteFileW(wtmp);
    }
#else
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    bool ok = fprintf(f, "%lld\n", (long long)epoch) > 0;
    if (fclose(f) != 0) ok = false;
    if (!ok || rename(tmp, path) != 0) {
        (void)remove(tmp);
    }
#endif
}

/* Remote terminals never block self-updates; open PTYs are closed on worker restart. */
static const char *serve_busy_reason(mcode_serve *s) {
    if (!s) return NULL;
    for (int i = 0; i < s->store.thread_count; ++i) {
        if (s->store.threads[i].active_run) return "active agent thread";
    }
    if (s->login_proc) return "active remote sign-in";
    if (s->clone_proc) return "active git clone";
    if (s->git_op) return "active git operation";
    mcode_cli_updates_snapshot upd;
    mcode_cli_updates_snapshot_get(&s->cli_updates, &upd);
    if (upd.installing_count > 0 || upd.updating_count > 0) return "active CLI update";
    mcode_mutex_lock(&s->mu);
    bool pr_busy = s->pr_running;
    mcode_mutex_unlock(&s->mu);
    if (pr_busy) return "active pull request";
    return NULL;
}

static bool serve_poll_app_updater(mcode_serve *s, double now_mono) {
    if (!s || !s->app_updater) return false;

    bool active_phase = s->app_update_check_in_flight ||
                        s->app_update_install_in_flight ||
                        s->app_update_waiting_idle_logged;
    double interval = active_phase ? 0.25 : 5.0;
    if (s->last_app_update_poll_mono > 0.0 && (now_mono - s->last_app_update_poll_mono) < interval) {
        return false;
    }
    s->last_app_update_poll_mono = now_mono;

    app_update_snapshot snap;
    app_updater_snapshot(s->app_updater, &snap);
    int64_t now_epoch = (int64_t)time(NULL);

    if (s->app_update_check_in_flight) {
        if (snap.state == APP_UPDATE_CHECKING) return false;
        s->app_update_check_in_flight = false;
        if (snap.state == APP_UPDATE_UP_TO_DATE) {
            bool had_err = (s->app_update_last_error[0] != '\0');
            s->app_update_last_error[0] = '\0';
            s->app_update_waiting_idle_logged = false;
            s->app_update_backoff_sec = 0;
            s->next_app_update_retry_mono = 0.0;
            if (now_epoch > 0) {
                s->last_app_update_check_epoch = now_epoch;
                serve_write_update_stamp(s->update_stamp_path, now_epoch);
            }
            if (s->opts.verbose) {
                fprintf(stderr, "[mcode-serve] Mcode v%s is up to date.\n", APP_VERSION);
                fflush(stderr);
            }
            if (s->app_update_manual) {
                s->app_update_manual = false;
                s->app_update_last_up_to_date = true;
                char msg[192];
                snprintf(msg, sizeof msg, "%s: Mcode v%s is already up to date.",
                         s->worker_name, APP_VERSION);
                serve_send_notice(s, s->app_update_requester, "info", msg);
                serve_send_state(s, "*", NULL);
            } else if (had_err) {
                serve_send_state(s, "*", NULL);
            }
            return false;
        } else if (snap.state == APP_UPDATE_AVAILABLE && snap.has_update) {
            s->app_update_last_error[0] = '\0';
            s->app_update_last_up_to_date = false;
            s->app_update_backoff_sec = 0;
            s->next_app_update_retry_mono = 0.0;
            s->app_update_waiting_idle_logged = false;
            fprintf(stderr, "[mcode-serve] Mcode update available: %s (current v%s)\n",
                    snap.latest_tag[0] ? snap.latest_tag : snap.latest_version, APP_VERSION);
            fflush(stderr);
        } else {
            s->app_update_backoff_sec = (s->app_update_backoff_sec <= 0) ? 300
                : (s->app_update_backoff_sec < 900 ? 900 : 3600);
            s->next_app_update_retry_mono = now_mono + (double)s->app_update_backoff_sec;
            const char *emsg = snap.error[0] ? snap.error : "unknown error";
            fprintf(stderr, "[mcode-serve] Update check failed (%s); retrying in %ds\n",
                    emsg, s->app_update_backoff_sec);
            fflush(stderr);
            if (s->app_update_manual) {
                s->app_update_manual = false;
                snprintf(s->app_update_last_error, sizeof s->app_update_last_error, "%s", emsg);
                char msg[256];
                snprintf(msg, sizeof msg, "%s: Mcode update check failed (%s).",
                         s->worker_name, emsg);
                serve_send_notice(s, s->app_update_requester, "danger", msg);
                serve_send_state(s, "*", NULL);
            }
            return false;
        }
    }

    if (s->app_update_install_in_flight) {
        if (snap.state == APP_UPDATE_UPDATING) return false;
        s->app_update_install_in_flight = false;
        if (snap.state == APP_UPDATE_READY_TO_RELAUNCH) {
            s->app_update_waiting_idle_logged = false;
        } else {
            const char *emsg = snap.error[0] ? snap.error : "unknown error";
            s->app_update_manual = false;
            s->app_update_waiting_idle_logged = false;
            snprintf(s->app_update_last_error, sizeof s->app_update_last_error, "%s", emsg);
            fprintf(stderr, "[mcode-serve] Auto-update install failed: %s\n", emsg);
            fflush(stderr);
            char msg[256];
            snprintf(msg, sizeof msg, "%s: Mcode update install failed (%s).",
                     s->worker_name, emsg);
            serve_send_notice(s, "*", "danger", msg);
            serve_send_state(s, "*", NULL);
            return false;
        }
    }

    if (snap.state == APP_UPDATE_AVAILABLE && snap.has_update) {
        if (s->next_app_update_retry_mono > 0.0 && now_mono < s->next_app_update_retry_mono) {
            return false;
        }
        const char *ver = snap.latest_tag[0] ? snap.latest_tag : snap.latest_version;
        const char *busy = serve_busy_reason(s);
        if (busy) {
            bool broadcast = false;
            if (!s->app_update_waiting_idle_logged) {
                fprintf(stderr, "[mcode-serve] Deferring Mcode update %s (%s).\n",
                        ver, busy);
                fflush(stderr);
                s->app_update_waiting_idle_logged = true;
                broadcast = true;
            }
            if (s->app_update_manual && !s->app_update_waiting_notified) {
                s->app_update_waiting_notified = true;
                broadcast = true;
                char msg[192];
                snprintf(msg, sizeof msg,
                         "%s: Mcode %s available; waiting for %s to finish.",
                         s->worker_name, ver[0] ? ver : "update", busy);
                serve_send_notice(s, s->app_update_requester, "info", msg);
            }
            if (broadcast) serve_send_state(s, "*", NULL);
            return false;
        }
        /* Persist check time before replacing files so a failed swap cannot restart-loop. */
        if (now_epoch > 0) {
            s->last_app_update_check_epoch = now_epoch;
            serve_write_update_stamp(s->update_stamp_path, now_epoch);
        }
        fprintf(stderr, "[mcode-serve] Installing Mcode update %s...\n", ver);
        fflush(stderr);
        if (app_updater_start_install(s->app_updater)) {
            s->app_update_install_in_flight = true;
            s->app_update_waiting_idle_logged = false;
            s->app_update_last_error[0] = '\0';
            serve_send_state(s, "*", NULL);
        } else {
            s->app_update_waiting_idle_logged = false;
            s->next_app_update_retry_mono = now_mono + 300.0;
            snprintf(s->app_update_last_error, sizeof s->app_update_last_error,
                     "Could not start Mcode update download.");
            fprintf(stderr, "[mcode-serve] Could not start Mcode update download.\n");
            fflush(stderr);
            if (s->app_update_manual) {
                s->app_update_manual = false;
                char msg[192];
                snprintf(msg, sizeof msg, "%s: Could not start Mcode update download.",
                         s->worker_name);
                serve_send_notice(s, s->app_update_requester, "danger", msg);
            }
            serve_send_state(s, "*", NULL);
        }
        return false;
    }

    if (snap.state == APP_UPDATE_READY_TO_RELAUNCH) {
        mcode_mutex_lock(&s->mu);
        bool has_inbox = (s->inbox_head != NULL);
        mcode_mutex_unlock(&s->mu);
        if (has_inbox) {
            s->last_app_update_poll_mono = 0.0;
            return false;
        }
        const char *ver = snap.latest_tag[0] ? snap.latest_tag : snap.latest_version;
        const char *busy = serve_busy_reason(s);
        if (busy) {
            bool broadcast = false;
            if (!s->app_update_waiting_idle_logged) {
                fprintf(stderr, "[mcode-serve] Update %s staged; waiting for %s before restart.\n",
                        ver, busy);
                fflush(stderr);
                s->app_update_waiting_idle_logged = true;
                broadcast = true;
            }
            if (s->app_update_manual && !s->app_update_waiting_notified) {
                s->app_update_waiting_notified = true;
                broadcast = true;
                char msg[192];
                snprintf(msg, sizeof msg,
                         "%s: Mcode %s staged; restarting after %s finishes.",
                         s->worker_name, ver[0] ? ver : "update", busy);
                serve_send_notice(s, s->app_update_requester, "info", msg);
            }
            if (broadcast) serve_send_state(s, "*", NULL);
            return false;
        }
        s->app_update_restarting = true;
        serve_send_state(s, "*", NULL);
        char msg[192];
        snprintf(msg, sizeof msg, "%s: Updated Mcode to %s; restarting worker...",
                 s->worker_name, ver[0] ? ver : "latest");
        serve_send_notice(s, "*", "info", msg);
        serve_save_store(s, true);
        fprintf(stderr, "[mcode-serve] Installed Mcode %s; restarting worker...\n",
                ver[0] ? ver : "latest");
        fflush(stderr);

        mcode_mutex_lock(&s->mu);
        snprintf(s->update_relaunch_path, sizeof s->update_relaunch_path, "%s", snap.relaunch_path);
        s->update_relaunch_pending = true;
        s->stop = true;
        s->work_wake = true;
        mcode_cond_broadcast(&s->work_cv);
        mcode_mutex_unlock(&s->mu);
        return true;
    }

    if (mcode_serve_app_update_due(s->last_app_update_check_epoch, now_epoch,
                                   now_mono, s->next_app_update_retry_mono)) {
        if (app_updater_check(s->app_updater)) {
            s->app_update_check_in_flight = true;
            if (s->opts.verbose) {
                fprintf(stderr, "[mcode-serve] Checking for Mcode updates...\n");
                fflush(stderr);
            }
        } else {
            s->next_app_update_retry_mono = now_mono + 300.0;
        }
    }
    return false;
}

static bool serve_str_is_blank(const char *s) {
    if (!s) return true;
    while (*s) {
        if (!isspace((unsigned char)*s)) return false;
        ++s;
    }
    return true;
}

static const char *serve_image_title_label(const char *path) {
    if (!path || !path[0]) return "Image";
    if (strstr(path, "/pasted_images/paste_") != NULL ||
        strstr(path, "\\pasted_images\\paste_") != NULL) {
        return "Pasted image";
    }
    const char *sl = strrchr(path, '/');
    const char *bs = strrchr(path, '\\');
    const char *sep = (bs && (!sl || bs > sl)) ? bs : sl;
    const char *base = sep ? (sep + 1) : path;
    return base[0] ? base : "Image";
}

static bool serve_start_turn(mcode_serve *s, mcode_thread *t, const char *prompt,
                             const char *const *images, int image_count,
                             bool is_steer, char *err, size_t err_cap) {
    bool blank_text = serve_str_is_blank(prompt);
    bool has_imgs = (images && image_count > 0);
    if (!t || (blank_text && !has_imgs)) {
        if (err && err_cap) snprintf(err, err_cap, "Prompt is empty.");
        return false;
    }
    if (!prompt) prompt = "";
    if (t->active_run) {
        if (err && err_cap) snprintf(err, err_cap, "Thread already has an active turn.");
        return false;
    }
    if (!mcode_store_ensure_turns_loaded(&s->store, t)) {
        if (err && err_cap) snprintf(err, err_cap, "Could not load thread history.");
        return false;
    }

    bool should_auto_title = (t->turn_count == 0 &&
        (strcmp(t->title, "New thread") == 0 || t->title[0] == '\0'));
    t->state = MCODE_THREAD_ACTIVE;
    t->stop_requested = false;
    t->queue_paused = false;

    const mcode_project *proj = mcode_store_find_project(&s->store, t->project_id);
    if (!mcode_agent_start_ex(t, &s->settings, proj, &s->commands,
                              prompt, images, image_count, err, err_cap)) {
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
        n = mcode_utf8_truncate_len(p, n);
        if (n > 0) {
            snprintf(t->title, sizeof t->title, "%.*s%s", (int)n, p, p[n] ? "..." : "");
        } else if (has_imgs) {
            if (image_count == 1) {
                snprintf(t->title, sizeof t->title, "%s", serve_image_title_label(images[0]));
            } else {
                snprintf(t->title, sizeof t->title, "%d images", image_count);
            }
        }
    }
    t->updated_at = mcode_now_epoch();
    t->turns_dirty = true;
    (void)mcode_store_move_project_to_top(&s->store, t->project_id);
    s->store_dirty = true;
    serve_save_store(s, true);
    return true;
}

static void serve_apply_turn_opts(mcode_thread *t, yyjson_val *root) {
    if (!t || !root) return;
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
}

static bool serve_qmsg_id_valid(const mcode_thread *t, const char *id) {
    if (!id || !id[0]) return false;
    size_t len = strlen(id);
    if (len >= MCODE_ID_MAX) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)id[i];
        if (!isalnum(c) && c != '-' && c != '_') return false;
    }
    if (t) {
        for (int i = 0; i < t->queued_count; ++i) {
            if (strcmp(t->queued_msgs[i].id, id) == 0) return false;
        }
    }
    return true;
}

static int serve_find_queued_msg(const mcode_thread *t, const char *msg_id) {
    if (!t || !msg_id || !msg_id[0]) return -1;
    for (int i = 0; i < t->queued_count; ++i) {
        if (strcmp(t->queued_msgs[i].id, msg_id) == 0) return i;
    }
    return -1;
}

static void serve_steer_active_thread(mcode_serve *s, mcode_thread *t,
                                      const char *from, const char *req_id,
                                      const char *prompt, const mcode_image_list *imgs) {
    if (!s || !t || !t->active_run) return;
    if (!prompt) prompt = "";
    const char *const *img_ptrs = (imgs && imgs->count > 0) ? (const char *const *)imgs->items : NULL;
    int img_count = imgs ? imgs->count : 0;
    if (t->pending_question.active && t->pending_question.is_async) {
        memset(&t->pending_question, 0, sizeof t->pending_question);
    }
    mcode_steer_result res = mcode_agent_steer(t->active_run, t, &s->commands,
                                               prompt, img_ptrs, img_count);
    if (res == MCODE_STEER_INJECTED) {
        if (t->turn_count > 0) {
            mcode_turn *ct = &t->turns[t->turn_count - 1];
            mcode_turn_finish_reasoning(ct);
            mcode_block *b = mcode_turn_add_block(ct, MCODE_BLOCK_STEER);
            if (b) {
                mcode_str_set(&b->text, prompt);
                if (img_count > 0) mcode_image_list_append_from(&b->images, img_ptrs, img_count);
            }
        }
        snprintf(t->status_text, sizeof t->status_text, "Steering...");
        t->queue_paused = false;
        t->stop_requested = false;
        t->updated_at = mcode_now_epoch();
        t->turns_dirty = true;
        s->store_dirty = true;
        serve_send_thread_snapshot(s, t, "*", req_id);
        serve_send_state(s, "*", NULL);
    } else if (res == MCODE_STEER_INTERRUPTING) {
        if (!serve_str_is_blank(prompt)) {
            if (t->steer_pending && t->pending_steer.len > 0) {
                mcode_str_append_cstr(&t->pending_steer, "\n\n");
                mcode_str_append_cstr(&t->pending_steer, prompt);
            } else {
                mcode_str_set(&t->pending_steer, prompt);
            }
        }
        if (img_count > 0) {
            if (!t->steer_pending) mcode_image_list_clear(&t->pending_steer_images);
            mcode_image_list_append_from(&t->pending_steer_images, img_ptrs, img_count);
        }
        t->steer_pending = true;
        snprintf(t->status_text, sizeof t->status_text, "Steering — redirecting...");
        t->queue_paused = false;
        t->stop_requested = false;
        t->updated_at = mcode_now_epoch();
        serve_send_thread_snapshot(s, t, "*", req_id);
        serve_send_state(s, "*", NULL);
    } else {
        mcode_thread_queue_push_front_ex(t, prompt, img_ptrs, img_count);
        t->queue_paused = false;
        t->updated_at = mcode_now_epoch();
        s->store_dirty = true;
        serve_save_store(s, true);
        serve_send_thread_snapshot(s, t, "*", req_id);
        serve_send_state(s, "*", NULL);
        serve_send_notice(s, from, "warning", "Could not steer active run; queued message next.");
    }
}

static const char *jstr_or(yyjson_val *o, const char *k, const char *def) {
    yyjson_val *v = yyjson_obj_get(o, k);
    return yyjson_is_str(v) ? yyjson_get_str(v) : def;
}

static bool jbool_or(yyjson_val *o, const char *k, bool def) {
    yyjson_val *v = yyjson_obj_get(o, k);
    return yyjson_is_bool(v) ? yyjson_get_bool(v) : def;
}

static int64_t ji64_or(yyjson_val *o, const char *k, int64_t def) {
    yyjson_val *v = yyjson_obj_get(o, k);
    if (yyjson_is_sint(v)) return yyjson_get_sint(v);
    if (yyjson_is_uint(v)) return (int64_t)yyjson_get_uint(v);
    return def;
}

enum {
    SERVE_REMOTE_FILE_MAX_BYTES = 1536 * 1024,
    SERVE_REMOTE_DIFF_SIDE_MAX  = 1024 * 1024,
    SERVE_REMOTE_WRITE_MAX_BYTES = 2 * 1024 * 1024,
    SERVE_REMOTE_IMAGE_MAX_BYTES = 16 * 1024 * 1024,
    SERVE_REMOTE_IMAGE_CHUNK_BYTES = 1536 * 1024,
    SERVE_REMOTE_MAX_EXPANDED_DIRS = 64,
};

static bool serve_resolve_ws_dir(mcode_serve *s, yyjson_val *root,
                                 char *out_dir, size_t out_cap,
                                 bool *out_is_git, mcode_project **out_proj,
                                 char *out_pid, size_t pid_cap,
                                 char *out_tid, size_t tid_cap) {
    if (out_dir && out_cap) out_dir[0] = '\0';
    if (out_is_git) *out_is_git = false;
    if (out_proj) *out_proj = NULL;
    if (out_pid && pid_cap) out_pid[0] = '\0';
    if (out_tid && tid_cap) out_tid[0] = '\0';
    if (!s || !root) return false;

    const char *pid = jstr_or(root, "project_id", "");
    const char *tid = jstr_or(root, "thread_id", "");
    if (!pid[0]) return false;

    mcode_project *p = mcode_store_find_project(&s->store, pid);
    if (!p || !p->path[0]) return false;

    const char *wd = p->path;
    bool is_git = p->is_git_repo;
    if (tid[0]) {
        mcode_thread *t = mcode_store_find_or_load_thread(&s->store, tid);
        if (t && strcmp(t->project_id, p->id) == 0 && t->workdir[0]) {
            wd = t->workdir;
            if (t->is_worktree) is_git = true;
            if (out_tid && tid_cap) snprintf(out_tid, tid_cap, "%s", t->id);
        }
    }
    if (out_dir && out_cap) mcode_normalize_path(out_dir, out_cap, wd);
    if (out_is_git) *out_is_git = is_git;
    if (out_proj) *out_proj = p;
    if (out_pid && pid_cap) snprintf(out_pid, pid_cap, "%s", p->id);
    return out_dir ? (out_dir[0] != '\0') : true;
}

static yyjson_mut_val *serve_ws_doc_begin(yyjson_mut_doc **out_doc, const char *type,
                                          const char *to, const char *req_id,
                                          const char *pid, const char *tid) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", type);
    yyjson_mut_obj_add_strcpy(doc, root, "to", (to && to[0]) ? to : "*");
    if (req_id && req_id[0]) yyjson_mut_obj_add_strcpy(doc, root, "req_id", req_id);
    if (pid && pid[0]) yyjson_mut_obj_add_strcpy(doc, root, "project_id", pid);
    if (tid && tid[0]) yyjson_mut_obj_add_strcpy(doc, root, "thread_id", tid);
    *out_doc = doc;
    return root;
}

static bool serve_read_image_file(const char *raw_path, const char *workdir,
                                  bool has_if_stat, int64_t if_sz, int64_t if_ms, int64_t if_mns,
                                  uint8_t **out_buf, size_t *out_len, bool *out_not_mod,
                                  int64_t *out_sz, int64_t *out_ms, int64_t *out_mns) {
    *out_buf = NULL; *out_len = 0; *out_not_mod = false;
    *out_sz = 0; *out_ms = 0; *out_mns = 0;
    char parsed[MCODE_PATH_MAX] = "";
    if (!mcode_image_parse_path_candidate(raw_path, parsed, sizeof parsed)) return false;

    char path[MCODE_PATH_MAX] = "";
    size_t suffix_base = 0;
    if (parsed[0] == '~' && (parsed[1] == '/' || parsed[1] == '\\' || parsed[1] == '\0')) {
        const char *home = mcode_home_dir();
        snprintf(path, sizeof path, "%s%s", (home && home[0]) ? home : "", parsed + (home && home[0] ? 1 : 0));
        suffix_base = (home && home[0]) ? strlen(home) : 0;
    } else if (parsed[0] == '/' || parsed[0] == '\\' ||
               (isalpha((unsigned char)parsed[0]) && parsed[1] == ':' && (parsed[2] == '/' || parsed[2] == '\\'))) {
        snprintf(path, sizeof path, "%s", parsed);
    } else if (workdir && workdir[0]) {
        size_t wl = strlen(workdir);
        while (wl > 1 && (workdir[wl - 1] == '/' || workdir[wl - 1] == '\\')) --wl;
        const char *rel = (parsed[0] == '.' && (parsed[1] == '/' || parsed[1] == '\\')) ? parsed + 2 : parsed;
        if (snprintf(path, sizeof path, "%.*s/%s", (int)wl, workdir, rel) >= (int)sizeof path) return false;
        suffix_base = wl + 1;
    } else {
        return false;
    }
    if (suffix_base > strlen(path)) suffix_base = strlen(path);

    int64_t fsz = 0, msec = 0, mnsec = 0;
    for (int pass = 0; pass < 3; ++pass) {
        if (pass == 1) { char *h = strchr(path + suffix_base, '#'); if (!h) continue; *h = '\0'; }
        if (pass == 2) { char *q = strchr(path + suffix_base, '?'); if (!q) continue; *q = '\0'; }
#ifdef _WIN32
        wchar_t wp[MCODE_PATH_MAX];
        struct _stat64 st;
        if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MCODE_PATH_MAX) > 0 &&
            _wstat64(wp, &st) == 0 && (st.st_mode & _S_IFMT) == _S_IFREG) {
            fsz = (int64_t)st.st_size; msec = (int64_t)st.st_mtime; mnsec = 0;
            break;
        }
#else
        struct stat st;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            fsz = (int64_t)st.st_size;
#if defined(__APPLE__)
            msec = (int64_t)st.st_mtimespec.tv_sec; mnsec = (int64_t)st.st_mtimespec.tv_nsec;
#else
            msec = (int64_t)st.st_mtim.tv_sec; mnsec = (int64_t)st.st_mtim.tv_nsec;
#endif
            break;
        }
#endif
    }
    if (fsz <= 0 || fsz > SERVE_REMOTE_IMAGE_MAX_BYTES) return false;

#ifdef _WIN32
    wchar_t wp[MCODE_PATH_MAX];
    FILE *fp = (MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MCODE_PATH_MAX) > 0) ? _wfopen(wp, L"rb") : NULL;
#else
    FILE *fp = fopen(path, "rb");
#endif
    if (!fp) return false;
    uint8_t hdr[16];
    size_t hn = fread(hdr, 1, sizeof hdr, fp);
    if (!mcode_image_bytes_have_magic(hdr, hn, path)) { fclose(fp); return false; }
    *out_sz = fsz; *out_ms = msec; *out_mns = mnsec;
    if (has_if_stat && fsz == if_sz && msec == if_ms && mnsec == if_mns) {
        fclose(fp);
        *out_not_mod = true;
        return true;
    }
    size_t cap = ((size_t)fsz > hn) ? (size_t)fsz : hn;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) { fclose(fp); return false; }
    memcpy(buf, hdr, hn);
    size_t n = hn + fread(buf + hn, 1, cap - hn, fp);
    fclose(fp);
    *out_buf = buf;
    *out_len = n;
    *out_sz = (int64_t)n;
    return n > 0;
}

static void serve_upload_clear_slot(serve_image_upload *slot, bool unlink_file) {
    if (!slot) return;
    free(slot->buf);
    if (unlink_file && slot->saved_path[0]) {
        (void)remove(slot->saved_path);
    }
    memset(slot, 0, sizeof *slot);
}

static void serve_uploads_clear_all(mcode_serve *s) {
    if (!s) return;
    for (int i = 0; i < MCODE_SERVE_MAX_UPLOADS; ++i) {
        if (s->uploads[i].active) serve_upload_clear_slot(&s->uploads[i], true);
    }
}

static void serve_uploads_gc(mcode_serve *s, double now) {
    if (!s) return;
    for (int i = 0; i < MCODE_SERVE_MAX_UPLOADS; ++i) {
        if (s->uploads[i].active && (now - s->uploads[i].updated_mono) > (double)MCODE_SERVE_UPLOAD_TTL_SEC) {
            serve_upload_clear_slot(&s->uploads[i], true);
        }
    }
}

static bool serve_upload_id_valid(const char *id) {
    if (!id || !id[0]) return false;
    size_t len = strlen(id);
    if (len >= 64) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)id[i];
        if (!isalnum(c) && c != '-' && c != '_') return false;
    }
    return true;
}

static bool serve_resolve_upload_dir(const mcode_serve *s, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    char base[MCODE_PATH_MAX] = "";
    if (s && s->db_path[0]) {
        const char *slash = strrchr(s->db_path, '/');
        const char *bslash = strrchr(s->db_path, '\\');
        if (bslash && (!slash || bslash > slash)) slash = bslash;
        if (slash && slash > s->db_path) {
            snprintf(base, sizeof base, "%.*s", (int)(slash - s->db_path), s->db_path);
        }
    }
    if (!base[0]) {
        const char *spath = (s && s->opts.settings_path[0]) ? s->opts.settings_path : NULL;
        (void)app_settings_dir(base, sizeof base, spath, true);
    }
    if (!base[0]) return false;
    int n = snprintf(out, cap, "%s/pasted_images", base);
    if (n <= 0 || (size_t)n >= cap) { out[0] = '\0'; return false; }
#ifdef _WIN32
    return mcode_mkdir_p(out);
#else
    struct stat st;
    if (lstat(out, &st) == 0) {
        if (!S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
            out[0] = '\0';
            return false;
        }
        return true;
    }
    if (!mcode_mkdir_p(base)) { out[0] = '\0'; return false; }
    if (mkdir(out, 0700) != 0) {
        if (lstat(out, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
            out[0] = '\0';
            return false;
        }
    }
    return true;
#endif
}

static bool serve_save_uploaded_image(mcode_serve *s, const uint8_t *buf, size_t len,
                                      const char *raw_name, char *out_path, size_t out_cap) {
    if (out_path && out_cap) out_path[0] = '\0';
    if (!s || !buf || len == 0 || len > SERVE_REMOTE_IMAGE_MAX_BYTES || !out_path || out_cap == 0) {
        return false;
    }
    const char *ext = mcode_image_ext_from_magic(buf, len, raw_name);
    if (!ext) return false;

    char dir[MCODE_PATH_MAX] = "";
    if (!serve_resolve_upload_dir(s, dir, sizeof dir)) return false;

    const char *base = (raw_name && raw_name[0]) ? raw_name : "";
    const char *sl = strrchr(base, '/');
    const char *bs = strrchr(base, '\\');
    const char *sep = (bs && (!sl || bs > sl)) ? bs : sl;
    if (sep) base = sep + 1;
    const char *dot = strrchr(base, '.');
    size_t stem_len = dot ? (size_t)(dot - base) : strlen(base);

    char safe_stem[56] = "";
    if ((stem_len == 5 && strncmp(base, "paste", 5) == 0) ||
        (stem_len > 6 && strncmp(base, "paste_", 6) == 0)) {
        snprintf(safe_stem, sizeof safe_stem, "paste");
    } else {
        size_t w = 0;
        for (size_t i = 0; i < stem_len && w + 1 < 48; ++i) {
            unsigned char c = (unsigned char)base[i];
            if (isalnum(c) || c == '-' || c == '_') safe_stem[w++] = (char)c;
        }
        safe_stem[w] = '\0';
        if (!safe_stem[0]) snprintf(safe_stem, sizeof safe_stem, "image");
    }

    int pn = snprintf(out_path, out_cap, "%s/%s_%llx_%llu.%s",
                      dir, safe_stem, (unsigned long long)mcode_now_epoch(),
                      (unsigned long long)++s->upload_seq, ext);
    if (pn <= 0 || (size_t)pn >= out_cap) { out_path[0] = '\0'; return false; }

#ifdef _WIN32
    wchar_t wp[MCODE_PATH_MAX];
    FILE *fp = (MultiByteToWideChar(CP_UTF8, 0, out_path, -1, wp, MCODE_PATH_MAX) > 0)
        ? _wfopen(wp, L"wb") : NULL;
#else
    FILE *fp = fopen(out_path, "wb");
#endif
    if (!fp) { out_path[0] = '\0'; return false; }
    bool ok = (fwrite(buf, 1, len, fp) == len);
    if (fclose(fp) != 0) ok = false;
    if (!ok) {
        (void)remove(out_path);
        out_path[0] = '\0';
        return false;
    }

    double now = mcode_now_mono();
    if (s->last_upload_prune_mono == 0.0 || (now - s->last_upload_prune_mono) >= 600.0) {
        s->last_upload_prune_mono = now;
        (void)mcode_images_prune_dir(dir, 100u * 1024u * 1024u, 90LL * 24LL * 3600LL);
    }
    return true;
}

static void serve_handle_image_upload(mcode_serve *s, const char *from, yyjson_val *root) {
    if (!s || !from || !from[0] || !root) return;
    const char *uid = jstr_or(root, "upload_id", "");
    const char *name = jstr_or(root, "name", "");
    int cidx = (int)ji64_or(root, "chunk_index", -1);
    int ccnt = (int)ji64_or(root, "chunk_count", 0);
    yyjson_val *dv = yyjson_obj_get(root, "data");
    if (!serve_upload_id_valid(uid) || ccnt < 1 || ccnt > 32 || cidx < 0 || cidx >= ccnt ||
        !yyjson_is_str(dv)) {
        return;
    }

    double now = mcode_now_mono();
    serve_uploads_gc(s, now);

    size_t raw_len = 0;
    uint8_t *raw = mcode_b64_decode_alloc(yyjson_get_str(dv), yyjson_get_len(dv),
                                          SERVE_REMOTE_IMAGE_CHUNK_BYTES + 4096, &raw_len);
    if (!raw) return;

    int match = -1, empty = -1, oldest = 0;
    for (int i = 0; i < MCODE_SERVE_MAX_UPLOADS; ++i) {
        if (!s->uploads[i].active) {
            if (empty < 0) empty = i;
        } else {
            if (strcmp(s->uploads[i].from, from) == 0 &&
                strcmp(s->uploads[i].upload_id, uid) == 0) {
                match = i;
                break;
            }
            if (s->uploads[i].updated_mono < s->uploads[oldest].updated_mono) oldest = i;
        }
    }

    serve_image_upload *slot = NULL;
    if (cidx == 0) {
        int idx = (match >= 0) ? match : (empty >= 0 ? empty : oldest);
        slot = &s->uploads[idx];
        serve_upload_clear_slot(slot, true);
        slot->active = true;
        snprintf(slot->from, sizeof slot->from, "%s", from);
        snprintf(slot->upload_id, sizeof slot->upload_id, "%s", uid);
        snprintf(slot->name, sizeof slot->name, "%s", name);
        slot->chunk_count = ccnt;
        slot->next_chunk = 1;
        slot->buf = raw;
        slot->len = raw_len;
        slot->cap = raw_len;
        slot->updated_mono = now;
    } else {
        if (match < 0) { free(raw); return; }
        slot = &s->uploads[match];
        if (slot->complete || slot->chunk_count != ccnt || slot->next_chunk != cidx ||
            slot->len + raw_len > SERVE_REMOTE_IMAGE_MAX_BYTES) {
            free(raw);
            serve_upload_clear_slot(slot, true);
            return;
        }
        size_t need = slot->len + raw_len;
        if (need > slot->cap) {
            uint8_t *grown = (uint8_t *)realloc(slot->buf, need);
            if (!grown) {
                free(raw);
                serve_upload_clear_slot(slot, true);
                return;
            }
            slot->buf = grown;
            slot->cap = need;
        }
        if (raw_len > 0) memcpy(slot->buf + slot->len, raw, raw_len);
        slot->len = need;
        slot->next_chunk++;
        slot->updated_mono = now;
        free(raw);
    }

    if (slot->next_chunk == slot->chunk_count) {
        char saved[MCODE_PATH_MAX] = "";
        bool ok = serve_save_uploaded_image(s, slot->buf, slot->len, slot->name, saved, sizeof saved);
        free(slot->buf);
        slot->buf = NULL;
        slot->len = 0;
        slot->cap = 0;
        if (ok) {
            snprintf(slot->saved_path, sizeof slot->saved_path, "%s", saved);
            slot->complete = true;
            slot->updated_mono = now;
        } else {
            serve_upload_clear_slot(slot, true);
        }
    }
}

static bool serve_resolve_existing_image_path(const char *raw_path, const char *workdir,
                                              char *out_path, size_t out_cap) {
    if (out_path && out_cap) out_path[0] = '\0';
    if (!raw_path || !raw_path[0] || !out_path || out_cap == 0) return false;
    char parsed[MCODE_PATH_MAX] = "";
    if (!mcode_image_parse_path_candidate(raw_path, parsed, sizeof parsed)) return false;

    char path[MCODE_PATH_MAX] = "";
    if (parsed[0] == '~' && (parsed[1] == '/' || parsed[1] == '\\' || parsed[1] == '\0')) {
        const char *home = mcode_home_dir();
        snprintf(path, sizeof path, "%s%s", (home && home[0]) ? home : "",
                 parsed + (home && home[0] ? 1 : 0));
    } else if (parsed[0] == '/' || parsed[0] == '\\' ||
               (isalpha((unsigned char)parsed[0]) && parsed[1] == ':' &&
                (parsed[2] == '/' || parsed[2] == '\\'))) {
        snprintf(path, sizeof path, "%s", parsed);
    } else if (workdir && workdir[0]) {
        size_t wl = strlen(workdir);
        while (wl > 1 && (workdir[wl - 1] == '/' || workdir[wl - 1] == '\\')) --wl;
        const char *rel = (parsed[0] == '.' && (parsed[1] == '/' || parsed[1] == '\\'))
            ? parsed + 2 : parsed;
        if (snprintf(path, sizeof path, "%.*s/%s", (int)wl, workdir, rel) >= (int)sizeof path) {
            return false;
        }
    } else {
        return false;
    }

    int64_t fsz = 0;
#ifdef _WIN32
    wchar_t wp[MCODE_PATH_MAX];
    struct _stat64 st;
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MCODE_PATH_MAX) <= 0 ||
        _wstat64(wp, &st) != 0 || (st.st_mode & _S_IFMT) != _S_IFREG) return false;
    fsz = (int64_t)st.st_size;
    FILE *fp = (fsz > 0 && fsz <= SERVE_REMOTE_IMAGE_MAX_BYTES) ? _wfopen(wp, L"rb") : NULL;
#else
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    fsz = (int64_t)st.st_size;
    FILE *fp = (fsz > 0 && fsz <= SERVE_REMOTE_IMAGE_MAX_BYTES) ? fopen(path, "rb") : NULL;
#endif
    if (!fp) return false;
    uint8_t hdr[16];
    size_t hn = fread(hdr, 1, sizeof hdr, fp);
    fclose(fp);
    if (!mcode_image_bytes_have_magic(hdr, hn, path)) return false;
    snprintf(out_path, out_cap, "%s", path);
    return true;
}

static bool serve_resolve_rpc_images(mcode_serve *s, const char *from, const char *workdir,
                                     yyjson_val *root, mcode_image_list *out_imgs,
                                     char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!out_imgs) return false;
    mcode_image_list_clear(out_imgs);
    yyjson_val *arr = yyjson_obj_get(root, "images");
    if (!yyjson_is_arr(arr) || yyjson_arr_size(arr) == 0) return true;

    serve_uploads_gc(s, mcode_now_mono());

    size_t idx = 0, max = 0;
    yyjson_val *iv = NULL;
    yyjson_arr_foreach(arr, idx, max, iv) {
        if (out_imgs->count >= MCODE_MAX_PROMPT_IMAGES) break;
        const char *uid = yyjson_is_obj(iv) ? jstr_or(iv, "upload_id", "") : "";
        const char *raw_path = yyjson_is_str(iv) ? yyjson_get_str(iv)
                             : (yyjson_is_obj(iv) ? jstr_or(iv, "path", "") : "");
        if (uid[0]) {
            int found = -1;
            for (int si = 0; si < MCODE_SERVE_MAX_UPLOADS; ++si) {
                if (s->uploads[si].active && s->uploads[si].complete &&
                    s->uploads[si].saved_path[0] &&
                    strcmp(s->uploads[si].from, from) == 0 &&
                    strcmp(s->uploads[si].upload_id, uid) == 0) {
                    found = si;
                    break;
                }
            }
            if (found < 0) {
                if (err && err_cap) {
                    snprintf(err, err_cap, "Uploaded image was incomplete or expired. Please try again.");
                }
                return false;
            }
            (void)mcode_image_list_add(out_imgs, s->uploads[found].saved_path);
            serve_upload_clear_slot(&s->uploads[found], false);
        } else if (raw_path[0]) {
            char resolved[MCODE_PATH_MAX] = "";
            if (!serve_resolve_existing_image_path(raw_path, workdir, resolved, sizeof resolved)) {
                if (err && err_cap) {
                    snprintf(err, err_cap, "Attached image was not found on remote host.");
                }
                return false;
            }
            (void)mcode_image_list_add(out_imgs, resolved);
        }
    }
    return true;
}

static void serve_truncate_utf8_cap(char *s, size_t max_bytes, const char *suffix) {
    if (!s) return;
    size_t len = strlen(s);
    if (len <= max_bytes) return;
    size_t slen = suffix ? strlen(suffix) : 0;
    size_t cut = max_bytes > slen ? (max_bytes - slen) : 0;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) --cut;
    if (suffix && slen > 0) {
        memcpy(s + cut, suffix, slen);
        s[cut + slen] = '\0';
    } else {
        s[cut] = '\0';
    }
}

static bool serve_start_git_op(mcode_serve *s, const char *from, const char *req_id,
                               const char *pid, const char *tid,
                               const char *workdir, mcode_git_op_kind kind,
                               char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!s || !workdir || !workdir[0] || kind == MCODE_GIT_OP_NONE) {
        if (err && err_cap) snprintf(err, err_cap, "Invalid Git operation.");
        return false;
    }
    if (s->git_op) {
        if (err && err_cap) snprintf(err, err_cap, "A Git operation is already in progress on this machine.");
        return false;
    }
    mcode_git_sync_status st;
    memset(&st, 0, sizeof st);
    (void)mcode_git_get_sync_status(workdir, &st);
    const char *remote = st.remote[0] ? st.remote : "origin";
    mcode_git_op *op = mcode_git_op_start(kind, workdir, remote, st.has_upstream);
    if (!op) {
        if (err && err_cap) snprintf(err, err_cap, "Could not start Git operation.");
        return false;
    }
    s->git_op = op;
    snprintf(s->git_op_requester, sizeof s->git_op_requester, "%s", from ? from : "");
    snprintf(s->git_op_project_id, sizeof s->git_op_project_id, "%s", pid ? pid : "");
    snprintf(s->git_op_thread_id, sizeof s->git_op_thread_id, "%s", tid ? tid : "");
    snprintf(s->git_op_req_id, sizeof s->git_op_req_id, "%s", req_id ? req_id : "");
    return true;
}

typedef struct {
    mcode_serve *srv;
    char workdir[MCODE_PATH_MAX];
    char title[160];
    char body[2048];
    char commit_msg[512];
    bool staged_only;
} serve_pr_arg;

static void *serve_pr_thread_fn(void *arg) {
    serve_pr_arg *a = (serve_pr_arg *)arg;
    mcode_serve *s = a->srv;
    char err[256] = "";
    char url[1024] = "";
    bool created_via_api = false;
    bool ok = true;

    if (a->commit_msg[0]) {
        ok = a->staged_only
            ? mcode_git_commit_staged(a->workdir, a->commit_msg, err, sizeof err)
            : mcode_git_commit_all(a->workdir, a->commit_msg, err, sizeof err);
    }
    if (ok) {
        ok = mcode_git_create_pr(a->workdir, a->title, a->body,
                                 url, sizeof url, &created_via_api, err, sizeof err);
    }

    mcode_mutex_lock(&s->mu);
    s->pr_ok = ok;
    s->pr_created_via_api = created_via_api;
    snprintf(s->pr_url, sizeof s->pr_url, "%s", url);
    snprintf(s->pr_err, sizeof s->pr_err, "%s", err);
    s->pr_done = true;
    mcode_mutex_unlock(&s->mu);
    free(a);
    return NULL;
}

static bool serve_commit_hash_safe(const char *h) {
    if (!h || !h[0] || h[0] == '-') return false;
    size_t len = strlen(h);
    if (len > 48) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)h[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

static void serve_term_on_wakeup(void *user) {
    serve_term_slot *slot = (serve_term_slot *)user;
    if (!slot || !slot->serve) return;
    mcode_serve *s = slot->serve;
    mcode_mutex_lock(&s->mu);
    s->work_wake = true;
    mcode_cond_broadcast(&s->work_cv);
    mcode_mutex_unlock(&s->mu);
}

static void serve_term_on_output(void *user, const char *data, size_t len) {
    serve_term_slot *slot = (serve_term_slot *)user;
    if (!slot || !slot->active || !slot->serve || !data || len == 0) return;
    const size_t chunk_max = 32 * 1024;
    size_t off = 0;
    while (off < len) {
        size_t n = len - off;
        if (n > chunk_max) n = chunk_max;
        size_t b64_len = 0;
        char *b64 = mcode_b64_encode_alloc((const uint8_t *)(data + off), n, &b64_len);
        if (!b64) break;
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "type", "term.output");
        yyjson_mut_obj_add_strcpy(doc, root, "to", slot->owner);
        yyjson_mut_obj_add_strcpy(doc, root, "term_id", slot->term_id);
        yyjson_mut_obj_add_strncpy(doc, root, "data", b64, b64_len);
        (void)serve_send_doc(slot->serve, doc);
        yyjson_mut_doc_free(doc);
        free(b64);
        off += n;
    }
}

static void serve_term_on_exit(void *user, int exit_code) {
    serve_term_slot *slot = (serve_term_slot *)user;
    if (!slot || !slot->active || !slot->serve || slot->exited_sent) return;
    slot->exited_sent = true;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "term.exit");
    yyjson_mut_obj_add_strcpy(doc, root, "to", slot->owner);
    yyjson_mut_obj_add_strcpy(doc, root, "term_id", slot->term_id);
    yyjson_mut_obj_add_int(doc, root, "exit_code", exit_code);
    (void)serve_send_doc(slot->serve, doc);
    yyjson_mut_doc_free(doc);
}

static void serve_term_destroy_slot(serve_term_slot *slot) {
    if (!slot) return;
    if (slot->session) {
        cui_vterm_destroy(slot->session);
        slot->session = NULL;
    }
    slot->active = false;
    slot->term_id[0] = '\0';
    slot->owner[0] = '\0';
    slot->project_id[0] = '\0';
    slot->exited_sent = false;
}

static void serve_term_close_all(mcode_serve *s) {
    if (!s) return;
    for (int i = 0; i < MCODE_SERVE_MAX_TERMS; ++i) {
        if (s->terms[i].active || s->terms[i].session) {
            serve_term_destroy_slot(&s->terms[i]);
        }
    }
}

static void serve_term_close_for_owner(mcode_serve *s, const char *owner) {
    if (!s || !owner || !owner[0]) return;
    for (int i = 0; i < MCODE_SERVE_MAX_TERMS; ++i) {
        if (s->terms[i].active && strcmp(s->terms[i].owner, owner) == 0) {
            serve_term_destroy_slot(&s->terms[i]);
        }
    }
}

static void serve_term_close_for_project(mcode_serve *s, const char *project_id) {
    if (!s || !project_id || !project_id[0]) return;
    for (int i = 0; i < MCODE_SERVE_MAX_TERMS; ++i) {
        if (s->terms[i].active && strcmp(s->terms[i].project_id, project_id) == 0) {
            serve_term_destroy_slot(&s->terms[i]);
        }
    }
}

static serve_term_slot *serve_term_find(mcode_serve *s, const char *term_id, const char *owner) {
    if (!s || !term_id || !term_id[0] || !owner || !owner[0]) return NULL;
    for (int i = 0; i < MCODE_SERVE_MAX_TERMS; ++i) {
        if (s->terms[i].active &&
            strcmp(s->terms[i].term_id, term_id) == 0 &&
            strcmp(s->terms[i].owner, owner) == 0) {
            return &s->terms[i];
        }
    }
    return NULL;
}

static void serve_handle_app_update_rpc(mcode_serve *s, const char *from) {
    if (!s) return;
    const char *dest = (from && from[0]) ? from : "*";
    s->app_update_last_error[0] = '\0';
    s->app_update_last_up_to_date = false;

    if (s->opts.skip_update_check) {
        snprintf(s->app_update_last_error, sizeof s->app_update_last_error,
                 "Self-update is disabled (--no-auto-update).");
        char msg[256];
        snprintf(msg, sizeof msg, "%s: %s", s->worker_name, s->app_update_last_error);
        serve_send_notice(s, dest, "warning", msg);
        serve_send_state(s, "*", NULL);
        return;
    }
    if (!s->app_updater) {
        snprintf(s->app_update_last_error, sizeof s->app_update_last_error,
                 "Self-update is not available for this installation.");
        char msg[256];
        snprintf(msg, sizeof msg, "%s: %s", s->worker_name, s->app_update_last_error);
        serve_send_notice(s, dest, "warning", msg);
        serve_send_state(s, "*", NULL);
        return;
    }

    snprintf(s->app_update_requester, sizeof s->app_update_requester, "%s", dest);
    s->app_update_manual = true;
    s->app_update_waiting_notified = false;
    s->app_update_waiting_idle_logged = false;
    s->app_update_backoff_sec = 0;
    s->next_app_update_retry_mono = 0.0;
    s->last_app_update_poll_mono = 0.0;

    app_update_snapshot snap;
    app_updater_snapshot(s->app_updater, &snap);
    if (s->app_update_check_in_flight || snap.state == APP_UPDATE_CHECKING ||
        s->app_update_install_in_flight || snap.state == APP_UPDATE_UPDATING ||
        snap.state == APP_UPDATE_READY_TO_RELAUNCH) {
        serve_send_state(s, "*", NULL);
        return;
    }

    if (app_updater_check(s->app_updater)) {
        s->app_update_check_in_flight = true;
        if (s->opts.verbose) {
            fprintf(stderr, "[mcode-serve] Checking for Mcode updates (requested by client)...\n");
            fflush(stderr);
        }
        serve_send_state(s, "*", NULL);
    } else {
        s->app_update_manual = false;
        snprintf(s->app_update_last_error, sizeof s->app_update_last_error,
                 "Could not start Mcode update check.");
        char msg[256];
        snprintf(msg, sizeof msg, "%s: %s", s->worker_name, s->app_update_last_error);
        serve_send_notice(s, dest, "danger", msg);
        serve_send_state(s, "*", NULL);
    }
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
    } else if (strcmp(type, "app.update") == 0) {
        serve_handle_app_update_rpc(s, from);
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
    } else if (strcmp(type, "auth.sync_github") == 0) {
        const char *tok_in = jstr_or(root, "token", "");
        while (*tok_in && isspace((unsigned char)*tok_in)) ++tok_in;
        size_t tlen = strlen(tok_in);
        while (tlen > 0 && isspace((unsigned char)tok_in[tlen - 1])) --tlen;
        bool bad_tok = (tlen == 0 || tlen >= sizeof s->settings.mcode.github_token);
        for (size_t i = 0; !bad_tok && i < tlen; ++i) {
            unsigned char c = (unsigned char)tok_in[i];
            if (c < 0x21 || c >= 0x7f || c == '"' || c == '\\') bad_tok = true;
        }
        if (bad_tok) {
            serve_send_error(s, from, req_id, "Invalid GitHub token.");
        } else {
            snprintf(s->settings.mcode.github_token, sizeof s->settings.mcode.github_token,
                     "%.*s", (int)tlen, tok_in);
            const char *spath = s->opts.settings_path[0] ? s->opts.settings_path : NULL;
            if (!app_settings_save(&s->settings, spath)) {
                serve_send_error(s, from, req_id, "Failed to save GitHub token on remote host.");
            } else {
                mcode_git_set_github_token(s->settings.mcode.github_token);
                s->github_auth = 1;
                if (s->opts.home_override[0]) {
                    snprintf(s->github_user, sizeof s->github_user, "remote-github-user");
                } else {
                    s->github_user[0] = '\0';
                    serve_start_auth_check(s, true);
                }
                s->auth_state_gen++;
                char msg[160];
                snprintf(msg, sizeof msg, "Synced GitHub token to %s.", s->worker_name);
                serve_send_notice(s, from, "success", msg);
                serve_send_state(s, "*", NULL);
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
                        char clone_url[384] = "";
                        if (url[0]) {
                            snprintf(clone_url, sizeof clone_url, "%s", url);
                        } else if (full_name[0]) {
                            char cand[384], slug[192] = "";
                            snprintf(cand, sizeof cand, "https://github.com/%s.git", full_name);
                            if (mcode_github_extract_owner_repo(cand, slug, sizeof slug)) {
                                snprintf(clone_url, sizeof clone_url, "%s", cand);
                            }
                        }
                        if (!clone_url[0]) {
                            serve_send_clone_done(s, from, false, false, "Invalid repository URL or identifier.");
                        } else {
                            mcode_git_auth_env aenv;
                            const char *tok = s->settings.mcode.github_token;
                            bool has_tok = (tok[0] != '\0');
                            (void)mcode_git_auth_env_build(&aenv, tok, -1, true, false, false);

                            const char *git_argv_auth[] = {
                                "git", "-c", "credential.https://github.com.helper=",
                                "clone", "--progress", "--", clone_url, dest, NULL
                            };
                            const char *git_argv_plain[] = {
                                "git", "clone", "--progress", "--", clone_url, dest, NULL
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
                                .argv = has_tok ? git_argv_auth : git_argv_plain,
                                .env = aenv.count ? aenv.ptrs : NULL,
                                .merge_stderr = true,
                                .on_bytes = clone_proc_on_bytes,
                                .on_exit = clone_proc_on_exit,
                                .user = s,
                            });
                            mcode_git_auth_env_free(&aenv);
                            if (!s->clone_proc) {
                                serve_send_clone_done(s, from, false, false,
                                                      "Could not start git clone on remote machine.");
                            }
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
        bool init_git = yyjson_is_bool(igv) ? yyjson_get_bool(igv) : false;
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
            serve_term_close_for_project(s, pid);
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
            (void)mcode_store_move_project_to_top(&s->store, pid);
            s->store.revision++;
            s->store_dirty = true;
            serve_save_store(s, true);
            serve_send_state(s, "*", req_id);
        }
    } else if (strcmp(type, "project.update_config") == 0) {
        const char *pid = jstr_or(root, "project_id", "");
        mcode_project *p = pid[0] ? mcode_store_find_project(&s->store, pid) : NULL;
        if (!p) {
            serve_send_error(s, from, req_id, "Project not found on remote host.");
        } else {
            mcode_remote_apply_project_config(p, root);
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
                yyjson_val *imgs_v = yyjson_obj_get(root, "images");
                bool has_imgs_arg = yyjson_is_arr(imgs_v) && yyjson_arr_size(imgs_v) > 0;
                if (!serve_str_is_blank(prompt) || has_imgs_arg) {
                    char err[256] = "";
                    mcode_image_list imgs;
                    mcode_image_list_init(&imgs);
                    bool ok_turn = serve_resolve_rpc_images(s, from, t->workdir, root, &imgs, err, sizeof err) &&
                                   serve_start_turn(s, t, prompt,
                                                    (const char *const *)imgs.items, imgs.count,
                                                    false, err, sizeof err);
                    mcode_image_list_free(&imgs);
                    if (!ok_turn) {
                        mcode_store_remove_thread(&s->store, t->id);
                        serve_send_error(s, from, req_id, err[0] ? err : "Could not start agent turn.");
                    } else {
                        serve_send_thread_snapshot(s, t, "*", req_id);
                        serve_send_state(s, "*", NULL);
                    }
                } else {
                    (void)mcode_store_move_project_to_top(&s->store, t->project_id);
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
        } else if (!mcode_store_ensure_turns_loaded(&s->store, t)) {
            serve_send_error(s, from, req_id, "Could not load thread history on remote host.");
        } else {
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
            serve_apply_turn_opts(t, root);
            char err[256] = "";
            mcode_image_list imgs;
            mcode_image_list_init(&imgs);
            bool ok_turn = serve_resolve_rpc_images(s, from, t->workdir, root, &imgs, err, sizeof err) &&
                           serve_start_turn(s, t, prompt,
                                            (const char *const *)imgs.items, imgs.count,
                                            false, err, sizeof err);
            mcode_image_list_free(&imgs);
            if (!ok_turn) {
                serve_send_error(s, from, req_id, err[0] ? err : "Could not start agent turn.");
            } else {
                serve_send_thread_snapshot(s, t, "*", req_id);
                serve_send_state(s, "*", NULL);
            }
        }
    } else if (strcmp(type, "turn.steer") == 0) {
        const char *tid = jstr_or(root, "thread_id", "");
        const char *prompt = jstr_or(root, "prompt", "");
        mcode_thread *t = mcode_store_find_or_load_thread(&s->store, tid);
        if (!t) {
            serve_send_error(s, from, req_id, "Thread not found.");
        } else {
            char err[256] = "";
            mcode_image_list imgs;
            mcode_image_list_init(&imgs);
            if (!serve_resolve_rpc_images(s, from, t->workdir, root, &imgs, err, sizeof err)) {
                serve_send_error(s, from, req_id, err[0] ? err : "Attached image could not be loaded.");
            } else if (!t->active_run) {
                serve_apply_turn_opts(t, root);
                if (!serve_start_turn(s, t, prompt, (const char *const *)imgs.items, imgs.count,
                                      false, err, sizeof err)) {
                    serve_send_error(s, from, req_id, err[0] ? err : "Could not start agent turn.");
                } else {
                    serve_send_thread_snapshot(s, t, "*", req_id);
                    serve_send_state(s, "*", NULL);
                }
            } else if (serve_str_is_blank(prompt) && imgs.count == 0) {
                serve_send_error(s, from, req_id, "Prompt is empty.");
            } else {
                serve_steer_active_thread(s, t, from, req_id, prompt, &imgs);
            }
            mcode_image_list_free(&imgs);
        }
    } else if (strcmp(type, "thread.queue") == 0) {
        const char *tid = jstr_or(root, "thread_id", "");
        const char *action = jstr_or(root, "action", "");
        const char *msg_id = jstr_or(root, "msg_id", "");
        mcode_thread *t = mcode_store_find_or_load_thread(&s->store, tid);
        if (!t) {
            serve_send_error(s, from, req_id, "Thread not found on remote host.");
        } else if (strcmp(action, "push") == 0) {
            const char *prompt = jstr_or(root, "prompt", "");
            char err[256] = "";
            mcode_image_list imgs;
            mcode_image_list_init(&imgs);
            if (!serve_resolve_rpc_images(s, from, t->workdir, root, &imgs, err, sizeof err)) {
                serve_send_error(s, from, req_id, err[0] ? err : "Attached image could not be loaded.");
            } else if (serve_str_is_blank(prompt) && imgs.count == 0) {
                serve_send_error(s, from, req_id, "Prompt is empty.");
            } else if (!t->active_run && !t->queue_paused && t->queued_count == 0) {
                serve_apply_turn_opts(t, root);
                if (!serve_start_turn(s, t, prompt, (const char *const *)imgs.items, imgs.count,
                                      false, err, sizeof err)) {
                    serve_send_error(s, from, req_id, err[0] ? err : "Could not start agent turn.");
                } else {
                    serve_send_thread_snapshot(s, t, "*", req_id);
                    serve_send_state(s, "*", NULL);
                }
            } else {
                mcode_queued_msg *qm = mcode_thread_queue_push_ex(
                    t, prompt, (const char *const *)imgs.items, imgs.count);
                if (!qm) {
                    serve_send_error(s, from, req_id, "Could not queue message.");
                } else {
                    if (serve_qmsg_id_valid(NULL, msg_id)) {
                        bool dup = false;
                        for (int qi = 0; qi < t->queued_count - 1; ++qi) {
                            if (strcmp(t->queued_msgs[qi].id, msg_id) == 0) { dup = true; break; }
                        }
                        if (!dup) snprintf(qm->id, sizeof qm->id, "%s", msg_id);
                    }
                    if (t->active_run) t->queue_paused = false;
                    t->updated_at = mcode_now_epoch();
                    s->store_dirty = true;
                    serve_save_store(s, true);
                    serve_send_thread_snapshot(s, t, "*", req_id);
                    serve_send_state(s, "*", NULL);
                }
            }
            mcode_image_list_free(&imgs);
        } else if (strcmp(action, "send_next") == 0) {
            if (t->active_run || t->queued_count <= 0) {
                serve_send_thread_snapshot(s, t, "*", req_id);
            } else {
                mcode_str next;
                mcode_image_list next_imgs;
                mcode_str_init(&next);
                mcode_image_list_init(&next_imgs);
                char err[256] = "";
                bool started = false;
                if (mcode_thread_queue_pop_front_ex(t, &next, &next_imgs) &&
                    (!serve_str_is_blank(mcode_str_cstr(&next)) || next_imgs.count > 0)) {
                    serve_apply_turn_opts(t, root);
                    started = serve_start_turn(s, t, mcode_str_cstr(&next),
                                               (const char *const *)next_imgs.items, next_imgs.count,
                                               false, err, sizeof err);
                    if (!started) {
                        mcode_thread_queue_push_front_ex(t, mcode_str_cstr(&next),
                                                         (const char *const *)next_imgs.items,
                                                         next_imgs.count);
                        t->queue_paused = true;
                        s->store_dirty = true;
                        serve_save_store(s, true);
                    }
                }
                mcode_str_free(&next);
                mcode_image_list_free(&next_imgs);
                if (started) {
                    serve_send_thread_snapshot(s, t, "*", req_id);
                    serve_send_state(s, "*", NULL);
                } else {
                    serve_send_thread_snapshot(s, t, "*", NULL);
                    serve_send_state(s, "*", NULL);
                    serve_send_error(s, from, req_id, err[0] ? err : "Could not start queued turn.");
                }
            }
        } else if (strcmp(action, "steer") == 0) {
            int idx = serve_find_queued_msg(t, msg_id);
            if (idx < 0) {
                serve_send_thread_snapshot(s, t, "*", req_id);
            } else {
                char *copy = strdup(mcode_str_cstr(&t->queued_msgs[idx].text));
                mcode_image_list imgs;
                mcode_image_list_init(&imgs);
                mcode_image_list_copy(&imgs, &t->queued_msgs[idx].images);
                if (!copy) {
                    mcode_image_list_free(&imgs);
                    serve_send_error(s, from, req_id, "Out of memory.");
                } else {
                    mcode_thread_queue_remove(t, idx);
                    s->store_dirty = true;
                    if (t->active_run) {
                        serve_save_store(s, true);
                        serve_steer_active_thread(s, t, from, req_id, copy, &imgs);
                    } else {
                        char err[256] = "";
                        serve_apply_turn_opts(t, root);
                        if (!serve_start_turn(s, t, copy,
                                              (const char *const *)imgs.items, imgs.count,
                                              false, err, sizeof err)) {
                            mcode_thread_queue_push_front_ex(t, copy,
                                                             (const char *const *)imgs.items,
                                                             imgs.count);
                            t->queue_paused = true;
                            s->store_dirty = true;
                            serve_save_store(s, true);
                            serve_send_thread_snapshot(s, t, "*", NULL);
                            serve_send_state(s, "*", NULL);
                            serve_send_error(s, from, req_id, err[0] ? err : "Could not start agent turn.");
                        } else {
                            serve_send_thread_snapshot(s, t, "*", req_id);
                            serve_send_state(s, "*", NULL);
                        }
                    }
                    mcode_image_list_free(&imgs);
                    free(copy);
                }
            }
        } else if (strcmp(action, "remove") == 0) {
            int idx = serve_find_queued_msg(t, msg_id);
            if (idx >= 0) {
                mcode_thread_queue_remove(t, idx);
                if (t->queued_count == 0) t->queue_paused = false;
                t->updated_at = mcode_now_epoch();
                s->store_dirty = true;
                serve_save_store(s, true);
            }
            serve_send_thread_snapshot(s, t, "*", req_id);
            serve_send_state(s, "*", NULL);
        } else if (strcmp(action, "move") == 0) {
            int idx = serve_find_queued_msg(t, msg_id);
            int delta = (int)ji64_or(root, "delta", 0);
            int to_idx = idx + delta;
            if (idx >= 0 && delta != 0 && to_idx >= 0 && to_idx < t->queued_count) {
                mcode_thread_queue_move(t, idx, to_idx);
                t->updated_at = mcode_now_epoch();
                s->store_dirty = true;
                serve_save_store(s, true);
            }
            serve_send_thread_snapshot(s, t, "*", req_id);
            serve_send_state(s, "*", NULL);
        } else if (strcmp(action, "replace") == 0) {
            const char *prompt = jstr_or(root, "prompt", "");
            char err[256] = "";
            mcode_image_list imgs;
            mcode_image_list_init(&imgs);
            if (!serve_resolve_rpc_images(s, from, t->workdir, root, &imgs, err, sizeof err)) {
                serve_send_error(s, from, req_id, err[0] ? err : "Attached image could not be loaded.");
            } else if (serve_str_is_blank(prompt) && imgs.count == 0) {
                serve_send_error(s, from, req_id, "Prompt is empty.");
            } else {
                int idx = serve_find_queued_msg(t, msg_id);
                if (idx >= 0) {
                    mcode_str_set(&t->queued_msgs[idx].text, prompt);
                    mcode_image_list_copy(&t->queued_msgs[idx].images, &imgs);
                } else {
                    mcode_queued_msg *qm = mcode_thread_queue_push_ex(
                        t, prompt, (const char *const *)imgs.items, imgs.count);
                    if (qm && serve_qmsg_id_valid(t, msg_id)) {
                        snprintf(qm->id, sizeof qm->id, "%s", msg_id);
                    }
                }
                t->updated_at = mcode_now_epoch();
                s->store_dirty = true;
                serve_save_store(s, true);
                serve_send_thread_snapshot(s, t, "*", req_id);
                serve_send_state(s, "*", NULL);
            }
            mcode_image_list_free(&imgs);
        } else if (strcmp(action, "clear") == 0) {
            mcode_thread_queue_clear(t);
            t->queue_paused = false;
            t->updated_at = mcode_now_epoch();
            s->store_dirty = true;
            serve_save_store(s, true);
            serve_send_thread_snapshot(s, t, "*", req_id);
            serve_send_state(s, "*", NULL);
        } else if (strcmp(action, "cancel_steer") == 0) {
            bool requeue = jbool_or(root, "requeue", false);
            if (t->steer_pending) {
                if (requeue && (t->pending_steer.len > 0 || t->pending_steer_images.count > 0)) {
                    mcode_thread_queue_push_front_ex(
                        t, mcode_str_cstr(&t->pending_steer),
                        (const char *const *)t->pending_steer_images.items,
                        t->pending_steer_images.count);
                    s->store_dirty = true;
                }
                t->steer_pending = false;
                mcode_str_clear(&t->pending_steer);
                mcode_image_list_clear(&t->pending_steer_images);
                t->updated_at = mcode_now_epoch();
                if (s->store_dirty) serve_save_store(s, true);
            }
            serve_send_thread_snapshot(s, t, "*", req_id);
            serve_send_state(s, "*", NULL);
        } else {
            serve_send_error(s, from, req_id, "Unknown queue action.");
        }
    } else if (strcmp(type, "img.upload") == 0) {
        serve_handle_image_upload(s, from, root);
    } else if (strcmp(type, "turn.stop") == 0) {
        const char *tid = jstr_or(root, "thread_id", "");
        mcode_thread *t = mcode_store_find_thread(&s->store, tid);
        if (t && t->active_run) {
            t->stop_requested = true;
            if (t->steer_pending) {
                if (t->pending_steer.len > 0 || t->pending_steer_images.count > 0) {
                    mcode_thread_queue_push_front_ex(
                        t, mcode_str_cstr(&t->pending_steer),
                        (const char *const *)t->pending_steer_images.items,
                        t->pending_steer_images.count);
                    s->store_dirty = true;
                }
                t->steer_pending = false;
                mcode_str_clear(&t->pending_steer);
                mcode_image_list_clear(&t->pending_steer_images);
            }
            if (t->queued_count > 0) {
                t->queue_paused = true;
                s->store_dirty = true;
            }
            if (s->store_dirty) serve_save_store(s, true);
            mcode_agent_stop(t->active_run);
            snprintf(t->status_text, sizeof t->status_text, "Stopping...");
            serve_send_thread_snapshot(s, t, "*", req_id);
            serve_send_state(s, "*", NULL);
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
            bool snapshot_sent = false;
            mcode_remote_apply_question_answers(&t->pending_question,
                                                yyjson_obj_get(root, "answers"));
            if (submit && t->pending_question.is_async) {
                mcode_str ans;
                mcode_str_init(&ans);
                bool has_ans = mcode_question_format_answers(&t->pending_question, &ans);
                memset(&t->pending_question, 0, sizeof t->pending_question);
                if (has_ans && t->active_run) {
                    serve_steer_active_thread(s, t, from, req_id, mcode_str_cstr(&ans), NULL);
                    snapshot_sent = true;
                } else if (has_ans) {
                    char err[128] = "";
                    (void)serve_start_turn(s, t, mcode_str_cstr(&ans), NULL, 0, false, err, sizeof err);
                }
                mcode_str_free(&ans);
            } else if (t->active_run) {
                (void)mcode_agent_respond_question(t->active_run, t, submit);
            } else {
                memset(&t->pending_question, 0, sizeof t->pending_question);
            }
            if (!snapshot_sent) {
                serve_send_thread_snapshot(s, t, "*", req_id);
                serve_send_state(s, "*", NULL);
            }
        }
    } else if (strcmp(type, "ws.status") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        bool is_git = false;
        mcode_project *proj = NULL;
        if (!serve_resolve_ws_dir(s, root, wd, sizeof wd, &is_git, &proj,
                                  pid, sizeof pid, tid, sizeof tid)) {
            yyjson_mut_doc *rdoc = NULL;
            yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "ws.status_result", from, req_id, pid, tid);
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
            (void)serve_send_doc(s, rdoc);
            yyjson_mut_doc_free(rdoc);
        } else {
            bool repo_now = false;
            char br[MCODE_BRANCH_MAX] = "", rem[512] = "";
            (void)mcode_git_inspect_repo(wd, &repo_now, br, sizeof br, rem, sizeof rem);
            if (proj && strcmp(wd, proj->path) == 0) {
                bool meta_changed = (proj->is_git_repo != repo_now) ||
                                    (br[0] && strcmp(proj->default_branch, br) != 0) ||
                                    (rem[0] && strcmp(proj->remote_url, rem) != 0);
                if (meta_changed) {
                    proj->is_git_repo = repo_now;
                    if (br[0]) snprintf(proj->default_branch, sizeof proj->default_branch, "%s", br);
                    if (rem[0]) snprintf(proj->remote_url, sizeof proj->remote_url, "%s", rem);
                    s->store_dirty = true;
                    serve_send_state(s, "*", NULL);
                }
            }
            is_git = repo_now;

            mcode_diff_file *files = NULL;
            int file_count = 0, total_add = 0, total_rem = 0;
            if (is_git && !mcode_git_list_changes(wd, &files, &file_count, &total_add, &total_rem)) {
                free(files);
                files = NULL;
                file_count = total_add = total_rem = 0;
            }
            mcode_git_sync_status sync;
            memset(&sync, 0, sizeof sync);
            if (is_git && !mcode_git_get_sync_status(wd, &sync)) {
                memset(&sync, 0, sizeof sync);
            }
            char (*ignored)[512] = NULL;
            int ignored_count = mcode_fs_list_ignored(wd, is_git, &ignored);

            yyjson_mut_doc *rdoc = NULL;
            yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "ws.status_result", from, req_id, pid, tid);
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
            yyjson_mut_obj_add_bool(rdoc, rroot, "is_git_repo", is_git);
            yyjson_mut_obj_add_int(rdoc, rroot, "total_added", total_add);
            yyjson_mut_obj_add_int(rdoc, rroot, "total_removed", total_rem);
            yyjson_mut_obj_add_val(rdoc, rroot, "sync", mcode_remote_json_sync_status(rdoc, &sync));

            yyjson_mut_val *farr = yyjson_mut_arr(rdoc);
            for (int i = 0; i < file_count; ++i) {
                yyjson_mut_arr_append(farr, mcode_remote_json_diff_file(rdoc, &files[i]));
            }
            yyjson_mut_obj_add_val(rdoc, rroot, "files", farr);

            yyjson_mut_val *igarr = yyjson_mut_arr(rdoc);
            int ig_cap = ignored_count > 2048 ? 2048 : ignored_count;
            for (int i = 0; i < ig_cap; ++i) {
                yyjson_mut_arr_add_strcpy(rdoc, igarr, ignored[i]);
            }
            yyjson_mut_obj_add_val(rdoc, rroot, "ignored", igarr);

            yyjson_mut_val *darr = yyjson_mut_arr(rdoc);
            {
                mcode_dir_entry *root_ents = NULL;
                int root_cnt = mcode_fs_list_dir(wd, "", &root_ents);
                if (root_cnt < 0) root_cnt = 0;
                yyjson_mut_val *do0 = yyjson_mut_obj(rdoc);
                yyjson_mut_obj_add_str(rdoc, do0, "path", "");
                yyjson_mut_obj_add_val(rdoc, do0, "entries",
                                       mcode_remote_json_dir_entries(rdoc, root_ents, root_cnt));
                yyjson_mut_arr_append(darr, do0);
                free(root_ents);
            }
            yyjson_val *exp_arr = yyjson_obj_get(root, "expanded_dirs");
            if (yyjson_is_arr(exp_arr)) {
                size_t ei = 0, emax = 0;
                yyjson_val *ev = NULL;
                int added = 0;
                yyjson_arr_foreach(exp_arr, ei, emax, ev) {
                    if (added >= SERVE_REMOTE_MAX_EXPANDED_DIRS) break;
                    if (!yyjson_is_str(ev)) continue;
                    const char *ep = yyjson_get_str(ev);
                    if (!ep || !ep[0] || !mcode_rel_path_is_safe(ep)) continue;
                    mcode_dir_entry *ents = NULL;
                    int ecnt = mcode_fs_list_dir(wd, ep, &ents);
                    if (ecnt < 0) {
                        free(ents);
                        continue;
                    }
                    yyjson_mut_val *do_i = yyjson_mut_obj(rdoc);
                    yyjson_mut_obj_add_strcpy(rdoc, do_i, "path", ep);
                    yyjson_mut_obj_add_val(rdoc, do_i, "entries",
                                           mcode_remote_json_dir_entries(rdoc, ents, ecnt));
                    yyjson_mut_arr_append(darr, do_i);
                    free(ents);
                    ++added;
                }
            }
            yyjson_mut_obj_add_val(rdoc, rroot, "dirs", darr);

            (void)serve_send_doc(s, rdoc);
            yyjson_mut_doc_free(rdoc);
            free(files);
            free(ignored);
        }
    } else if (strcmp(type, "fs.list_dir") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        const char *rel = jstr_or(root, "rel_path", "");
        yyjson_mut_doc *rdoc = NULL;
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "fs.list_dir_result", from, req_id, pid, tid);
        yyjson_mut_obj_add_strcpy(rdoc, rroot, "rel_path", rel);
        if (!ok_ws) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
        } else if (rel[0] && !mcode_rel_path_is_safe(rel)) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Invalid relative path.");
        } else {
            mcode_dir_entry *ents = NULL;
            int cnt = mcode_fs_list_dir(wd, rel, &ents);
            if (cnt < 0) {
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
                yyjson_mut_obj_add_str(rdoc, rroot, "error", "Directory is invalid or cannot be read.");
            } else {
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
                yyjson_mut_obj_add_val(rdoc, rroot, "entries",
                                       mcode_remote_json_dir_entries(rdoc, ents, cnt));
            }
            free(ents);
        }
        (void)serve_send_doc(s, rdoc);
        yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "fs.read") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        const char *rel = jstr_or(root, "rel_path", "");
        int64_t req_max = ji64_or(root, "max_bytes", SERVE_REMOTE_FILE_MAX_BYTES);
        if (req_max <= 0 || req_max > SERVE_REMOTE_FILE_MAX_BYTES) {
            req_max = SERVE_REMOTE_FILE_MAX_BYTES;
        }
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        yyjson_mut_doc *rdoc = NULL;
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "fs.read_result", from, req_id, pid, tid);
        yyjson_mut_obj_add_strcpy(rdoc, rroot, "rel_path", rel);
        if (!ok_ws) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
        } else if (!mcode_rel_path_is_safe(rel)) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Invalid file path.");
        } else {
            char *buf = NULL;
            size_t cap = 0;
            bool is_bin = false, trunc = false;
            int64_t fsz = 0;
            if (!mcode_file_read_preview_ex(wd, rel, (size_t)req_max,
                                            &buf, &cap, &is_bin, &trunc, &fsz)) {
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
                yyjson_mut_obj_add_str(rdoc, rroot, "error", "Could not read file on remote host.");
            } else {
                int64_t ssz = fsz, msec = 0, mnsec = 0;
                (void)mcode_file_stat(wd, rel, &ssz, &msec, &mnsec);
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
                yyjson_mut_obj_add_bool(rdoc, rroot, "is_binary", is_bin);
                yyjson_mut_obj_add_bool(rdoc, rroot, "truncated", trunc);
                yyjson_mut_obj_add_sint(rdoc, rroot, "file_size", fsz);
                yyjson_mut_obj_add_sint(rdoc, rroot, "mtime_sec", msec);
                yyjson_mut_obj_add_sint(rdoc, rroot, "mtime_nsec", mnsec);
                if (!is_bin && buf) {
                    yyjson_mut_obj_add_strcpy(rdoc, rroot, "text", buf);
                } else {
                    yyjson_mut_obj_add_str(rdoc, rroot, "text", "");
                }
                free(buf);
            }
        }
        if (!serve_send_doc(s, rdoc)) {
            /* Fallback if heavy JSON escaping exceeded 4 MiB frame cap: retry truncated at 512 KB. */
            yyjson_mut_doc_free(rdoc);
            rdoc = NULL;
            if (ok_ws && mcode_rel_path_is_safe(rel)) {
                char *buf = NULL;
                size_t cap = 0;
                bool is_bin = false, trunc = false;
                int64_t fsz = 0, ssz = 0, msec = 0, mnsec = 0;
                if (mcode_file_read_preview_ex(wd, rel, 512 * 1024,
                                               &buf, &cap, &is_bin, &trunc, &fsz)) {
                    (void)mcode_file_stat(wd, rel, &ssz, &msec, &mnsec);
                    rroot = serve_ws_doc_begin(&rdoc, "fs.read_result", from, req_id, pid, tid);
                    yyjson_mut_obj_add_strcpy(rdoc, rroot, "rel_path", rel);
                    yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
                    yyjson_mut_obj_add_bool(rdoc, rroot, "is_binary", is_bin);
                    yyjson_mut_obj_add_bool(rdoc, rroot, "truncated", true);
                    yyjson_mut_obj_add_sint(rdoc, rroot, "file_size", fsz);
                    yyjson_mut_obj_add_sint(rdoc, rroot, "mtime_sec", msec);
                    yyjson_mut_obj_add_sint(rdoc, rroot, "mtime_nsec", mnsec);
                    yyjson_mut_obj_add_strcpy(rdoc, rroot, "text", (!is_bin && buf) ? buf : "");
                    (void)serve_send_doc(s, rdoc);
                    free(buf);
                }
            }
        }
        if (rdoc) yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "fs.read_image") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        const char *raw_path = jstr_or(root, "path", "");
        const char *git_ref = jstr_or(root, "git_ref", "");
        uint8_t *buf = NULL;
        size_t len = 0;
        bool not_mod = false, ok = false;
        int64_t fsz = 0, msec = 0, mnsec = 0;

        if (git_ref[0]) {
            if (ok_ws && mcode_rel_path_is_safe(raw_path)) {
                char spec[600];
                if (strcmp(git_ref, "HEAD") == 0) {
                    snprintf(spec, sizeof spec, "HEAD:%s", raw_path);
                    ok = mcode_git_extract_ref_bytes(wd, spec, SERVE_REMOTE_IMAGE_MAX_BYTES, &buf, &len);
                } else if (strcmp(git_ref, ":") == 0 || strcmp(git_ref, ":|HEAD") == 0) {
                    snprintf(spec, sizeof spec, ":%s", raw_path);
                    ok = mcode_git_extract_ref_bytes(wd, spec, SERVE_REMOTE_IMAGE_MAX_BYTES, &buf, &len);
                    if (!ok && strcmp(git_ref, ":|HEAD") == 0) {
                        snprintf(spec, sizeof spec, "HEAD:%s", raw_path);
                        ok = mcode_git_extract_ref_bytes(wd, spec, SERVE_REMOTE_IMAGE_MAX_BYTES, &buf, &len);
                    }
                }
                if (ok && !mcode_image_bytes_have_magic(buf, len, raw_path)) {
                    free(buf); buf = NULL; len = 0; ok = false;
                }
                fsz = (int64_t)len;
            }
        } else {
            ok = serve_read_image_file(raw_path, ok_ws ? wd : NULL,
                                       jbool_or(root, "has_if_stat", false),
                                       ji64_or(root, "if_size", -1),
                                       ji64_or(root, "if_mtime_sec", -1),
                                       ji64_or(root, "if_mtime_nsec", -1),
                                       &buf, &len, &not_mod, &fsz, &msec, &mnsec);
        }

        if (!ok || not_mod) {
            yyjson_mut_doc *rdoc = NULL;
            yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "fs.read_image_result", from, req_id, pid, tid);
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", ok);
            if (not_mod) {
                yyjson_mut_obj_add_bool(rdoc, rroot, "not_modified", true);
                yyjson_mut_obj_add_sint(rdoc, rroot, "file_size", fsz);
                yyjson_mut_obj_add_sint(rdoc, rroot, "mtime_sec", msec);
                yyjson_mut_obj_add_sint(rdoc, rroot, "mtime_nsec", mnsec);
            } else {
                yyjson_mut_obj_add_str(rdoc, rroot, "error", "Image unavailable on remote host.");
            }
            (void)serve_send_doc(s, rdoc);
            yyjson_mut_doc_free(rdoc);
        } else {
            int nchunks = (int)((len + SERVE_REMOTE_IMAGE_CHUNK_BYTES - 1) / SERVE_REMOTE_IMAGE_CHUNK_BYTES);
            if (nchunks < 1) nchunks = 1;
            for (int ci = 0; ci < nchunks; ++ci) {
                size_t off = (size_t)ci * SERVE_REMOTE_IMAGE_CHUNK_BYTES;
                size_t clen = (len - off > SERVE_REMOTE_IMAGE_CHUNK_BYTES) ? SERVE_REMOTE_IMAGE_CHUNK_BYTES : (len - off);
                size_t b64_len = 0;
                char *b64 = mcode_b64_encode_alloc(buf + off, clen, &b64_len);
                if (!b64) break;
                yyjson_mut_doc *rdoc = NULL;
                yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "fs.read_image_result", from, req_id, pid, tid);
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
                yyjson_mut_obj_add_sint(rdoc, rroot, "file_size", fsz);
                yyjson_mut_obj_add_sint(rdoc, rroot, "mtime_sec", msec);
                yyjson_mut_obj_add_sint(rdoc, rroot, "mtime_nsec", mnsec);
                yyjson_mut_obj_add_int(rdoc, rroot, "chunk_index", ci);
                yyjson_mut_obj_add_int(rdoc, rroot, "chunk_count", nchunks);
                yyjson_mut_obj_add_strncpy(rdoc, rroot, "data", b64, b64_len);
                bool sent = serve_send_doc(s, rdoc);
                yyjson_mut_doc_free(rdoc);
                free(b64);
                if (!sent) break;
            }
            free(buf);
        }
    } else if (strcmp(type, "fs.write") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        const char *rel = jstr_or(root, "rel_path", "");
        yyjson_val *tv = yyjson_obj_get(root, "text");
        const char *text = yyjson_is_str(tv) ? yyjson_get_str(tv) : NULL;
        size_t tlen = yyjson_is_str(tv) ? yyjson_get_len(tv) : 0;
        bool force = jbool_or(root, "force", false);
        bool has_stat = jbool_or(root, "has_expected_stat", false);
        int64_t exp_sz = ji64_or(root, "expected_size", 0);
        int64_t exp_sec = ji64_or(root, "expected_mtime_sec", 0);
        int64_t exp_nsec = ji64_or(root, "expected_mtime_nsec", 0);

        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        yyjson_mut_doc *rdoc = NULL;
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "fs.write_result", from, req_id, pid, tid);
        yyjson_mut_obj_add_strcpy(rdoc, rroot, "rel_path", rel);
        if (!ok_ws) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
        } else if (!mcode_rel_path_is_safe(rel) || !text) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Invalid file write request.");
        } else if (tlen > SERVE_REMOTE_WRITE_MAX_BYTES) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "File exceeds remote save limit (2 MB).");
        } else {
            bool conflict = false, deleted = false;
            if (!force && has_stat) {
                int64_t csz = 0, csec = 0, cnsec = 0;
                if (!mcode_file_stat(wd, rel, &csz, &csec, &cnsec)) {
                    conflict = true;
                    deleted = true;
                } else if (csz != exp_sz || csec != exp_sec || cnsec != exp_nsec) {
                    conflict = true;
                }
            }
            if (conflict) {
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
                yyjson_mut_obj_add_bool(rdoc, rroot, "conflict", true);
                yyjson_mut_obj_add_bool(rdoc, rroot, "deleted", deleted);
                yyjson_mut_obj_add_str(rdoc, rroot, "error",
                                       deleted ? "File was deleted on remote host."
                                               : "File changed on remote host.");
            } else {
                char err[256] = "";
                if (!mcode_file_write(wd, rel, text, tlen, err, sizeof err)) {
                    yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
                    yyjson_mut_obj_add_strcpy(rdoc, rroot, "error",
                                              err[0] ? err : "Could not save file on remote host.");
                } else {
                    int64_t nsz = (int64_t)tlen, nsec = 0, nnsec = 0;
                    (void)mcode_file_stat(wd, rel, &nsz, &nsec, &nnsec);
                    yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
                    yyjson_mut_obj_add_sint(rdoc, rroot, "file_size", nsz);
                    yyjson_mut_obj_add_sint(rdoc, rroot, "mtime_sec", nsec);
                    yyjson_mut_obj_add_sint(rdoc, rroot, "mtime_nsec", nnsec);
                }
            }
        }
        (void)serve_send_doc(s, rdoc);
        yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "fs.create") == 0 || strcmp(type, "fs.mkdir") == 0 ||
               strcmp(type, "fs.rename") == 0 || strcmp(type, "fs.delete") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        const char *op = (strcmp(type, "fs.create") == 0) ? "create"
                       : (strcmp(type, "fs.mkdir") == 0)  ? "mkdir"
                       : (strcmp(type, "fs.rename") == 0) ? "rename" : "delete";
        yyjson_mut_doc *rdoc = NULL;
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "fs.op_result", from, req_id, pid, tid);
        yyjson_mut_obj_add_str(rdoc, rroot, "op", op);

        if (!ok_ws) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
        } else if (strcmp(op, "create") == 0 || strcmp(op, "mkdir") == 0) {
            const char *rel = jstr_or(root, "rel_path", "");
            char err[256] = "";
            bool ok = (strcmp(op, "create") == 0)
                ? mcode_file_create(wd, rel, err, sizeof err)
                : mcode_dir_create(wd, rel, err, sizeof err);
            yyjson_mut_obj_add_strcpy(rdoc, rroot, "rel_path", rel);
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", ok);
            if (!ok) yyjson_mut_obj_add_strcpy(rdoc, rroot, "error", err[0] ? err : "Operation failed.");
        } else if (strcmp(op, "rename") == 0) {
            const char *old_rel = jstr_or(root, "old_path", "");
            const char *new_rel = jstr_or(root, "new_path", "");
            char err[256] = "";
            bool ok = mcode_file_rename(wd, old_rel, new_rel, err, sizeof err);
            yyjson_mut_obj_add_strcpy(rdoc, rroot, "rel_path", old_rel);
            yyjson_mut_obj_add_strcpy(rdoc, rroot, "new_path", new_rel);
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", ok);
            if (!ok) yyjson_mut_obj_add_strcpy(rdoc, rroot, "error", err[0] ? err : "Rename failed.");
        } else {
            yyjson_val *parr = yyjson_obj_get(root, "paths");
            int n = yyjson_is_arr(parr) ? (int)yyjson_arr_size(parr) : 0;
            if (n > 256) n = 256;
            char (*paths)[512] = (n > 0) ? calloc((size_t)n, sizeof *paths) : NULL;
            int pcnt = 0;
            if (paths) {
                size_t i = 0, max = 0;
                yyjson_val *pv = NULL;
                yyjson_arr_foreach(parr, i, max, pv) {
                    if (pcnt >= n) break;
                    if (!yyjson_is_str(pv)) continue;
                    const char *ps = yyjson_get_str(pv);
                    if (ps && ps[0]) {
                        snprintf(paths[pcnt], sizeof paths[pcnt], "%s", ps);
                        pcnt++;
                    }
                }
            }
            yyjson_mut_val *del_arr = yyjson_mut_arr(rdoc);
            int deleted = 0, failed = 0;
            char first_err[256] = "";
            for (int i = 0; i < pcnt; ++i) {
                bool covered = false;
                for (int j = 0; j < pcnt; ++j) {
                    if (i == j) continue;
                    size_t alen = strlen(paths[j]);
                    while (alen > 0 && paths[j][alen - 1] == '/') --alen;
                    if (alen > 0 && strncmp(paths[i], paths[j], alen) == 0 && paths[i][alen] == '/') {
                        covered = true;
                        break;
                    }
                }
                if (covered) continue;
                char err[256] = "";
                if (mcode_file_delete(wd, paths[i], err, sizeof err)) {
                    yyjson_mut_arr_add_strcpy(rdoc, del_arr, paths[i]);
                    deleted++;
                } else {
                    if (!first_err[0]) {
                        snprintf(first_err, sizeof first_err, "%s", err[0] ? err : "Delete failed.");
                    }
                    failed++;
                }
            }
            free(paths);
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", failed == 0 && deleted > 0);
            yyjson_mut_obj_add_int(rdoc, rroot, "deleted_count", deleted);
            yyjson_mut_obj_add_int(rdoc, rroot, "failed_count", failed);
            yyjson_mut_obj_add_val(rdoc, rroot, "deleted_paths", del_arr);
            if (first_err[0]) yyjson_mut_obj_add_strcpy(rdoc, rroot, "error", first_err);
        }
        (void)serve_send_doc(s, rdoc);
        yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "fs.list_files") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        bool is_git = false;
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, &is_git, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        yyjson_mut_doc *rdoc = NULL;
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "fs.list_files_result", from, req_id, pid, tid);
        if (!ok_ws) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
        } else {
            char (*paths)[512] = NULL;
            int cnt = mcode_project_list_files(wd, is_git, &paths, 4096);
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
            yyjson_mut_val *arr = yyjson_mut_arr(rdoc);
            for (int i = 0; i < cnt; ++i) {
                yyjson_mut_arr_add_strcpy(rdoc, arr, paths[i]);
            }
            yyjson_mut_obj_add_val(rdoc, rroot, "files", arr);
            free(paths);
        }
        (void)serve_send_doc(s, rdoc);
        yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "fs.search") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        bool is_git = false;
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, &is_git, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        const char *query = jstr_or(root, "query", "");
        mcode_search_opts sopts = {
            .case_sensitive = jbool_or(root, "case_sensitive", false),
            .use_regex = jbool_or(root, "use_regex", false),
            .include_glob = jstr_or(root, "include_glob", ""),
            .exclude_glob = jstr_or(root, "exclude_glob", ""),
        };
        yyjson_mut_doc *rdoc = NULL;
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "fs.search_result", from, req_id, pid, tid);
        yyjson_mut_obj_add_strcpy(rdoc, rroot, "query", query);
        if (!ok_ws) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
        } else {
            mcode_search_hit *hits = calloc(200, sizeof *hits);
            char err[192] = "";
            int n = hits ? mcode_project_search_text_ex(wd, is_git, query, &sopts,
                                                        hits, 200, err, sizeof err) : -1;
            if (n < 0) {
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
                yyjson_mut_obj_add_strcpy(rdoc, rroot, "error", err[0] ? err : "Search failed.");
            } else {
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
                yyjson_mut_val *arr = yyjson_mut_arr(rdoc);
                for (int i = 0; i < n; ++i) {
                    yyjson_mut_arr_append(arr, mcode_remote_json_search_hit(rdoc, &hits[i]));
                }
                yyjson_mut_obj_add_val(rdoc, rroot, "hits", arr);
            }
            free(hits);
        }
        (void)serve_send_doc(s, rdoc);
        yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "fs.replace") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        bool is_git = false;
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, &is_git, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        const char *query = jstr_or(root, "query", "");
        const char *replacement = jstr_or(root, "replacement", "");
        mcode_search_opts sopts = {
            .case_sensitive = jbool_or(root, "case_sensitive", false),
            .use_regex = jbool_or(root, "use_regex", false),
            .include_glob = jstr_or(root, "include_glob", ""),
            .exclude_glob = jstr_or(root, "exclude_glob", ""),
        };
        yyjson_mut_doc *rdoc = NULL;
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "fs.replace_result", from, req_id, pid, tid);
        if (!ok_ws) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
        } else {
            mcode_replace_result rres;
            memset(&rres, 0, sizeof rres);
            char err[192] = "";
            bool ok = mcode_project_replace_text(wd, is_git, query, replacement, &sopts,
                                                 &rres, err, sizeof err);
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", ok);
            yyjson_mut_obj_add_int(rdoc, rroot, "files_changed", rres.files_changed);
            yyjson_mut_obj_add_int(rdoc, rroot, "replacements", rres.replacements);
            yyjson_mut_obj_add_int(rdoc, rroot, "files_skipped", rres.files_skipped);
            if (!ok) yyjson_mut_obj_add_strcpy(rdoc, rroot, "error", err[0] ? err : "Replace failed.");
        }
        (void)serve_send_doc(s, rdoc);
        yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "git.diff") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        const char *rel = jstr_or(root, "rel_path", "");
        bool staged = jbool_or(root, "staged", false);
        bool untracked = jbool_or(root, "untracked", false);
        const char *status = jstr_or(root, "status", "M");
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        yyjson_mut_doc *rdoc = NULL;
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "git.diff_result", from, req_id, pid, tid);
        yyjson_mut_obj_add_strcpy(rdoc, rroot, "rel_path", rel);
        yyjson_mut_obj_add_bool(rdoc, rroot, "staged", staged);
        if (!ok_ws) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
        } else if (!mcode_rel_path_is_safe(rel)) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Invalid relative path.");
        } else {
            mcode_diff_file df;
            memset(&df, 0, sizeof df);
            snprintf(df.path, sizeof df.path, "%s", rel);
            snprintf(df.status, sizeof df.status, "%s", status);
            df.staged = staged;
            df.unstaged = !staged;
            df.untracked = untracked;
            char *old_t = NULL, *new_t = NULL;
            if (!mcode_git_load_file_diff(wd, &df, &old_t, &new_t)) {
                free(old_t);
                free(new_t);
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
                yyjson_mut_obj_add_str(rdoc, rroot, "error", "Could not load file diff on remote host.");
            } else {
                serve_truncate_utf8_cap(old_t, SERVE_REMOTE_DIFF_SIDE_MAX,
                                        "\n... [truncated for remote diff] ...\n");
                serve_truncate_utf8_cap(new_t, SERVE_REMOTE_DIFF_SIDE_MAX,
                                        "\n... [truncated for remote diff] ...\n");
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
                yyjson_mut_obj_add_strcpy(rdoc, rroot, "old_text", old_t ? old_t : "");
                yyjson_mut_obj_add_strcpy(rdoc, rroot, "new_text", new_t ? new_t : "");
                free(old_t);
                free(new_t);
            }
        }
        (void)serve_send_doc(s, rdoc);
        yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "git.action") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        mcode_project *proj = NULL;
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, &proj,
                                          pid, sizeof pid, tid, sizeof tid);
        const char *action = jstr_or(root, "action", "");
        const char *rel = jstr_or(root, "rel_path", "");
        yyjson_mut_doc *rdoc = NULL;
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "git.action_result", from, req_id, pid, tid);
        yyjson_mut_obj_add_strcpy(rdoc, rroot, "action", action);
        if (rel[0]) yyjson_mut_obj_add_strcpy(rdoc, rroot, "rel_path", rel);

        char err[256] = "";
        char ok_msg[192] = "";
        bool ok = false;
        bool started_op = false;
        mcode_git_op_kind op_kind = MCODE_GIT_OP_NONE;

        if (!ok_ws) {
            snprintf(err, sizeof err, "Project not found on remote host.");
        } else if (strcmp(action, "init") == 0) {
            ok = mcode_git_init_repo(wd, err, sizeof err);
            if (ok && proj) {
                (void)mcode_git_inspect_repo(proj->path, &proj->is_git_repo,
                                             proj->default_branch, sizeof proj->default_branch,
                                             proj->remote_url, sizeof proj->remote_url);
                s->store_dirty = true;
                serve_save_store(s, true);
                serve_send_state(s, "*", NULL);
                snprintf(ok_msg, sizeof ok_msg, "Initialized Git repository.");
            }
        } else if (strcmp(action, "stage") == 0) {
            ok = mcode_rel_path_is_safe(rel) && mcode_git_stage_file(wd, rel, err, sizeof err);
        } else if (strcmp(action, "unstage") == 0) {
            ok = mcode_rel_path_is_safe(rel) && mcode_git_unstage_file(wd, rel, err, sizeof err);
        } else if (strcmp(action, "stage_all") == 0) {
            ok = mcode_git_stage_all(wd, err, sizeof err);
        } else if (strcmp(action, "unstage_all") == 0) {
            ok = mcode_git_unstage_all(wd, err, sizeof err);
        } else if (strcmp(action, "discard") == 0) {
            bool untracked = jbool_or(root, "untracked", false);
            ok = mcode_rel_path_is_safe(rel) && mcode_git_discard_file(wd, rel, untracked, err, sizeof err);
            if (ok) snprintf(ok_msg, sizeof ok_msg, "%s",
                             untracked ? "Deleted untracked file." : "Discarded file changes.");
        } else if (strcmp(action, "discard_all") == 0) {
            ok = mcode_git_discard_all(wd, err, sizeof err);
            if (ok) snprintf(ok_msg, sizeof ok_msg, "Discarded all unstaged changes.");
        } else if (strcmp(action, "add_to_gitignore") == 0) {
            ok = mcode_rel_path_is_safe(rel) && mcode_git_add_to_gitignore(wd, rel, err, sizeof err);
            if (ok) snprintf(ok_msg, sizeof ok_msg, "Added to .gitignore.");
        } else if (strcmp(action, "resolve_conflict") == 0) {
            bool use_ours = jbool_or(root, "use_ours", true);
            ok = mcode_rel_path_is_safe(rel) && mcode_git_resolve_conflict(wd, rel, use_ours, err, sizeof err);
            if (ok) snprintf(ok_msg, sizeof ok_msg, "%s",
                             use_ours ? "Resolved conflict using ours." : "Resolved conflict using theirs.");
        } else if (strcmp(action, "commit") == 0) {
            const char *msg = jstr_or(root, "message", "");
            bool staged_only = jbool_or(root, "staged_only", false);
            const char *followup = jstr_or(root, "followup", "");
            ok = staged_only ? mcode_git_commit_staged(wd, msg, err, sizeof err)
                             : mcode_git_commit_all(wd, msg, err, sizeof err);
            if (ok) {
                snprintf(ok_msg, sizeof ok_msg, "Changes committed.");
                if (strcmp(followup, "push") == 0 || strcmp(followup, "sync") == 0) {
                    mcode_git_sync_status st;
                    memset(&st, 0, sizeof st);
                    (void)mcode_git_get_sync_status(wd, &st);
                    bool need_pub = (st.valid && !st.has_upstream && !st.is_unborn &&
                                     !st.is_detached && st.has_remote);
                    op_kind = need_pub ? MCODE_GIT_OP_PUBLISH
                            : (strcmp(followup, "sync") == 0 ? MCODE_GIT_OP_SYNC : MCODE_GIT_OP_PUSH);
                    char op_err[192] = "";
                    started_op = serve_start_git_op(s, from, req_id, pid, tid, wd, op_kind,
                                                    op_err, sizeof op_err);
                }
            }
        } else if (strcmp(action, "branch_create") == 0) {
            const char *br = jstr_or(root, "branch", "");
            ok = mcode_git_create_branch(wd, br, NULL, err, sizeof err);
            if (ok) snprintf(ok_msg, sizeof ok_msg, "Created and switched branch.");
        } else if (strcmp(action, "branch_checkout") == 0) {
            const char *br = jstr_or(root, "branch", "");
            ok = mcode_git_checkout_branch(wd, br, err, sizeof err);
            if (ok) snprintf(ok_msg, sizeof ok_msg, "Switched branch.");
        } else if (strcmp(action, "branch_delete") == 0) {
            const char *br = jstr_or(root, "branch", "");
            bool force = jbool_or(root, "force", false);
            ok = mcode_git_delete_branch(wd, br, force, err, sizeof err);
            if (ok) snprintf(ok_msg, sizeof ok_msg, "Branch deleted.");
        } else if (strcmp(action, "stash_push") == 0) {
            const char *msg = jstr_or(root, "message", "");
            bool incl = jbool_or(root, "include_untracked", true);
            ok = mcode_git_stash_push(wd, msg, incl, err, sizeof err);
            if (ok) snprintf(ok_msg, sizeof ok_msg, "Saved changes to stash.");
        } else if (strcmp(action, "stash_pop") == 0) {
            const char *ref = jstr_or(root, "ref", "");
            ok = mcode_git_stash_pop(wd, ref, err, sizeof err);
            if (ok) snprintf(ok_msg, sizeof ok_msg, "Popped stash.");
        } else if (strcmp(action, "stash_apply") == 0) {
            const char *ref = jstr_or(root, "ref", "");
            ok = mcode_git_stash_apply(wd, ref, err, sizeof err);
            if (ok) snprintf(ok_msg, sizeof ok_msg, "Applied stash.");
        } else if (strcmp(action, "stash_drop") == 0) {
            const char *ref = jstr_or(root, "ref", "");
            ok = mcode_git_stash_drop(wd, ref, err, sizeof err);
            if (ok) snprintf(ok_msg, sizeof ok_msg, "Dropped stash.");
        } else if (strcmp(action, "worktree_remove") == 0) {
            const char *wt_path = jstr_or(root, "wt_path", "");
            bool force = jbool_or(root, "force", false);
            /* Trust boundary: only remove a non-main worktree actually listed for this repo. */
            mcode_git_worktree wts[32];
            int wcnt = mcode_git_list_worktrees(wd, wts, 32);
            const char *matched_wt = NULL;
            for (int i = 0; i < wcnt; ++i) {
                if (!wts[i].is_main && strcmp(wts[i].path, wt_path) == 0) {
                    matched_wt = wts[i].path;
                    break;
                }
            }
            if (!matched_wt) {
                snprintf(err, sizeof err, "Worktree not found in this repository.");
            } else {
                ok = mcode_git_worktree_remove(wd, matched_wt, force, err, sizeof err);
                if (ok) snprintf(ok_msg, sizeof ok_msg, "Worktree removed.");
            }
        } else {
            snprintf(err, sizeof err, "Unknown Git action.");
        }

        yyjson_mut_obj_add_bool(rdoc, rroot, "ok", ok);
        if (ok_msg[0]) yyjson_mut_obj_add_strcpy(rdoc, rroot, "message", ok_msg);
        if (!ok) yyjson_mut_obj_add_strcpy(rdoc, rroot, "error", err[0] ? err : "Git action failed.");
        if (started_op) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "started_op", true);
            yyjson_mut_obj_add_str(rdoc, rroot, "op", mcode_remote_git_op_name(op_kind));
        }
        (void)serve_send_doc(s, rdoc);
        yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "git.op") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        const char *op_name = jstr_or(root, "op", "");
        mcode_git_op_kind kind = mcode_remote_git_op_from_name(op_name);
        char err[256] = "";
        if (!ok_ws || !serve_start_git_op(s, from, req_id, pid, tid, wd, kind, err, sizeof err)) {
            yyjson_mut_doc *rdoc = NULL;
            yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "git.op_done", from, req_id, pid, tid);
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_strcpy(rdoc, rroot, "op", op_name);
            yyjson_mut_obj_add_strcpy(rdoc, rroot, "error",
                                      !ok_ws ? "Project not found on remote host."
                                             : (err[0] ? err : "Could not start Git operation."));
            (void)serve_send_doc(s, rdoc);
            yyjson_mut_doc_free(rdoc);
        }
    } else if (strcmp(type, "git.tools") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        yyjson_mut_doc *rdoc = NULL;
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "git.tools_result", from, req_id, pid, tid);
        if (!ok_ws) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
        } else {
            mcode_git_branch branches[64];
            mcode_git_stash_entry stashes[32];
            mcode_git_commit commits[40];
            mcode_git_worktree wts[32];
            int bc = mcode_git_list_branches(wd, branches, 64);
            int sc = mcode_git_stash_list(wd, stashes, 32);
            int cc = mcode_git_log(wd, 40, commits);
            int wc = mcode_git_list_worktrees(wd, wts, 32);

            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
            yyjson_mut_val *barr = yyjson_mut_arr(rdoc);
            for (int i = 0; i < bc; ++i) yyjson_mut_arr_append(barr, mcode_remote_json_git_branch(rdoc, &branches[i]));
            yyjson_mut_obj_add_val(rdoc, rroot, "branches", barr);

            yyjson_mut_val *sarr = yyjson_mut_arr(rdoc);
            for (int i = 0; i < sc; ++i) yyjson_mut_arr_append(sarr, mcode_remote_json_git_stash(rdoc, &stashes[i]));
            yyjson_mut_obj_add_val(rdoc, rroot, "stashes", sarr);

            yyjson_mut_val *carr = yyjson_mut_arr(rdoc);
            for (int i = 0; i < cc; ++i) yyjson_mut_arr_append(carr, mcode_remote_json_git_commit(rdoc, &commits[i]));
            yyjson_mut_obj_add_val(rdoc, rroot, "commits", carr);

            yyjson_mut_val *warr = yyjson_mut_arr(rdoc);
            for (int i = 0; i < wc; ++i) yyjson_mut_arr_append(warr, mcode_remote_json_git_worktree(rdoc, &wts[i]));
            yyjson_mut_obj_add_val(rdoc, rroot, "worktrees", warr);
        }
        (void)serve_send_doc(s, rdoc);
        yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "git.show_commit") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        const char *hash = jstr_or(root, "hash", "");
        yyjson_mut_doc *rdoc = NULL;
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "git.show_commit_result", from, req_id, pid, tid);
        yyjson_mut_obj_add_strcpy(rdoc, rroot, "hash", hash);
        if (!ok_ws) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
        } else if (!serve_commit_hash_safe(hash)) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Invalid commit hash.");
        } else {
            char *patch = NULL;
            if (!mcode_git_show_commit(wd, hash, 512 * 1024, &patch) || !patch) {
                free(patch);
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
                yyjson_mut_obj_add_str(rdoc, rroot, "error", "Could not load commit diff.");
            } else {
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
                yyjson_mut_obj_add_strcpy(rdoc, rroot, "patch", patch);
                free(patch);
            }
        }
        (void)serve_send_doc(s, rdoc);
        yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "git.commit_ctx") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        bool staged_only = jbool_or(root, "staged_only", false);
        yyjson_mut_doc *rdoc = NULL;
        yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "git.commit_ctx_result", from, req_id, pid, tid);
        yyjson_mut_obj_add_bool(rdoc, rroot, "staged_only", staged_only);
        if (!ok_ws) {
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
        } else {
            char *ctx = NULL;
            if (!mcode_git_collect_commit_context(wd, staged_only, 8192, &ctx) || !ctx) {
                free(ctx);
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
                yyjson_mut_obj_add_str(rdoc, rroot, "error",
                                       staged_only ? "No staged changes to summarize."
                                                   : "No changes to summarize.");
            } else {
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
                yyjson_mut_obj_add_strcpy(rdoc, rroot, "context", ctx);
                free(ctx);
            }
        }
        (void)serve_send_doc(s, rdoc);
        yyjson_mut_doc_free(rdoc);
    } else if (strcmp(type, "git.create_pr") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        bool ok_ws = serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                          pid, sizeof pid, tid, sizeof tid);
        mcode_mutex_lock(&s->mu);
        bool busy = s->pr_running;
        mcode_mutex_unlock(&s->mu);
        if (!ok_ws || busy) {
            yyjson_mut_doc *rdoc = NULL;
            yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "git.create_pr_result", from, req_id, pid, tid);
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error",
                                   !ok_ws ? "Project not found on remote host."
                                          : "A Pull Request operation is already running on this machine.");
            (void)serve_send_doc(s, rdoc);
            yyjson_mut_doc_free(rdoc);
        } else {
            if (s->pr_thread_joinable) {
                mcode_thread_join(s->pr_thread);
                s->pr_thread_joinable = false;
            }
            serve_pr_arg *pa = calloc(1, sizeof *pa);
            if (!pa) {
                serve_send_error(s, from, req_id, "Out of memory.");
            } else {
                pa->srv = s;
                snprintf(pa->workdir, sizeof pa->workdir, "%s", wd);
                snprintf(pa->title, sizeof pa->title, "%s", jstr_or(root, "title", ""));
                snprintf(pa->body, sizeof pa->body, "%s", jstr_or(root, "body", ""));
                snprintf(pa->commit_msg, sizeof pa->commit_msg, "%s", jstr_or(root, "commit_msg", ""));
                pa->staged_only = jbool_or(root, "staged_only", false);
                mcode_mutex_lock(&s->mu);
                s->pr_running = true;
                s->pr_done = false;
                snprintf(s->pr_requester, sizeof s->pr_requester, "%s", from);
                snprintf(s->pr_project_id, sizeof s->pr_project_id, "%s", pid);
                snprintf(s->pr_thread_id, sizeof s->pr_thread_id, "%s", tid);
                snprintf(s->pr_req_id, sizeof s->pr_req_id, "%s", req_id);
                mcode_mutex_unlock(&s->mu);
                if (mcode_thread_create(&s->pr_thread, serve_pr_thread_fn, pa)) {
                    s->pr_thread_joinable = true;
                } else {
                    mcode_mutex_lock(&s->mu);
                    s->pr_running = false;
                    mcode_mutex_unlock(&s->mu);
                    free(pa);
                    serve_send_error(s, from, req_id, "Could not start PR creation.");
                }
            }
        }
    } else if (strcmp(type, "term.open") == 0) {
        char wd[MCODE_PATH_MAX] = "", pid[MCODE_ID_MAX] = "", tid[MCODE_ID_MAX] = "";
        if (!from[0] || !serve_resolve_ws_dir(s, root, wd, sizeof wd, NULL, NULL,
                                              pid, sizeof pid, tid, sizeof tid)) {
            yyjson_mut_doc *rdoc = NULL;
            yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "term.opened", from, req_id, pid, tid);
            yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
            yyjson_mut_obj_add_str(rdoc, rroot, "error", "Project not found on remote host.");
            (void)serve_send_doc(s, rdoc);
            yyjson_mut_doc_free(rdoc);
        } else {
            serve_term_slot *slot = NULL;
            for (int i = 0; i < MCODE_SERVE_MAX_TERMS; ++i) {
                if (!s->terms[i].active) { slot = &s->terms[i]; break; }
            }
            if (!slot) {
                yyjson_mut_doc *rdoc = NULL;
                yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "term.opened", from, req_id, pid, tid);
                yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
                yyjson_mut_obj_add_str(rdoc, rroot, "error", "Too many open remote terminals on this machine.");
                (void)serve_send_doc(s, rdoc);
                yyjson_mut_doc_free(rdoc);
            } else {
                yyjson_val *cv = yyjson_obj_get(root, "cols");
                yyjson_val *rv = yyjson_obj_get(root, "rows");
                int cols = yyjson_is_int(cv) ? (int)yyjson_get_int(cv) : 80;
                int rows = yyjson_is_int(rv) ? (int)yyjson_get_int(rv) : 24;
                if (cols < 2) cols = 80;
                if (rows < 1) rows = 24;
                if (cols > 500) cols = 500;
                if (rows > 200) rows = 200;

                slot->serve = s;
                slot->exited_sent = false;
                snprintf(slot->term_id, sizeof slot->term_id, "term-%llu",
                         (unsigned long long)++s->term_seq);
                snprintf(slot->owner, sizeof slot->owner, "%s", from);
                snprintf(slot->project_id, sizeof slot->project_id, "%s", pid);

                cui_vterm_desc desc;
                memset(&desc, 0, sizeof desc);
                char shell_buf[MCODE_PATH_MAX];
                const char *shell_argv[3] = { NULL, "-NoLogo", NULL };
                if (mcode_default_terminal_shell(shell_buf, sizeof shell_buf)) {
                    shell_argv[0] = shell_buf;
                    desc.shell = shell_buf;
                    desc.argv = shell_argv;
                }
                desc.cwd = wd;
                desc.cols = cols;
                desc.rows = rows;
                desc.scrollback_lines = 1;
                desc.user = slot;
                desc.on_wakeup = serve_term_on_wakeup;
                desc.on_output = serve_term_on_output;
                desc.on_exit = serve_term_on_exit;

                mcode_git_auth_env ga;
                memset(&ga, 0, sizeof ga);
                if (s->settings.mcode.github_token[0]) {
                    if (mcode_git_auth_env_build(&ga, s->settings.mcode.github_token,
                                                 -1, false, false, true)) {
                        desc.env = ga.ptrs;
                    }
                }
                cui_vterm_session *sess = cui_vterm_create(&desc);
                mcode_git_auth_env_free(&ga);

                if (!sess) {
                    slot->term_id[0] = '\0';
                    slot->owner[0] = '\0';
                    slot->project_id[0] = '\0';
                    yyjson_mut_doc *rdoc = NULL;
                    yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "term.opened", from, req_id, pid, tid);
                    yyjson_mut_obj_add_bool(rdoc, rroot, "ok", false);
                    yyjson_mut_obj_add_str(rdoc, rroot, "error", "Failed to start shell on remote host.");
                    (void)serve_send_doc(s, rdoc);
                    yyjson_mut_doc_free(rdoc);
                } else {
                    slot->session = sess;
                    slot->active = true;
                    yyjson_mut_doc *rdoc = NULL;
                    yyjson_mut_val *rroot = serve_ws_doc_begin(&rdoc, "term.opened", from, req_id, pid, tid);
                    yyjson_mut_obj_add_bool(rdoc, rroot, "ok", true);
                    yyjson_mut_obj_add_strcpy(rdoc, rroot, "term_id", slot->term_id);
                    yyjson_mut_obj_add_strcpy(rdoc, rroot, "cwd", wd);
                    (void)serve_send_doc(s, rdoc);
                    yyjson_mut_doc_free(rdoc);
                }
            }
        }
    } else if (strcmp(type, "term.input") == 0) {
        const char *tid = jstr_or(root, "term_id", "");
        serve_term_slot *slot = serve_term_find(s, tid, from);
        yyjson_val *dv = yyjson_obj_get(root, "data");
        if (slot && slot->session && yyjson_is_str(dv)) {
            size_t raw_len = 0;
            uint8_t *raw = mcode_b64_decode_alloc(yyjson_get_str(dv), yyjson_get_len(dv),
                                                  256 * 1024, &raw_len);
            if (raw && raw_len > 0) {
                cui_vterm_write(slot->session, (const char *)raw, raw_len);
            }
            free(raw);
        }
    } else if (strcmp(type, "term.resize") == 0) {
        const char *tid = jstr_or(root, "term_id", "");
        serve_term_slot *slot = serve_term_find(s, tid, from);
        if (slot && slot->session) {
            yyjson_val *cv = yyjson_obj_get(root, "cols");
            yyjson_val *rv = yyjson_obj_get(root, "rows");
            int cols = yyjson_is_int(cv) ? (int)yyjson_get_int(cv) : 80;
            int rows = yyjson_is_int(rv) ? (int)yyjson_get_int(rv) : 24;
            if (cols < 2) cols = 2;
            if (rows < 1) rows = 1;
            if (cols > 500) cols = 500;
            if (rows > 200) rows = 200;
            cui_vterm_resize(slot->session, cols, rows);
        }
    } else if (strcmp(type, "term.close") == 0) {
        const char *tid = jstr_or(root, "term_id", "");
        serve_term_slot *slot = serve_term_find(s, tid, from);
        if (slot) serve_term_destroy_slot(slot);
    } else if (strcmp(type, "error") == 0) {
        /* Relay notifies sender when a target peer is offline; reap orphaned PTYs and login procs. */
        if (strcmp(jstr_or(root, "code", ""), "offline") == 0) {
            const char *dead_peer = jstr_or(root, "to", "");
            if (dead_peer[0]) {
                serve_term_close_for_owner(s, dead_peer);
                if (s->login_proc && strcmp(s->login_requester, dead_peer) == 0) {
                    serve_stop_login_proc(s);
                }
            }
        }
    }

    yyjson_doc_free(doc);
}

static bool serve_backoff_sleep(mcode_serve *s, int *backoff_ms) {
    int wait_ms = *backoff_ms;
    for (int waited = 0; waited < wait_ms; waited += 100) {
        mcode_mutex_lock(&s->mu);
        bool stopping = s->stop;
        mcode_mutex_unlock(&s->mu);
        if (stopping) return false;
        serve_sleep_ms(100);
    }
    if (*backoff_ms < 5000) {
        *backoff_ms *= 2;
        if (*backoff_ms > 5000) *backoff_ms = 5000;
    }
    return true;
}

static void *serve_net_thread_fn(void *arg) {
    mcode_serve *s = (mcode_serve *)arg;
    int backoff_ms = 1000;
    int idle_lim_ms = s->opts.keepalive_idle_ms > 0 ? s->opts.keepalive_idle_ms : 15000;
    int pong_lim_ms = s->opts.keepalive_timeout_ms > 0 ? s->opts.keepalive_timeout_ms : 12000;
    int poll_ms = 250;
    if (idle_lim_ms >= 40 && poll_ms > idle_lim_ms / 2) poll_ms = idle_lim_ms / 2;
    if (pong_lim_ms >= 40 && poll_ms > pong_lim_ms / 2) poll_ms = pong_lim_ms / 2;
    if (poll_ms < 20) poll_ms = 20;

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
            if (!serve_backoff_sleep(s, &backoff_ms)) return NULL;
            continue;
        }

        if (!mcode_conn_handshake_client(fd, s->opts.auth_key, 5000, &s->conn, err, sizeof err)) {
            if (s->opts.verbose) {
                fprintf(stderr, "[mcode-serve] handshake failed: %s\n", err);
            }
            if (!serve_backoff_sleep(s, &backoff_ms)) return NULL;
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
        bool sent = hjson && mcode_conn_send(&s->conn, hjson, hlen);
        free(hjson);

        if (!sent) {
            mcode_conn_destroy(&s->conn);
            if (!serve_backoff_sleep(s, &backoff_ms)) return NULL;
            continue;
        }

        mcode_mutex_lock(&s->mu);
        s->conn_active = true;
        s->connected = true;
        s->work_wake = true;
        mcode_cond_broadcast(&s->work_cv);
        mcode_mutex_unlock(&s->mu);

        if (s->opts.verbose) {
            fprintf(stderr, "[mcode-serve] connected to relay %s:%d as '%s' (id=%s)\n",
                    s->host, s->port, s->worker_name, s->worker_id);
            fflush(stderr);
        }

        double last_rx_mono = mcode_now_mono();
        int64_t last_wall = mcode_now_epoch();
        bool ping_pending = false;
        double ping_sent_mono = 0.0;
        bool got_any_frame = false;
        for (;;) {
            mcode_mutex_lock(&s->mu);
            stopping = s->stop;
            mcode_mutex_unlock(&s->mu);
            if (stopping) break;

            char *buf = NULL;
            size_t len = 0;
            int r = mcode_conn_recv(&s->conn, poll_ms, &buf, &len);
            if (r == 0) {
                double now = mcode_now_mono();
                int64_t wall = mcode_now_epoch();
                bool woke = (wall - last_wall >= 5 || last_wall - wall >= 5);
                last_wall = wall;
                if (!got_any_frame && (now - last_rx_mono) * 1000.0 >= (double)pong_lim_ms) {
                    break;
                }
                if (!ping_pending) {
                    if (woke || (now - last_rx_mono) * 1000.0 >= (double)idle_lim_ms) {
                        static const char ping_msg[] = "{\"type\":\"ping\"}";
                        if (!mcode_conn_send(&s->conn, ping_msg, sizeof(ping_msg) - 1)) break;
                        ping_pending = true;
                        ping_sent_mono = now;
                    }
                } else if (woke || (now - ping_sent_mono) * 1000.0 >= (double)pong_lim_ms) {
                    break;
                }
                continue;
            }
            if (r < 0 || !buf) break;
            last_rx_mono = mcode_now_mono();
            last_wall = mcode_now_epoch();
            ping_pending = false;
            if (!got_any_frame) {
                got_any_frame = true;
                backoff_ms = 1000;
            }

            /* Fast-path ping/pong right on net thread */
            if (len < 64 && strstr(buf, "\"ping\"")) {
                static const char pong_msg[] = "{\"type\":\"pong\"}";
                bool pok = mcode_conn_send(&s->conn, pong_msg, sizeof(pong_msg) - 1);
                free(buf);
                if (!pok) break;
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
        s->work_wake = true;
        mcode_cond_broadcast(&s->work_cv);
        stopping = s->stop;
        mcode_mutex_unlock(&s->mu);

        if (!stopping && s->opts.verbose) {
            fprintf(stderr, "[mcode-serve] disconnected from relay; reconnecting...\n");
        }
        if (!stopping && !got_any_frame) {
            if (!serve_backoff_sleep(s, &backoff_ms)) return NULL;
        }
    }
    return NULL;
}

static void *serve_work_thread_fn(void *arg) {
    mcode_serve *s = (mcode_serve *)arg;

    for (;;) {
        mcode_mutex_lock(&s->mu);
        bool stopping = s->stop;
        bool is_connected = s->connected;
        mcode_mutex_unlock(&s->mu);
        if (stopping) break;
        if (s->was_connected && !is_connected) {
            serve_term_close_all(s);
            serve_uploads_clear_all(s);
            for (int ti = 0; ti < s->store.thread_count; ++ti) {
                s->store.threads[ti].remote_stream_dirty = false;
            }
        } else if (!s->was_connected && is_connected) {
            s->last_stream_bytes = 0;
            s->last_stream_send_dur = 0.0;
            /* Push fresh state on connect/reconnect so clients catch up even on in-place worker replacement */
            serve_send_state(s, "*", NULL);
        }
        s->was_connected = is_connected;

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
            bool had_steer_pending = t->steer_pending;
            size_t had_steer_len = t->pending_steer.len;
            int had_steer_imgs = t->pending_steer_images.count;
            bool finished = false;
            bool changed = mcode_agent_poll(t->active_run, t, &s->usage, &s->commands, &finished);
            bool urgent = finished ||
                          (had_approval != t->pending_approval.active) ||
                          (had_question != t->pending_question.active) ||
                          (had_steer_pending != t->steer_pending) ||
                          (had_steer_len != t->pending_steer.len) ||
                          (had_steer_imgs != t->pending_steer_images.count);

            if (finished) {
                mcode_agent_destroy(t->active_run);
                t->active_run = NULL;
                bool was_stopped = t->stop_requested;
                t->stop_requested = false;
                bool last_failed = (t->turn_count > 0 && t->turns[t->turn_count - 1].failed);
                t->turns_dirty = true;
                s->store_dirty = true;

                if (!was_stopped && t->steer_pending &&
                    (!serve_str_is_blank(mcode_str_cstr(&t->pending_steer)) ||
                     t->pending_steer_images.count > 0)) {
                    char *sp = strdup(mcode_str_cstr(&t->pending_steer));
                    mcode_image_list simgs;
                    mcode_image_list_init(&simgs);
                    mcode_image_list_copy(&simgs, &t->pending_steer_images);
                    t->steer_pending = false;
                    mcode_str_clear(&t->pending_steer);
                    mcode_image_list_clear(&t->pending_steer_images);
                    if (sp) {
                        char err[128] = "";
                        if (!serve_start_turn(s, t, sp,
                                              (const char *const *)simgs.items, simgs.count,
                                              true, err, sizeof err)) {
                            mcode_thread_queue_push_front_ex(t, sp,
                                                             (const char *const *)simgs.items,
                                                             simgs.count);
                            t->queue_paused = true;
                        }
                        free(sp);
                    }
                    mcode_image_list_free(&simgs);
                } else if (!was_stopped && !last_failed && !t->queue_paused && t->queued_count > 0) {
                    mcode_str next_msg;
                    mcode_image_list next_imgs;
                    mcode_str_init(&next_msg);
                    mcode_image_list_init(&next_imgs);
                    if (mcode_thread_queue_pop_front_ex(t, &next_msg, &next_imgs) &&
                        (!serve_str_is_blank(mcode_str_cstr(&next_msg)) || next_imgs.count > 0)) {
                        char err[128] = "";
                        if (!serve_start_turn(s, t, mcode_str_cstr(&next_msg),
                                              (const char *const *)next_imgs.items,
                                              next_imgs.count, false, err, sizeof err)) {
                            mcode_thread_queue_push_front_ex(t, mcode_str_cstr(&next_msg),
                                                             (const char *const *)next_imgs.items,
                                                             next_imgs.count);
                            t->queue_paused = true;
                        }
                    }
                    mcode_str_free(&next_msg);
                    mcode_image_list_free(&next_imgs);
                } else if ((was_stopped || last_failed) && t->queued_count > 0) {
                    t->queue_paused = true;
                }
                serve_save_store(s, true);
            } else if (changed) {
                t->turns_dirty = true;
                s->store_dirty = true;
            }

            if (changed) {
                t->remote_stream_dirty = true;
            }
            if (!is_connected) {
                t->remote_stream_dirty = false;
            } else if (urgent) {
                serve_send_thread_snapshot(s, t, "*", NULL);
                serve_send_state(s, "*", NULL);
                t->remote_stream_dirty = false;
                s->last_stream_push_mono = now;
            } else if (t->remote_stream_dirty) {
                double iv = serve_stream_push_interval(s->last_stream_bytes, s->last_stream_send_dur);
                if ((now - s->last_stream_push_mono) >= iv) {
                    serve_send_thread_snapshot(s, t, "*", NULL);
                    t->remote_stream_dirty = false;
                    s->last_stream_push_mono = now;
                }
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
        int8_t github_auth_res = -1;
        char github_user_res[64] = "";
        mcode_mutex_lock(&s->mu);
        if (s->auth_check_done) {
            memcpy(auth_res, s->auth_check_results, sizeof auth_res);
            github_auth_res = s->auth_check_github_auth;
            snprintf(github_user_res, sizeof github_user_res, "%s", s->auth_check_github_user);
            auth_gen = s->auth_check_result_gen;
            s->auth_check_done = false;
            s->auth_check_running = false;
            auth_ready = true;
        }
        mcode_mutex_unlock(&s->mu);
        if (auth_ready && auth_gen == s->auth_state_gen) {
            bool auth_changed = memcmp(s->cli_auth, auth_res, sizeof auth_res) != 0 ||
                                s->github_auth != github_auth_res ||
                                strcmp(s->github_user, github_user_res) != 0;
            memcpy(s->cli_auth, auth_res, sizeof auth_res);
            s->github_auth = github_auth_res;
            snprintf(s->github_user, sizeof s->github_user, "%s", github_user_res);
            if (auth_changed) serve_send_state(s, "*", NULL);
        }

        if (s->login_proc) {
            char send_url[1024] = "";
            bool exited = false;
            int exit_code = -1;
            mcode_mutex_lock(&s->mu);
            if (s->login_url[0] && !s->login_url_sent) {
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
                yyjson_mut_obj_add_int(pdoc, proot, "agent", (int)s->login_agent);
                yyjson_mut_obj_add_strcpy(pdoc, proot, "url", send_url);
                yyjson_mut_obj_add_bool(pdoc, proot, "needs_code", s->login_agent == APP_AGENT_AGY);
                (void)serve_send_doc(s, pdoc);
                yyjson_mut_doc_free(pdoc);
            }
            if (exited) {
                app_agent_kind ag = s->login_agent;
                char req_to[64];
                snprintf(req_to, sizeof req_to, "%s", s->login_requester);
                serve_stop_login_proc(s);
                bool ok = (exit_code == 0);
                if (ok) {
                    s->cli_auth[ag] = 1;
                    s->auth_state_gen++;
                }
                serve_start_auth_check(s, true);
                yyjson_mut_doc *ddoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *droot = yyjson_mut_obj(ddoc);
                yyjson_mut_doc_set_root(ddoc, droot);
                yyjson_mut_obj_add_str(ddoc, droot, "type", "auth.login_done");
                yyjson_mut_obj_add_strcpy(ddoc, droot, "to", req_to);
                yyjson_mut_obj_add_int(ddoc, droot, "agent", (int)ag);
                yyjson_mut_obj_add_bool(ddoc, droot, "ok", ok);
                char msg[160];
                snprintf(msg, sizeof msg, ok ? "Signed in to %s on %s."
                                             : "Sign-in to %s on %s failed.",
                         mcode_agent_label(ag), s->worker_name);
                yyjson_mut_obj_add_strcpy(ddoc, droot, "message", msg);
                (void)serve_send_doc(s, ddoc);
                yyjson_mut_doc_free(ddoc);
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

        if (s->git_op) {
            bool op_ok = false;
            char op_msg[256] = "";
            if (mcode_git_op_poll(s->git_op, &op_ok, op_msg, sizeof op_msg)) {
                mcode_git_op_kind opk = mcode_git_op_kind_of(s->git_op);
                mcode_git_op_destroy(s->git_op);
                s->git_op = NULL;
                yyjson_mut_doc *odoc = NULL;
                yyjson_mut_val *oroot = serve_ws_doc_begin(
                    &odoc, "git.op_done", s->git_op_requester, s->git_op_req_id,
                    s->git_op_project_id, s->git_op_thread_id);
                yyjson_mut_obj_add_bool(odoc, oroot, "ok", op_ok);
                yyjson_mut_obj_add_str(odoc, oroot, "op", mcode_remote_git_op_name(opk));
                if (op_ok) {
                    yyjson_mut_obj_add_strcpy(odoc, oroot, "message",
                                              op_msg[0] ? op_msg : "Git operation completed.");
                } else {
                    yyjson_mut_obj_add_strcpy(odoc, oroot, "error",
                                              op_msg[0] ? op_msg : "Git operation failed.");
                }
                (void)serve_send_doc(s, odoc);
                yyjson_mut_doc_free(odoc);
            }
        }

        {
            bool pr_ready = false, pr_ok = false, pr_via_api = false;
            char pr_to[64] = "", pr_pid[MCODE_ID_MAX] = "", pr_tid[MCODE_ID_MAX] = "";
            char pr_rid[32] = "", pr_url[1024] = "", pr_err[256] = "";
            mcode_mutex_lock(&s->mu);
            if (s->pr_done) {
                pr_ready = true;
                pr_ok = s->pr_ok;
                pr_via_api = s->pr_created_via_api;
                snprintf(pr_to, sizeof pr_to, "%s", s->pr_requester);
                snprintf(pr_pid, sizeof pr_pid, "%s", s->pr_project_id);
                snprintf(pr_tid, sizeof pr_tid, "%s", s->pr_thread_id);
                snprintf(pr_rid, sizeof pr_rid, "%s", s->pr_req_id);
                snprintf(pr_url, sizeof pr_url, "%s", s->pr_url);
                snprintf(pr_err, sizeof pr_err, "%s", s->pr_err);
                s->pr_done = false;
                s->pr_running = false;
            }
            mcode_mutex_unlock(&s->mu);
            if (pr_ready) {
                yyjson_mut_doc *pdoc = NULL;
                yyjson_mut_val *proot = serve_ws_doc_begin(
                    &pdoc, "git.create_pr_result", pr_to, pr_rid, pr_pid, pr_tid);
                yyjson_mut_obj_add_bool(pdoc, proot, "ok", pr_ok);
                yyjson_mut_obj_add_bool(pdoc, proot, "created_via_api", pr_via_api);
                if (pr_url[0]) yyjson_mut_obj_add_strcpy(pdoc, proot, "url", pr_url);
                if (!pr_ok) {
                    yyjson_mut_obj_add_strcpy(pdoc, proot, "error",
                                              pr_err[0] ? pr_err : "Could not create PR.");
                }
                (void)serve_send_doc(s, pdoc);
                yyjson_mut_doc_free(pdoc);
            }
        }

        /* 4. Poll active remote terminal PTYs */
        for (int i = 0; i < MCODE_SERVE_MAX_TERMS; ++i) {
            serve_term_slot *slot = &s->terms[i];
            if (!slot->active || !slot->session) continue;
            (void)cui_vterm_poll(slot->session);
            if (slot->exited_sent) {
                serve_term_destroy_slot(slot);
            }
        }

        /* 5. Daily Mcode self-update check and idle restart */
        if (serve_poll_app_updater(s, now)) {
            break;
        }

        serve_save_store(s, false);
        const char *busy = serve_busy_reason(s);
        int terms_open = 0;
        for (int i = 0; i < MCODE_SERVE_MAX_TERMS; ++i) {
            if (s->terms[i].active) terms_open++;
        }
        mcode_mutex_lock(&s->mu);
        s->busy_reason = busy;
        s->active_term_count = terms_open;
        if (!s->stop && !s->work_wake && !s->inbox_head) {
            mcode_cond_timedwait_ms(&s->work_cv, &s->mu, 25);
        }
        s->work_wake = false;
        mcode_mutex_unlock(&s->mu);
    }

    serve_term_close_all(s);
    if (s->git_op) {
        mcode_git_op_stop(s->git_op);
        mcode_git_op_destroy_timeout(s->git_op, 1000);
        s->git_op = NULL;
    }
    serve_stop_clone_proc(s);
    serve_stop_login_proc(s);
    mcode_cli_updates_begin_shutdown(&s->cli_updates);

    /* Clean shutdown: drain pending agent events, stop all running agents, and save DB */
    for (int i = 0; i < s->store.thread_count; ++i) {
        mcode_thread *t = &s->store.threads[i];
        if (t->active_run) {
            bool ignored = false;
            (void)mcode_agent_poll(t->active_run, t, &s->usage, &s->commands, &ignored);
            mcode_agent_stop(t->active_run);
        }
    }
    for (int i = 0; i < s->store.thread_count; ++i) {
        mcode_thread *t = &s->store.threads[i];
        if (t->active_run) {
            bool ignored = false;
            (void)mcode_agent_poll(t->active_run, t, &s->usage, &s->commands, &ignored);
            mcode_agent_destroy_timeout(t->active_run, 1500);
            t->active_run = NULL;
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
    if (out) {
        out->verbose = true;
        out->relaunch_argc = argc;
        out->relaunch_argv = argv;
    }

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--serve") == 0) {
            continue;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            if (out_help) *out_help = true;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            if (out) out->verbose = false;
        } else if (strcmp(argv[i], "--no-auto-update") == 0) {
            if (out) out->skip_update_check = true;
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
    s->github_auth = s->settings.mcode.github_token[0] ? 1 : 0;
    if (s->settings.mcode.github_token[0]) {
        mcode_git_set_github_token(s->settings.mcode.github_token);
    }
    mcode_str_init(&s->login_buf);
    mcode_model_catalog_init(&s->models);
    mcode_command_catalog_init(&s->commands);
    mcode_usage_tracker_init(&s->usage);

    mcode_mutex_init(&s->mu);
    mcode_cond_init(&s->work_cv);

    if (!s->opts.skip_update_check && app_updater_configured() && app_updater_can_self_update()) {
        s->app_updater = app_updater_create(APP_GITHUB_REPO, APP_VERSION);
        if (s->app_updater) {
            serve_build_update_stamp_path(s, s->update_stamp_path, sizeof s->update_stamp_path);
            s->last_app_update_check_epoch = serve_read_update_stamp(s->update_stamp_path);
            s->next_app_update_retry_mono = mcode_now_mono() + 5.0;
        }
    }

    if (!mcode_thread_create(&s->work_thread, serve_work_thread_fn, s)) {
        if (err && err_cap) snprintf(err, err_cap, "Failed to start worker thread.");
        if (s->app_updater) app_updater_destroy(s->app_updater);
        mcode_cond_destroy(&s->work_cv);
        mcode_mutex_destroy(&s->mu);
        mcode_store_free(&s->store);
        free(s);
        return NULL;
    }
    s->work_started = true;

    if (!mcode_thread_create(&s->net_thread, serve_net_thread_fn, s)) {
        mcode_mutex_lock(&s->mu);
        s->stop = true;
        s->work_wake = true;
        mcode_cond_broadcast(&s->work_cv);
        mcode_mutex_unlock(&s->mu);
        mcode_thread_join(s->work_thread);
        if (s->app_updater) app_updater_destroy(s->app_updater);
        mcode_cond_destroy(&s->work_cv);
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

const char *mcode_serve_update_busy_reason(const mcode_serve *srv) {
    if (!srv) return NULL;
    mcode_serve *s = (mcode_serve *)srv;
    mcode_mutex_lock(&s->mu);
    const char *reason = s->busy_reason;
    mcode_mutex_unlock(&s->mu);
    return reason;
}

int mcode_serve_active_term_count(const mcode_serve *srv) {
    if (!srv) return 0;
    mcode_serve *s = (mcode_serve *)srv;
    mcode_mutex_lock(&s->mu);
    int n = s->active_term_count;
    mcode_mutex_unlock(&s->mu);
    return n;
}

void mcode_serve_stop(mcode_serve *s) {
    if (!s) return;
    mcode_mutex_lock(&s->mu);
    s->stop = true;
    s->work_wake = true;
    mcode_cond_broadcast(&s->work_cv);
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
    if (s->pr_thread_joinable) {
        mcode_thread_join(s->pr_thread);
        s->pr_thread_joinable = false;
    }
    if (s->app_updater) {
        app_updater_destroy(s->app_updater);
        s->app_updater = NULL;
    }

    serve_msg *m = inbox_pop_all(s);
    while (m) {
        serve_msg *next = m->next;
        free(m->json);
        free(m);
        m = next;
    }

    serve_uploads_clear_all(s);
    mcode_str_free(&s->login_buf);
    mcode_cli_updates_free(&s->cli_updates);
    mcode_command_catalog_free(&s->commands);
    mcode_model_catalog_free(&s->models);
    mcode_usage_tracker_free(&s->usage);
    mcode_store_free(&s->store);
    mcode_cond_destroy(&s->work_cv);
    mcode_mutex_destroy(&s->mu);
    memset(s->opts.auth_key, 0, sizeof s->opts.auth_key);
    free(s);
}

static bool serve_wants_relaunch(mcode_serve *s, char *out_path, size_t cap) {
    if (!s) return false;
    mcode_mutex_lock(&s->mu);
    bool pending = s->update_relaunch_pending;
    if (pending && out_path && cap > 0) {
        snprintf(out_path, cap, "%s", s->update_relaunch_path);
    }
    mcode_mutex_unlock(&s->mu);
    return pending;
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

    while (!g_cli_stop && !serve_wants_relaunch(srv, NULL, 0)) {
        serve_sleep_ms(100);
    }

    char relaunch_path[4096] = "";
    bool do_relaunch = !g_cli_stop &&
                       serve_wants_relaunch(srv, relaunch_path, sizeof relaunch_path);

    fprintf(stderr, "[mcode-serve] %s\n",
            do_relaunch ? "restarting after update..." : "shutting down...");
    fflush(stderr);
    mcode_serve_stop(srv);

    if (do_relaunch && relaunch_path[0]) {
        if (!app_updater_relaunch_argv(relaunch_path, opts->relaunch_argc, opts->relaunch_argv)) {
            fprintf(stderr, "[mcode-serve] relaunch failed; exiting for service manager restart.\n");
            fflush(stderr);
            return 1;
        }
    }
    return 0;
}
