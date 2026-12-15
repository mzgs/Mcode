#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_remote.h"
#include "mcode_net.h"
#include "mcode_proc.h"
#include "mcode_remote_proto.h"
#include "mcode_thread.h"
#include <yyjson.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
static void rem_sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <time.h>
static void rem_sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

typedef struct rem_msg {
    char *json;
    size_t len;
    struct rem_msg *next;
} rem_msg;

struct mcode_remote_client {
    mcode_mutex mu;
    bool enabled;
    char relay_url[256];
    char auth_key[128];
    char client_name[96];

    bool thread_started;
    bool stop;
    uint64_t reconnect_gen;

    mcode_remote_status status;
    char last_error[192];
    mcode_conn conn;
    bool conn_active;

    rem_msg *inbox_head;
    rem_msg *inbox_tail;

    mcode_thread_handle net_thread;

    /* UI-thread-owned worker list & pending create-thread selection */
    mcode_remote_worker workers[MCODE_MAX_REMOTE_WORKERS];
    int worker_count;
    uint64_t req_seq;
    char pending_select_req[32];
    char pending_draft_id[MCODE_ID_MAX];
    char *pending_prompt;
    mcode_remote_auth_prompt auth_prompt;
    mcode_remote_clone_state clone;
    bool has_notice;
    char notice_msg[256];
    cui_tone notice_tone;
};

static void inbox_push(mcode_remote_client *rc, char *json, size_t len) {
    rem_msg *m = (rem_msg *)malloc(sizeof *m);
    if (!m) { free(json); return; }
    m->json = json;
    m->len = len;
    m->next = NULL;
    mcode_mutex_lock(&rc->mu);
    if (rc->inbox_tail) rc->inbox_tail->next = m;
    else rc->inbox_head = m;
    rc->inbox_tail = m;
    mcode_mutex_unlock(&rc->mu);
}

static rem_msg *inbox_pop_all(mcode_remote_client *rc) {
    mcode_mutex_lock(&rc->mu);
    rem_msg *h = rc->inbox_head;
    rc->inbox_head = NULL;
    rc->inbox_tail = NULL;
    mcode_mutex_unlock(&rc->mu);
    return h;
}

static bool send_doc(mcode_remote_client *rc, yyjson_mut_doc *doc) {
    size_t len = 0;
    char *wire = yyjson_mut_write(doc, 0, &len);
    if (!wire) return false;
    bool ok = false;
    mcode_mutex_lock(&rc->mu);
    if (rc->conn_active && rc->status == MCODE_REMOTE_CONNECTED) {
        ok = mcode_conn_send(&rc->conn, wire, len);
    }
    mcode_mutex_unlock(&rc->mu);
    free(wire);
    return ok;
}

static void *remote_net_thread_fn(void *arg) {
    mcode_remote_client *rc = (mcode_remote_client *)arg;
    int backoff_ms = 1000;
    uint64_t seen_gen = 0;

    for (;;) {
        mcode_mutex_lock(&rc->mu);
        bool stopping = rc->stop;
        bool enabled = rc->enabled;
        char url[256];
        char key[128];
        snprintf(url, sizeof url, "%s", rc->relay_url);
        snprintf(key, sizeof key, "%s", rc->auth_key);
        seen_gen = rc->reconnect_gen;
        if (!enabled || !url[0] || !key[0]) {
            rc->status = MCODE_REMOTE_OFF;
            rc->last_error[0] = '\0';
        }
        mcode_mutex_unlock(&rc->mu);

        if (stopping) break;
        if (!enabled || !url[0] || !key[0]) {
            rem_sleep_ms(120);
            backoff_ms = 1000;
            continue;
        }

        char host[256] = "";
        int port = MCODE_RELAY_DEFAULT_PORT;
        if (!mcode_net_parse_addr(url, host, sizeof host, &port)) {
            mcode_mutex_lock(&rc->mu);
            rc->status = MCODE_REMOTE_ERROR;
            snprintf(rc->last_error, sizeof rc->last_error, "Invalid relay address (expected host:port).");
            mcode_mutex_unlock(&rc->mu);
            rem_sleep_ms(500);
            continue;
        }

        mcode_mutex_lock(&rc->mu);
        rc->status = MCODE_REMOTE_CONNECTING;
        rc->last_error[0] = '\0';
        mcode_mutex_unlock(&rc->mu);

        char err[192] = "";
        mcode_sock fd = mcode_net_connect(host, port, 5000, err, sizeof err);
        if (fd == MCODE_SOCK_INVALID) {
            mcode_mutex_lock(&rc->mu);
            rc->status = MCODE_REMOTE_ERROR;
            snprintf(rc->last_error, sizeof rc->last_error, "%s", err[0] ? err : "Could not connect.");
            mcode_mutex_unlock(&rc->mu);
            for (int w = 0; w < backoff_ms; w += 100) {
                mcode_mutex_lock(&rc->mu);
                bool wake = rc->stop || rc->reconnect_gen != seen_gen || !rc->enabled;
                mcode_mutex_unlock(&rc->mu);
                if (wake) break;
                rem_sleep_ms(100);
            }
            if (backoff_ms < 10000) backoff_ms *= 2;
            continue;
        }

        mcode_conn c;
        if (!mcode_conn_handshake_client(fd, key, 5000, &c, err, sizeof err)) {
            mcode_mutex_lock(&rc->mu);
            rc->status = MCODE_REMOTE_ERROR;
            snprintf(rc->last_error, sizeof rc->last_error, "%s", err[0] ? err : "Authentication failed.");
            mcode_mutex_unlock(&rc->mu);
            for (int w = 0; w < backoff_ms; w += 100) {
                mcode_mutex_lock(&rc->mu);
                bool wake = rc->stop || rc->reconnect_gen != seen_gen || !rc->enabled;
                mcode_mutex_unlock(&rc->mu);
                if (wake) break;
                rem_sleep_ms(100);
            }
            if (backoff_ms < 10000) backoff_ms *= 2;
            continue;
        }

        yyjson_mut_doc *hdoc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *hroot = yyjson_mut_obj(hdoc);
        yyjson_mut_doc_set_root(hdoc, hroot);
        yyjson_mut_obj_add_str(hdoc, hroot, "type", "hello");
        yyjson_mut_obj_add_str(hdoc, hroot, "role", "client");
        yyjson_mut_obj_add_strcpy(hdoc, hroot, "name", rc->client_name);
        yyjson_mut_obj_add_str(hdoc, hroot, "os", mcode_remote_os_tag());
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
        mcode_mutex_lock(&rc->mu);
        rc->conn = c;
        rc->conn_active = true;
        rc->status = MCODE_REMOTE_CONNECTED;
        rc->last_error[0] = '\0';
        mcode_mutex_unlock(&rc->mu);

        int idle_ms = 0;
        for (;;) {
            mcode_mutex_lock(&rc->mu);
            bool abort_loop = rc->stop || rc->reconnect_gen != seen_gen || !rc->enabled;
            mcode_mutex_unlock(&rc->mu);
            if (abort_loop) break;

            char *buf = NULL;
            size_t len = 0;
            int r = mcode_conn_recv(&rc->conn, 200, &buf, &len);
            if (r == 0) {
                idle_ms += 200;
                if (idle_ms >= 20000) {
                    static const char ping_msg[] = "{\"type\":\"ping\"}";
                    if (!mcode_conn_send(&rc->conn, ping_msg, sizeof(ping_msg) - 1)) break;
                    idle_ms = 0;
                }
                continue;
            }
            if (r < 0 || !buf) break;
            idle_ms = 0;

            if (len < 64 && strstr(buf, "\"ping\"")) {
                static const char pong_msg[] = "{\"type\":\"pong\"}";
                (void)mcode_conn_send(&rc->conn, pong_msg, sizeof(pong_msg) - 1);
                free(buf);
                continue;
            }
            if (len < 64 && strstr(buf, "\"pong\"")) {
                free(buf);
                continue;
            }
            inbox_push(rc, buf, len);
        }

        mcode_mutex_lock(&rc->mu);
        rc->conn_active = false;
        mcode_conn_destroy(&rc->conn);
        if (rc->enabled && !rc->stop) {
            rc->status = MCODE_REMOTE_CONNECTING;
        } else {
            rc->status = MCODE_REMOTE_OFF;
        }
        mcode_mutex_unlock(&rc->mu);

        /* Notify UI thread that connection dropped so stale online flags clear cleanly */
        char *disc = strdup("{\"type\":\"_disconnected\"}");
        if (disc) inbox_push(rc, disc, strlen(disc));
    }
    return NULL;
}

