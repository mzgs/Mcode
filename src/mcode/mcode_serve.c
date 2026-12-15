#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_serve.h"
#include "app_chrome.h"
#include "app_log.h"
#include "mcode_agent.h"
#include "mcode_git.h"
#include "mcode_net.h"
#include "mcode_remote_proto.h"
#include "mcode_store.h"
#include "mcode_thread.h"
#include "settings.h"
#include <yyjson.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static void serve_send_state(mcode_serve *s, const char *to, const char *req_id) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "state.snapshot");
    yyjson_mut_obj_add_strcpy(doc, root, "to", (to && to[0]) ? to : "*");
    if (req_id && req_id[0]) yyjson_mut_obj_add_strcpy(doc, root, "req_id", req_id);

    yyjson_mut_val *wk = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, wk, "id", s->worker_id);
    yyjson_mut_obj_add_strcpy(doc, wk, "name", s->worker_name);
    yyjson_mut_obj_add_str(doc, wk, "os", mcode_remote_os_tag());
    yyjson_mut_obj_add_strcpy(doc, wk, "hostname", s->hostname);
    yyjson_mut_val *clis = yyjson_mut_arr(doc);
    for (int i = 0; i < APP_AGENT_COUNT; ++i) {
        yyjson_mut_arr_add_bool(doc, clis, s->cli_status.available[i]);
    }
    yyjson_mut_obj_add_val(doc, wk, "clis", clis);
    char def_dir[MCODE_PATH_MAX] = "";
    mcode_git_default_projects_dir(def_dir, sizeof def_dir);
    yyjson_mut_obj_add_strcpy(doc, wk, "default_project_dir", def_dir);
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
        serve_send_state(s, from, req_id);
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
    } else if (strcmp(type, "thread.create") == 0) {
        const char *pid = jstr_or(root, "project_id", "");
        const char *title = jstr_or(root, "title", "New thread");
        const char *model = jstr_or(root, "model", "");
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
                s->store_dirty = true;
                serve_save_store(s, true);
                serve_send_state(s, "*", NULL);
                serve_send_thread_snapshot(s, t, from, req_id);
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

        serve_save_store(s, false);
        serve_sleep_ms(25);
    }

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

    serve_msg *m = inbox_pop_all(s);
    while (m) {
        serve_msg *next = m->next;
        free(m->json);
        free(m);
        m = next;
    }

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