mcode_remote_client *mcode_remote_create(void) {
    mcode_remote_client *rc = (mcode_remote_client *)calloc(1, sizeof *rc);
    if (!rc) return NULL;
    mcode_mutex_init(&rc->mu);
    mcode_remote_hostname(rc->client_name, sizeof rc->client_name);
    if (mcode_thread_create(&rc->net_thread, remote_net_thread_fn, rc)) {
        rc->thread_started = true;
    }
    return rc;
}

void mcode_remote_destroy(mcode_remote_client *rc) {
    if (!rc) return;
    mcode_mutex_lock(&rc->mu);
    rc->stop = true;
    if (rc->conn_active) mcode_conn_abort(&rc->conn);
    mcode_mutex_unlock(&rc->mu);

    if (rc->thread_started) {
        mcode_thread_join(rc->net_thread);
        rc->thread_started = false;
    }
    rem_msg *m = inbox_pop_all(rc);
    while (m) {
        rem_msg *next = m->next;
        free(m->json);
        free(m);
        m = next;
    }
    mcode_mutex_destroy(&rc->mu);
    free(rc->pending_prompt);
    rc->pending_prompt = NULL;
    memset(rc->auth_key, 0, sizeof rc->auth_key);
    free(rc);
}

void mcode_remote_configure(mcode_remote_client *rc, bool enabled,
                            const char *relay_url, const char *auth_key) {
    if (!rc) return;
    const char *u = relay_url ? relay_url : "";
    const char *k = auth_key ? auth_key : "";
    mcode_mutex_lock(&rc->mu);
    bool changed = (rc->enabled != enabled) ||
                   (strcmp(rc->relay_url, u) != 0) ||
                   (strcmp(rc->auth_key, k) != 0);
    if (changed) {
        rc->enabled = enabled;
        snprintf(rc->relay_url, sizeof rc->relay_url, "%s", u);
        snprintf(rc->auth_key, sizeof rc->auth_key, "%s", k);
        rc->reconnect_gen++;
        if (rc->conn_active) mcode_conn_abort(&rc->conn);
    }
    mcode_mutex_unlock(&rc->mu);
}

void mcode_remote_reconnect(mcode_remote_client *rc) {
    if (!rc) return;
    mcode_mutex_lock(&rc->mu);
    rc->reconnect_gen++;
    if (rc->conn_active) mcode_conn_abort(&rc->conn);
    mcode_mutex_unlock(&rc->mu);
}

mcode_remote_status mcode_remote_get_status(const mcode_remote_client *rc,
                                            char *err_out, size_t err_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    if (!rc) return MCODE_REMOTE_OFF;
    mcode_remote_client *m = (mcode_remote_client *)rc;
    mcode_mutex_lock(&m->mu);
    mcode_remote_status st = m->status;
    if (err_out && err_cap) snprintf(err_out, err_cap, "%s", m->last_error);
    mcode_mutex_unlock(&m->mu);
    return st;
}

int mcode_remote_worker_count(const mcode_remote_client *rc) {
    return rc ? rc->worker_count : 0;
}

const mcode_remote_worker *mcode_remote_worker_at(const mcode_remote_client *rc, int idx) {
    if (!rc || idx < 0 || idx >= rc->worker_count) return NULL;
    return &rc->workers[idx];
}

const mcode_remote_worker *mcode_remote_find_worker(const mcode_remote_client *rc,
                                                    const char *worker_id) {
    if (!rc || !worker_id || !worker_id[0]) return NULL;
    for (int i = 0; i < rc->worker_count; ++i) {
        if (strcmp(rc->workers[i].id, worker_id) == 0) return &rc->workers[i];
    }
    return NULL;
}

static mcode_remote_worker *find_worker_mut(mcode_remote_client *rc, const char *worker_id) {
    if (!rc || !worker_id || !worker_id[0]) return NULL;
    for (int i = 0; i < rc->worker_count; ++i) {
        if (strcmp(rc->workers[i].id, worker_id) == 0) return &rc->workers[i];
    }
    return NULL;
}

static void request_worker_state(mcode_remote_client *rc, const char *worker_id) {
    if (!rc || !worker_id || !worker_id[0]) return;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "state.get");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    (void)send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
}

static void remove_worker_mirrors(mcode_store *store, const char *worker_id) {
    if (!store) return;
    for (int i = store->thread_count - 1; i >= 0; --i) {
        const mcode_thread *t = &store->threads[i];
        if (!mcode_thread_is_remote(t)) continue;
        if (!worker_id || strcmp(t->remote_worker_id, worker_id) == 0) {
            mcode_store_remove_thread(store, t->id);
        }
    }
    for (int i = store->project_count - 1; i >= 0; --i) {
        const mcode_project *p = &store->projects[i];
        if (!mcode_project_is_remote(p)) continue;
        if (!worker_id || strcmp(p->remote_worker_id, worker_id) == 0) {
            mcode_store_remove_project(store, p->id);
        }
    }
}

static mcode_project *upsert_remote_project(mcode_store *store, yyjson_val *pobj,
                                            const char *worker_id, const char *worker_name) {
    yyjson_val *idv = yyjson_obj_get(pobj, "id");
    if (!yyjson_is_str(idv)) return NULL;
    char local_id[MCODE_ID_MAX];
    mcode_remote_make_local_id(worker_id, yyjson_get_str(idv), local_id, sizeof local_id);

    mcode_project *existing = mcode_store_find_project(store, local_id);
    if (existing) {
        bool collapsed = existing->collapsed;
        mcode_remote_apply_project(existing, pobj, worker_id, worker_name);
        existing->collapsed = collapsed;
        store->revision++;
        return existing;
    }

    if (store->project_count >= store->project_cap) {
        int new_cap = store->project_cap ? store->project_cap * 2 : 8;
        mcode_project *grown = (mcode_project *)realloc(store->projects, (size_t)new_cap * sizeof *grown);
        if (!grown) return NULL;
        store->projects = grown;
        store->project_cap = new_cap;
    }
    mcode_project *p = &store->projects[store->project_count++];
    memset(p, 0, sizeof *p);
    mcode_remote_apply_project(p, pobj, worker_id, worker_name);
    store->revision++;
    return p;
}

static mcode_thread *upsert_remote_thread(mcode_store *store, yyjson_val *tobj,
                                          const char *worker_id, const char *worker_name,
                                          bool full_snapshot) {
    yyjson_val *idv = yyjson_obj_get(tobj, "id");
    if (!yyjson_is_str(idv)) return NULL;
    char local_id[MCODE_ID_MAX];
    mcode_remote_make_local_id(worker_id, yyjson_get_str(idv), local_id, sizeof local_id);

    mcode_thread *existing = mcode_store_find_thread(store, local_id);
    if (!existing) {
        if (store->thread_count >= store->thread_cap) {
            int new_cap = store->thread_cap ? store->thread_cap * 2 : 16;
            mcode_thread *grown = (mcode_thread *)realloc(store->threads, (size_t)new_cap * sizeof *grown);
            if (!grown) return NULL;
            store->threads = grown;
            store->thread_cap = new_cap;
        }
        existing = &store->threads[store->thread_count++];
        memset(existing, 0, sizeof *existing);
        existing->selected_diff_file = -1;
        existing->position = store->next_thread_pos++;
    }

    bool was_running = existing->remote_running;
    int prev_turns = existing->turn_count;
    if (full_snapshot) {
        mcode_remote_apply_thread_full(existing, tobj, worker_id, worker_name);
        if (strcmp(store->selected_thread_id, existing->id) == 0 &&
            (existing->scroll_at_bottom || !existing->has_scroll_y)) {
            existing->scroll_to_bottom_frames = 2;
        }
        if (was_running && !existing->remote_running &&
            strcmp(store->selected_thread_id, existing->id) != 0) {
            existing->has_unread = true;
        }
    } else {
        mcode_remote_apply_thread_header(existing, tobj, worker_id, worker_name);
        if (prev_turns == 0 && !existing->remote_hydrated) {
            existing->turns_loaded = false;
        }
        /* Keep sidebar approval/question glyph accurate even before full snapshot arrives */
        yyjson_val *na = yyjson_obj_get(tobj, "needs_approval");
        if (yyjson_is_bool(na) && !yyjson_get_bool(na)) {
            existing->pending_approval.active = false;
        }
        yyjson_val *nq = yyjson_obj_get(tobj, "needs_question");
        if (yyjson_is_bool(nq) && !yyjson_get_bool(nq)) {
            existing->pending_question.active = false;
        }
    }
    store->revision++;
    return existing;
}

static const char *jstr_or(yyjson_val *o, const char *k, const char *def) {
    yyjson_val *v = yyjson_obj_get(o, k);
    return yyjson_is_str(v) ? yyjson_get_str(v) : def;
}

bool mcode_remote_poll(mcode_remote_client *rc, mcode_store *store,
                       char *err_out, size_t err_cap,
                       char *select_thread_out, size_t select_thread_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    if (select_thread_out && select_thread_cap) select_thread_out[0] = '\0';
    if (!rc || !store) return false;

    rem_msg *msgs = inbox_pop_all(rc);
    if (!msgs) return false;

    bool changed = false;
    while (msgs) {
        rem_msg *next = msgs->next;
        yyjson_doc *doc = yyjson_read(msgs->json, msgs->len, 0);
        free(msgs->json);
        free(msgs);
        msgs = next;
        if (!doc) continue;

        yyjson_val *root = yyjson_doc_get_root(doc);
        const char *type = jstr_or(root, "type", "");
        const char *from = jstr_or(root, "from", "");
        const char *req_id = jstr_or(root, "req_id", "");

        if (strcmp(type, "_disconnected") == 0) {
            rc->pending_select_req[0] = '\0';
            rc->pending_draft_id[0] = '\0';
            free(rc->pending_prompt);
            rc->pending_prompt = NULL;
            if (rc->worker_count > 0) {
                remove_worker_mirrors(store, NULL);
                rc->worker_count = 0;
                changed = true;
            }
        } else if (strcmp(type, "workers") == 0) {
            yyjson_val *arr = yyjson_obj_get(root, "workers");
            bool seen[MCODE_MAX_REMOTE_WORKERS] = {0};
            if (yyjson_is_arr(arr)) {
                size_t i = 0, max = 0;
                yyjson_val *wv = NULL;
                yyjson_arr_foreach(arr, i, max, wv) {
                    if (!yyjson_is_obj(wv)) continue;
                    const char *wid = jstr_or(wv, "id", "");
                    if (!wid[0]) continue;
                    mcode_remote_worker *w = find_worker_mut(rc, wid);
                    bool is_new = false;
                    if (!w) {
                        if (rc->worker_count >= MCODE_MAX_REMOTE_WORKERS) continue;
                        w = &rc->workers[rc->worker_count++];
                        memset(w, 0, sizeof *w);
                        for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) w->cli_auth[ci] = -1;
                        is_new = true;
                    }
                    snprintf(w->id, sizeof w->id, "%s", wid);
                    snprintf(w->name, sizeof w->name, "%s", jstr_or(wv, "name", wid));
                    snprintf(w->os, sizeof w->os, "%s", jstr_or(wv, "os", ""));
                    snprintf(w->hostname, sizeof w->hostname, "%s", jstr_or(wv, "hostname", ""));
                    w->online = true;
                    int widx = (int)(w - rc->workers);
                    if (widx >= 0 && widx < MCODE_MAX_REMOTE_WORKERS) seen[widx] = true;
                    if (is_new || !w->state_synced) {
                        request_worker_state(rc, w->id);
                    }
                }
            }
            /* Remove workers that went offline */
            for (int i = rc->worker_count - 1; i >= 0; --i) {
                if (!seen[i]) {
                    const char *off_id = rc->workers[i].id;
                    if (rc->clone.active && strcmp(rc->clone.worker_id, off_id) == 0) {
                        rc->clone.active = false;
                        rc->clone.done = true;
                        rc->clone.ok = false;
                        snprintf(rc->clone.error, sizeof rc->clone.error,
                                 "Remote machine disconnected during clone.");
                    }
                    if (rc->auth_prompt.active && strcmp(rc->auth_prompt.worker_id, off_id) == 0) {
                        rc->auth_prompt.active = false;
                    }
                    remove_worker_mirrors(store, off_id);
                    if (i + 1 < rc->worker_count) {
                        memmove(&rc->workers[i], &rc->workers[i + 1],
                                (size_t)(rc->worker_count - i - 1) * sizeof rc->workers[0]);
                    }
                    rc->worker_count--;
                }
            }
            changed = true;
        } else if (strcmp(type, "state.snapshot") == 0 && from[0]) {
            mcode_remote_worker *w = find_worker_mut(rc, from);
            if (!w && rc->worker_count < MCODE_MAX_REMOTE_WORKERS) {
                w = &rc->workers[rc->worker_count++];
                memset(w, 0, sizeof *w);
                snprintf(w->id, sizeof w->id, "%s", from);
                w->online = true;
            }
            if (w) {
                yyjson_val *wo = yyjson_obj_get(root, "worker");
                if (yyjson_is_obj(wo)) {
                    snprintf(w->name, sizeof w->name, "%s", jstr_or(wo, "name", w->id));
                    snprintf(w->os, sizeof w->os, "%s", jstr_or(wo, "os", w->os));
                    snprintf(w->hostname, sizeof w->hostname, "%s", jstr_or(wo, "hostname", w->hostname));
                    snprintf(w->default_project_dir, sizeof w->default_project_dir, "%s",
                             jstr_or(wo, "default_project_dir", ""));
                    yyjson_val *ghi = yyjson_obj_get(wo, "gh_installed");
                    w->gh_installed = yyjson_is_bool(ghi) ? yyjson_get_bool(ghi) : false;
                    yyjson_val *ghing = yyjson_obj_get(wo, "gh_installing");
                    w->gh_installing = yyjson_is_bool(ghing) ? yyjson_get_bool(ghing) : false;
                    yyjson_val *gha = yyjson_obj_get(wo, "gh_auth");
                    w->gh_auth = yyjson_is_int(gha) ? (int8_t)yyjson_get_int(gha) : -1;
                    snprintf(w->gh_user, sizeof w->gh_user, "%s", jstr_or(wo, "gh_user", ""));
                    yyjson_val *clis = yyjson_obj_get(wo, "clis");
                    if (yyjson_is_arr(clis)) {
                        for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) {
                            yyjson_val *cv = yyjson_arr_get(clis, (size_t)ci);
                            w->clis[ci] = yyjson_is_bool(cv) ? yyjson_get_bool(cv) : false;
                        }
                    }
                    yyjson_val *cli_inst = yyjson_obj_get(wo, "cli_installing");
                    if (yyjson_is_arr(cli_inst)) {
                        for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) {
                            yyjson_val *iv = yyjson_arr_get(cli_inst, (size_t)ci);
                            w->cli_installing[ci] = yyjson_is_bool(iv) ? yyjson_get_bool(iv) : false;
                        }
                    }
                    yyjson_val *cli_upd = yyjson_obj_get(wo, "cli_updating");
                    if (yyjson_is_arr(cli_upd)) {
                        for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) {
                            yyjson_val *uv = yyjson_arr_get(cli_upd, (size_t)ci);
                            w->cli_updating[ci] = yyjson_is_bool(uv) ? yyjson_get_bool(uv) : false;
                        }
                    }
                    yyjson_val *cli_ua = yyjson_obj_get(wo, "cli_update_available");
                    if (yyjson_is_arr(cli_ua)) {
                        for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) {
                            yyjson_val *uav = yyjson_arr_get(cli_ua, (size_t)ci);
                            w->cli_update_available[ci] = yyjson_is_bool(uav) ? yyjson_get_bool(uav) : false;
                        }
                    }
                    yyjson_val *cli_ver = yyjson_obj_get(wo, "cli_version");
                    if (yyjson_is_arr(cli_ver)) {
                        for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) {
                            yyjson_val *vv = yyjson_arr_get(cli_ver, (size_t)ci);
                            snprintf(w->cli_version[ci], sizeof w->cli_version[ci], "%s",
                                     yyjson_is_str(vv) ? yyjson_get_str(vv) : "");
                        }
                    }
                    yyjson_val *cli_lat = yyjson_obj_get(wo, "cli_latest");
                    if (yyjson_is_arr(cli_lat)) {
                        for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) {
                            yyjson_val *lv = yyjson_arr_get(cli_lat, (size_t)ci);
                            snprintf(w->cli_latest[ci], sizeof w->cli_latest[ci], "%s",
                                     yyjson_is_str(lv) ? yyjson_get_str(lv) : "");
                        }
                    }
                    yyjson_val *cli_auth = yyjson_obj_get(wo, "cli_auth");
                    if (yyjson_is_arr(cli_auth)) {
                        for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) {
                            yyjson_val *av = yyjson_arr_get(cli_auth, (size_t)ci);
                            w->cli_auth[ci] = yyjson_is_int(av) ? (int8_t)yyjson_get_int(av) : -1;
                        }
                    }
                }
                w->state_synced = true;

                /* Track live project/thread IDs to prune removed ones */
                yyjson_val *projs = yyjson_obj_get(root, "projects");
                yyjson_val *thrs = yyjson_obj_get(root, "threads");

                if (yyjson_is_arr(projs)) {
                    size_t i = 0, max = 0;
                    yyjson_val *pv = NULL;
                    yyjson_arr_foreach(projs, i, max, pv) {
                        (void)upsert_remote_project(store, pv, w->id, w->name);
                    }
                    /* Prune projects no longer on worker */
                    for (int pi = store->project_count - 1; pi >= 0; --pi) {
                        const mcode_project *p = &store->projects[pi];
                        if (!mcode_project_is_remote(p) || strcmp(p->remote_worker_id, w->id) != 0) continue;
                        bool found = false;
                        yyjson_arr_foreach(projs, i, max, pv) {
                            if (strcmp(jstr_or(pv, "id", ""), p->remote_project_id) == 0) {
                                found = true;
                                break;
                            }
                        }
                        if (!found) mcode_store_remove_project(store, p->id);
                    }
                }

                if (yyjson_is_arr(thrs)) {
                    size_t i = 0, max = 0;
                    yyjson_val *tv = NULL;
                    yyjson_arr_foreach(thrs, i, max, tv) {
                        mcode_thread *mt = upsert_remote_thread(store, tv, w->id, w->name, false);
                        if (mt && strcmp(store->selected_thread_id, mt->id) == 0 && !mt->remote_hydrated) {
                            mt->remote_hydrating = true;
                            mcode_remote_fetch_thread(rc, w->id, mt->remote_thread_id);
                        }
                    }
                    /* Prune threads no longer on worker (keep unsent local remote drafts while their project exists) */
                    for (int ti = store->thread_count - 1; ti >= 0; --ti) {
                        const mcode_thread *t = &store->threads[ti];
                        if (!mcode_thread_is_remote(t) || strcmp(t->remote_worker_id, w->id) != 0) continue;
                        if (t->is_draft) {
                            if (mcode_store_find_project(store, t->project_id)) continue;
                            mcode_store_remove_thread(store, t->id);
                            continue;
                        }
                        bool found = false;
                        yyjson_arr_foreach(thrs, i, max, tv) {
                            if (strcmp(jstr_or(tv, "id", ""), t->remote_thread_id) == 0) {
                                found = true;
                                break;
                            }
                        }
                        if (!found) mcode_store_remove_thread(store, t->id);
                    }
                }
                changed = true;
            }
        } else if (strcmp(type, "thread.snapshot") == 0 && from[0]) {
            const mcode_remote_worker *w = mcode_remote_find_worker(rc, from);
            const char *wname = w ? w->name : from;
            yyjson_val *tobj = yyjson_obj_get(root, "thread");
            if (yyjson_is_obj(tobj)) {
                mcode_thread *mt = upsert_remote_thread(store, tobj, from, wname, true);
                if (mt && req_id[0] && strcmp(req_id, rc->pending_select_req) == 0) {
                    /* Fallback for older workers that ignore `prompt` on `thread.create`. */
                    if (rc->pending_prompt && rc->pending_prompt[0] &&
                        mt->turn_count == 0 && !mt->remote_running) {
                        if (mcode_remote_start_turn(rc, mt, rc->pending_prompt)) {
                            mt->remote_running = true;
                            snprintf(mt->status_text, sizeof mt->status_text, "Starting on %s...",
                                     mt->remote_worker_name[0] ? mt->remote_worker_name : "remote host");
                        }
                    }
                    bool should_select = !rc->pending_draft_id[0] ||
                                         strcmp(store->selected_thread_id, rc->pending_draft_id) == 0;
                    if (should_select && select_thread_out && select_thread_cap) {
                        snprintf(select_thread_out, select_thread_cap, "%s", mt->id);
                    }
                    rc->pending_select_req[0] = '\0';
                    rc->pending_draft_id[0] = '\0';
                    free(rc->pending_prompt);
                    rc->pending_prompt = NULL;
                }
                changed = true;
            }
        } else if (strcmp(type, "notice") == 0) {
            const char *msg = jstr_or(root, "message", "");
            const char *tone = jstr_or(root, "tone", "info");
            if (msg[0]) {
                rc->has_notice = true;
                snprintf(rc->notice_msg, sizeof rc->notice_msg, "%s", msg);
                if (strcmp(tone, "success") == 0) rc->notice_tone = CUI_TONE_SUCCESS;
                else if (strcmp(tone, "danger") == 0) rc->notice_tone = CUI_TONE_DANGER;
                else if (strcmp(tone, "warning") == 0) rc->notice_tone = CUI_TONE_WARNING;
                else rc->notice_tone = CUI_TONE_INFO;
                changed = true;
            }
        } else if (strcmp(type, "auth.login_prompt") == 0 && from[0]) {
            const mcode_remote_worker *w = mcode_remote_find_worker(rc, from);
            bool is_gh = yyjson_is_bool(yyjson_obj_get(root, "is_github")) &&
                         yyjson_get_bool(yyjson_obj_get(root, "is_github"));
            yyjson_val *av = yyjson_obj_get(root, "agent");
            int ag = yyjson_is_int(av) ? yyjson_get_int(av) : (int)APP_AGENT_AGY;
            if (is_gh || (ag >= 0 && ag < APP_AGENT_COUNT)) {
                rc->auth_prompt.active = true;
                rc->auth_prompt.is_github = is_gh;
                snprintf(rc->auth_prompt.worker_id, sizeof rc->auth_prompt.worker_id, "%s", from);
                snprintf(rc->auth_prompt.worker_name, sizeof rc->auth_prompt.worker_name, "%s",
                         w ? w->name : from);
                rc->auth_prompt.agent = is_gh ? APP_AGENT_CLAUDE : (app_agent_kind)ag;
                snprintf(rc->auth_prompt.url, sizeof rc->auth_prompt.url, "%s", jstr_or(root, "url", ""));
                snprintf(rc->auth_prompt.code, sizeof rc->auth_prompt.code, "%s", jstr_or(root, "code", ""));
                yyjson_val *nc = yyjson_obj_get(root, "needs_code");
                rc->auth_prompt.needs_code = yyjson_is_bool(nc) ? yyjson_get_bool(nc) : !is_gh;
                rc->auth_prompt.waiting_url = false;
                rc->auth_prompt.done = false;
                rc->auth_prompt.ok = false;
                rc->auth_prompt.message[0] = '\0';
                changed = true;
            }
        } else if (strcmp(type, "auth.login_done") == 0 && from[0]) {
            bool ok = yyjson_is_bool(yyjson_obj_get(root, "ok")) &&
                      yyjson_get_bool(yyjson_obj_get(root, "ok"));
            const char *msg = jstr_or(root, "message", ok ? "Signed in." : "Sign-in failed.");
            if (rc->auth_prompt.active && strcmp(rc->auth_prompt.worker_id, from) == 0) {
                rc->auth_prompt.done = true;
                rc->auth_prompt.ok = ok;
                rc->auth_prompt.waiting_url = false;
                snprintf(rc->auth_prompt.message, sizeof rc->auth_prompt.message, "%s", msg);
                if (ok) rc->auth_prompt.active = false;
            }
            rc->has_notice = true;
            snprintf(rc->notice_msg, sizeof rc->notice_msg, "%s", msg);
            rc->notice_tone = ok ? CUI_TONE_SUCCESS : CUI_TONE_DANGER;
            changed = true;
        } else if (strcmp(type, "project.clone_status") == 0 && from[0]) {
            if (rc->clone.active && strcmp(rc->clone.worker_id, from) == 0) {
                const char *st = jstr_or(root, "status", "");
                if (st[0]) {
                    snprintf(rc->clone.status, sizeof rc->clone.status, "%s", st);
                    changed = true;
                }
            }
        } else if (strcmp(type, "project.clone_done") == 0 && from[0]) {
            bool ok = yyjson_is_bool(yyjson_obj_get(root, "ok")) &&
                      yyjson_get_bool(yyjson_obj_get(root, "ok"));
            bool canceled = yyjson_is_bool(yyjson_obj_get(root, "canceled")) &&
                            yyjson_get_bool(yyjson_obj_get(root, "canceled"));
            const char *cerr = jstr_or(root, "error", "");
            if (rc->clone.worker_id[0] && strcmp(rc->clone.worker_id, from) == 0) {
                rc->clone.active = false;
                rc->clone.done = !canceled;
                rc->clone.ok = ok;
                snprintf(rc->clone.error, sizeof rc->clone.error, "%s",
                         (ok || canceled) ? "" : (cerr[0] ? cerr : "Clone failed on remote machine."));
                if (canceled) memset(&rc->clone, 0, sizeof rc->clone);
                changed = true;
            }
        } else if (strcmp(type, "error") == 0) {
            const char *msg = jstr_or(root, "message", "Remote request failed.");
            if (err_out && err_cap) snprintf(err_out, err_cap, "%s", msg);
            if (req_id[0] && strcmp(req_id, rc->pending_select_req) == 0) {
                if (rc->pending_draft_id[0]) {
                    mcode_thread *dt = mcode_store_find_thread(store, rc->pending_draft_id);
                    if (dt && dt->is_draft) {
                        dt->remote_running = false;
                        dt->status_text[0] = '\0';
                        if (rc->pending_prompt && rc->pending_prompt[0] && !dt->composer_draft[0]) {
                            snprintf(dt->composer_draft, sizeof dt->composer_draft, "%s",
                                     rc->pending_prompt);
                        }
                    }
                }
                rc->pending_select_req[0] = '\0';
                rc->pending_draft_id[0] = '\0';
                free(rc->pending_prompt);
                rc->pending_prompt = NULL;
            }
            changed = true;
        }

        yyjson_doc_free(doc);
    }
    return changed;
}

bool mcode_remote_add_project(mcode_remote_client *rc, const char *worker_id,
                              const char *path, const char *name) {
    if (!rc || !worker_id || !worker_id[0] || !path || !path[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "project.add");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "path", path);
    if (name && name[0]) yyjson_mut_obj_add_strcpy(doc, root, "name", name);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_create_project(mcode_remote_client *rc, const char *worker_id,
                                 const char *parent_dir, const char *name,
                                 bool init_git) {
    if (!rc || !worker_id || !worker_id[0] || !name || !name[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "project.create");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    if (parent_dir && parent_dir[0]) yyjson_mut_obj_add_strcpy(doc, root, "parent_dir", parent_dir);
    yyjson_mut_obj_add_strcpy(doc, root, "name", name);
    yyjson_mut_obj_add_bool(doc, root, "init_git", init_git);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_clone_project(mcode_remote_client *rc, const char *worker_id,
                                const char *url, const char *full_name,
                                const char *parent_dir, const char *folder_name) {
    if (!rc || !worker_id || !worker_id[0]) return false;
    if ((!url || !url[0]) && (!full_name || !full_name[0])) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "project.clone");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    if (url && url[0]) yyjson_mut_obj_add_strcpy(doc, root, "url", url);
    if (full_name && full_name[0]) yyjson_mut_obj_add_strcpy(doc, root, "full_name", full_name);
    if (parent_dir && parent_dir[0]) yyjson_mut_obj_add_strcpy(doc, root, "parent_dir", parent_dir);
    if (folder_name && folder_name[0]) yyjson_mut_obj_add_strcpy(doc, root, "folder_name", folder_name);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok) {
        memset(&rc->clone, 0, sizeof rc->clone);
        rc->clone.active = true;
        snprintf(rc->clone.worker_id, sizeof rc->clone.worker_id, "%s", worker_id);
        const char *tgt = (full_name && full_name[0]) ? full_name
                        : (folder_name && folder_name[0]) ? folder_name : url;
        snprintf(rc->clone.target, sizeof rc->clone.target, "%s", tgt ? tgt : "");
        snprintf(rc->clone.status, sizeof rc->clone.status, "Cloning %s...",
                 rc->clone.target[0] ? rc->clone.target : "repository");
    }
    return ok;
}

bool mcode_remote_cancel_clone(mcode_remote_client *rc, const char *worker_id) {
    if (!rc || !worker_id || !worker_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "project.clone_cancel");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (strcmp(rc->clone.worker_id, worker_id) == 0) {
        memset(&rc->clone, 0, sizeof rc->clone);
    }
    return ok;
}

const mcode_remote_clone_state *mcode_remote_clone_state_get(const mcode_remote_client *rc) {
    return rc ? &rc->clone : NULL;
}

void mcode_remote_clone_state_clear(mcode_remote_client *rc) {
    if (rc) memset(&rc->clone, 0, sizeof rc->clone);
}

bool mcode_remote_rename_project(mcode_remote_client *rc, const char *worker_id,
                                 const char *remote_project_id, const char *name) {
    if (!rc || !worker_id || !worker_id[0] || !remote_project_id || !remote_project_id[0] ||
        !name || !name[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "project.rename");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "project_id", remote_project_id);
    yyjson_mut_obj_add_strcpy(doc, root, "name", name);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_remove_project(mcode_remote_client *rc, const char *worker_id,
                                 const char *remote_project_id) {
    if (!rc || !worker_id || !remote_project_id) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "project.remove");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "project_id", remote_project_id);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_create_thread(mcode_remote_client *rc, const char *worker_id,
                                const char *remote_project_id, const char *title,
                                app_agent_kind agent, const char *model,
                                mcode_permission_mode perm_mode) {
    if (!rc || !worker_id || !remote_project_id) return false;
    char req[sizeof rc->pending_select_req];
    snprintf(req, sizeof req, "ct-%llu", (unsigned long long)++rc->req_seq);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "thread.create");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "req_id", req);
    yyjson_mut_obj_add_strcpy(doc, root, "project_id", remote_project_id);
    if (title && title[0]) yyjson_mut_obj_add_strcpy(doc, root, "title", title);
    yyjson_mut_obj_add_int(doc, root, "agent", (int)agent);
    if (model && model[0]) yyjson_mut_obj_add_strcpy(doc, root, "model", model);
    yyjson_mut_obj_add_int(doc, root, "perm_mode", (int)perm_mode);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok) {
        snprintf(rc->pending_select_req, sizeof rc->pending_select_req, "%s", req);
        rc->pending_draft_id[0] = '\0';
        free(rc->pending_prompt);
        rc->pending_prompt = NULL;
    }
    return ok;
}

bool mcode_remote_create_thread_and_start(mcode_remote_client *rc,
                                          const mcode_project *proj,
                                          const mcode_thread *draft,
                                          const char *prompt) {
    if (!rc || !proj || !mcode_project_is_remote(proj) || !proj->remote_project_id[0] ||
        !draft || !prompt || !prompt[0]) return false;
    char req[sizeof rc->pending_select_req];
    snprintf(req, sizeof req, "ct-%llu", (unsigned long long)++rc->req_seq);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "thread.create");
    yyjson_mut_obj_add_strcpy(doc, root, "to", proj->remote_worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "req_id", req);
    yyjson_mut_obj_add_strcpy(doc, root, "project_id", proj->remote_project_id);
    if (draft->title[0]) yyjson_mut_obj_add_strcpy(doc, root, "title", draft->title);
    yyjson_mut_obj_add_int(doc, root, "agent", (int)draft->agent);
    if (draft->model[0]) yyjson_mut_obj_add_strcpy(doc, root, "model", draft->model);
    if (draft->reasoning_effort[0]) {
        yyjson_mut_obj_add_strcpy(doc, root, "reasoning_effort", draft->reasoning_effort);
    }
    yyjson_mut_obj_add_int(doc, root, "perm_mode", (int)draft->perm_mode);
    yyjson_mut_obj_add_strcpy(doc, root, "prompt", prompt);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok) {
        snprintf(rc->pending_select_req, sizeof rc->pending_select_req, "%s", req);
        snprintf(rc->pending_draft_id, sizeof rc->pending_draft_id, "%s", draft->id);
        free(rc->pending_prompt);
        rc->pending_prompt = strdup(prompt);
    }
    return ok;
}

bool mcode_remote_fetch_thread(mcode_remote_client *rc, const char *worker_id,
                               const char *remote_thread_id) {
    if (!rc || !worker_id || !worker_id[0] || !remote_thread_id || !remote_thread_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "thread.get");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "thread_id", remote_thread_id);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_delete_thread(mcode_remote_client *rc, const char *worker_id,
                                const char *remote_thread_id) {
    if (!rc || !worker_id || !worker_id[0] || !remote_thread_id || !remote_thread_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "thread.delete");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "thread_id", remote_thread_id);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_start_turn(mcode_remote_client *rc, const mcode_thread *thread,
                             const char *prompt) {
    if (!rc || !thread || !mcode_thread_is_remote(thread) || !thread->remote_thread_id[0] ||
        !prompt || !prompt[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "turn.start");
    yyjson_mut_obj_add_strcpy(doc, root, "to", thread->remote_worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "thread_id", thread->remote_thread_id);
    yyjson_mut_obj_add_strcpy(doc, root, "prompt", prompt);
    yyjson_mut_obj_add_int(doc, root, "agent", (int)thread->agent);
    yyjson_mut_obj_add_strcpy(doc, root, "model", thread->model);
    yyjson_mut_obj_add_strcpy(doc, root, "reasoning_effort", thread->reasoning_effort);
    yyjson_mut_obj_add_int(doc, root, "perm_mode", (int)thread->perm_mode);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_steer_turn(mcode_remote_client *rc, const mcode_thread *thread,
                             const char *prompt) {
    if (!rc || !thread || !mcode_thread_is_remote(thread) || !thread->remote_thread_id[0] ||
        !prompt || !prompt[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "turn.steer");
    yyjson_mut_obj_add_strcpy(doc, root, "to", thread->remote_worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "thread_id", thread->remote_thread_id);
    yyjson_mut_obj_add_strcpy(doc, root, "prompt", prompt);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_stop_turn(mcode_remote_client *rc, const mcode_thread *thread) {
    if (!rc || !thread || !mcode_thread_is_remote(thread) || !thread->remote_thread_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "turn.stop");
    yyjson_mut_obj_add_strcpy(doc, root, "to", thread->remote_worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "thread_id", thread->remote_thread_id);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_approve(mcode_remote_client *rc, const mcode_thread *thread,
                          mcode_approval_decision decision) {
    if (!rc || !thread || !mcode_thread_is_remote(thread) || !thread->remote_thread_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "turn.approve");
    yyjson_mut_obj_add_strcpy(doc, root, "to", thread->remote_worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "thread_id", thread->remote_thread_id);
    yyjson_mut_obj_add_int(doc, root, "decision", (int)decision);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_question(mcode_remote_client *rc, const mcode_thread *thread, bool submit) {
    if (!rc || !thread || !mcode_thread_is_remote(thread) || !thread->remote_thread_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "turn.question");
    yyjson_mut_obj_add_strcpy(doc, root, "to", thread->remote_worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "thread_id", thread->remote_thread_id);
    yyjson_mut_obj_add_bool(doc, root, "submit", submit);
    if (submit) {
        yyjson_mut_obj_add_val(doc, root, "answers",
                               mcode_remote_json_question_answers(doc, &thread->pending_question));
    }
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_install_cli(mcode_remote_client *rc, const char *worker_id, app_agent_kind agent) {
    if (!rc || !worker_id || !worker_id[0] || agent < 0 || agent >= APP_AGENT_COUNT) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "cli.install");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_int(doc, root, "agent", (int)agent);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok) {
        mcode_remote_worker *w = find_worker_mut(rc, worker_id);
        if (w) w->cli_installing[agent] = true;
    }
    return ok;
}

bool mcode_remote_update_cli(mcode_remote_client *rc, const char *worker_id, app_agent_kind agent) {
    if (!rc || !worker_id || !worker_id[0] || agent < 0 || agent >= APP_AGENT_COUNT) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "cli.update");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_int(doc, root, "agent", (int)agent);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok) {
        mcode_remote_worker *w = find_worker_mut(rc, worker_id);
        if (w) w->cli_updating[agent] = true;
    }
    return ok;
}

bool mcode_remote_check_cli_updates(mcode_remote_client *rc, const char *worker_id) {
    if (!rc || !worker_id || !worker_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "cli.check_updates");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_sync_codex_auth(mcode_remote_client *rc, const char *worker_id,
                                  const char *home_override, char *err_out, size_t err_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    if (!rc || !worker_id || !worker_id[0]) return false;
    const char *home = (home_override && home_override[0]) ? home_override : mcode_home_dir();
    if (!home || !home[0]) {
        if (err_out && err_cap) snprintf(err_out, err_cap, "Could not locate local home directory.");
        return false;
    }
    char path[MCODE_PATH_MAX];
    snprintf(path, sizeof path, "%s/.codex/auth.json", home);
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (err_out && err_cap) {
            snprintf(err_out, err_cap, "Local ~/.codex/auth.json not found. Sign in to Codex on this computer first.");
        }
        return false;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 256 * 1024) {
        fclose(f);
        if (err_out && err_cap) snprintf(err_out, err_cap, "Local ~/.codex/auth.json is empty or too large.");
        return false;
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return false; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "auth.sync_codex");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strncpy(doc, root, "content", buf, got);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    memset(buf, 0, got);
    free(buf);
    if (!ok && err_out && err_cap) {
        snprintf(err_out, err_cap, "Remote relay is not connected.");
    }
    return ok;
}

bool mcode_remote_sync_agy_auth(mcode_remote_client *rc, const char *worker_id,
                                const char *encoded_override, char *err_out, size_t err_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    if (!rc || !worker_id || !worker_id[0]) return false;

    char encoded[4096] = "";
    if (encoded_override && encoded_override[0]) {
        snprintf(encoded, sizeof encoded, "%s", encoded_override);
    } else if (!mcode_agy_keyring_read(encoded, sizeof encoded, err_out, err_cap)) {
        return false;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "auth.sync_agy");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "credential", encoded);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    memset(encoded, 0, sizeof encoded);
    if (!ok && err_out && err_cap) {
        snprintf(err_out, err_cap, "Remote relay is not connected.");
    }
    return ok;
}

bool mcode_remote_set_claude_token(mcode_remote_client *rc, const char *worker_id, const char *token) {
    if (!rc || !worker_id || !worker_id[0] || !token || !token[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "auth.set_claude_token");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "token", token);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_start_login(mcode_remote_client *rc, const char *worker_id, app_agent_kind agent) {
    if (!rc || !worker_id || !worker_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "auth.login_start");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_int(doc, root, "agent", (int)agent);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok) {
        const mcode_remote_worker *w = mcode_remote_find_worker(rc, worker_id);
        memset(&rc->auth_prompt, 0, sizeof rc->auth_prompt);
        rc->auth_prompt.active = true;
        rc->auth_prompt.waiting_url = true;
        rc->auth_prompt.needs_code = (agent == APP_AGENT_AGY);
        rc->auth_prompt.agent = agent;
        snprintf(rc->auth_prompt.worker_id, sizeof rc->auth_prompt.worker_id, "%s", worker_id);
        snprintf(rc->auth_prompt.worker_name, sizeof rc->auth_prompt.worker_name, "%s",
                 w ? w->name : worker_id);
    }
    return ok;
}

bool mcode_remote_submit_login_code(mcode_remote_client *rc, const char *worker_id, const char *code) {
    if (!rc || !worker_id || !worker_id[0] || !code || !code[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "auth.login_code");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "code", code);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_cancel_login(mcode_remote_client *rc, const char *worker_id) {
    if (!rc || !worker_id || !worker_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "auth.login_cancel");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    memset(&rc->auth_prompt, 0, sizeof rc->auth_prompt);
    return ok;
}

bool mcode_remote_install_gh(mcode_remote_client *rc, const char *worker_id) {
    if (!rc || !worker_id || !worker_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "gh.install");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_sync_github_auth(mcode_remote_client *rc, const char *worker_id,
                                   const char *token_override, char *err_out, size_t err_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    if (!rc || !worker_id || !worker_id[0]) return false;

    char tok[512] = "";
    if (token_override && token_override[0]) {
        snprintf(tok, sizeof tok, "%s", token_override);
    } else {
        char gh_bin[512] = "";
        if (!mcode_find_executable("gh", gh_bin, sizeof gh_bin)) {
            if (err_out && err_cap) {
                snprintf(err_out, err_cap, "GitHub CLI (gh) is not installed on this computer.");
            }
            return false;
        }
        const char *argv[] = { gh_bin, "auth", "token", NULL };
        const char *env[] = { "GH_NO_UPDATE_NOTIFIER=1", "GH_PROMPT_DISABLED=1", NULL };
        int ec = -1;
        char *out = NULL;
        size_t olen = 0;
        bool ran = mcode_proc_run_capture_env(argv, NULL, env, false, &ec, &out, &olen);
        if (!ran || ec != 0 || !out || olen == 0) {
            if (out) { memset(out, 0, olen); free(out); }
            if (err_out && err_cap) {
                snprintf(err_out, err_cap, "Not signed in to GitHub CLI on this computer. Sign in locally first.");
            }
            return false;
        }
        const char *a = out;
        const char *b = out + olen;
        while (a < b && isspace((unsigned char)*a)) ++a;
        while (b > a && isspace((unsigned char)b[-1])) --b;
        size_t tlen = (size_t)(b - a);
        if (tlen > 0 && tlen < sizeof tok) {
            memcpy(tok, a, tlen);
            tok[tlen] = '\0';
        }
        memset(out, 0, olen);
        free(out);
        if (!tok[0]) {
            if (err_out && err_cap) {
                snprintf(err_out, err_cap, "Could not read GitHub token from local gh CLI.");
            }
            return false;
        }
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "auth.sync_github");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "token", tok);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    memset(tok, 0, sizeof tok);
    if (!ok && err_out && err_cap) {
        snprintf(err_out, err_cap, "Remote relay is not connected.");
    }
    return ok;
}

bool mcode_remote_start_github_login(mcode_remote_client *rc, const char *worker_id) {
    if (!rc || !worker_id || !worker_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "auth.github_login_start");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok) {
        const mcode_remote_worker *w = mcode_remote_find_worker(rc, worker_id);
        memset(&rc->auth_prompt, 0, sizeof rc->auth_prompt);
        rc->auth_prompt.active = true;
        rc->auth_prompt.is_github = true;
        rc->auth_prompt.waiting_url = true;
        rc->auth_prompt.needs_code = false;
        snprintf(rc->auth_prompt.worker_id, sizeof rc->auth_prompt.worker_id, "%s", worker_id);
        snprintf(rc->auth_prompt.worker_name, sizeof rc->auth_prompt.worker_name, "%s",
                 w ? w->name : worker_id);
    }
    return ok;
}

bool mcode_remote_cancel_github_login(mcode_remote_client *rc, const char *worker_id) {
    return mcode_remote_cancel_login(rc, worker_id);
}

const mcode_remote_auth_prompt *mcode_remote_auth_prompt_get(const mcode_remote_client *rc) {
    return rc ? &rc->auth_prompt : NULL;
}

void mcode_remote_auth_prompt_clear(mcode_remote_client *rc) {
    if (rc) memset(&rc->auth_prompt, 0, sizeof rc->auth_prompt);
}

bool mcode_remote_take_notice(mcode_remote_client *rc, char *msg_out, size_t msg_cap,
                              cui_tone *tone_out) {
    if (!rc || !rc->has_notice) return false;
    if (msg_out && msg_cap) snprintf(msg_out, msg_cap, "%s", rc->notice_msg);
    if (tone_out) *tone_out = rc->notice_tone;
    rc->has_notice = false;
    rc->notice_msg[0] = '\0';
    return true;
}
