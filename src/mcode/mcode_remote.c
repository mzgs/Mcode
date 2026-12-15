#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_remote.h"
#include "mcode_net.h"
#include "mcode_remote_proto.h"
#include "mcode_thread.h"
#include <yyjson.h>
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
                    remove_worker_mirrors(store, rc->workers[i].id);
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
                    yyjson_val *clis = yyjson_obj_get(wo, "clis");
                    if (yyjson_is_arr(clis)) {
                        for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) {
                            yyjson_val *cv = yyjson_arr_get(clis, (size_t)ci);
                            w->clis[ci] = yyjson_is_bool(cv) ? yyjson_get_bool(cv) : false;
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
                    /* Prune threads no longer on worker */
                    for (int ti = store->thread_count - 1; ti >= 0; --ti) {
                        const mcode_thread *t = &store->threads[ti];
                        if (!mcode_thread_is_remote(t) || strcmp(t->remote_worker_id, w->id) != 0) continue;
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
                    if (select_thread_out && select_thread_cap) {
                        snprintf(select_thread_out, select_thread_cap, "%s", mt->id);
                    }
                    rc->pending_select_req[0] = '\0';
                }
                changed = true;
            }
        } else if (strcmp(type, "error") == 0) {
            const char *msg = jstr_or(root, "message", "Remote request failed.");
            if (err_out && err_cap) snprintf(err_out, err_cap, "%s", msg);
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
    snprintf(rc->pending_select_req, sizeof rc->pending_select_req, "ct-%llu",
             (unsigned long long)++rc->req_seq);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "thread.create");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "req_id", rc->pending_select_req);
    yyjson_mut_obj_add_strcpy(doc, root, "project_id", remote_project_id);
    if (title && title[0]) yyjson_mut_obj_add_strcpy(doc, root, "title", title);
    yyjson_mut_obj_add_int(doc, root, "agent", (int)agent);
    if (model && model[0]) yyjson_mut_obj_add_strcpy(doc, root, "model", model);
    yyjson_mut_obj_add_int(doc, root, "perm_mode", (int)perm_mode);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_fetch_thread(mcode_remote_client *rc, const char *worker_id,
                               const char *remote_thread_id) {
    if (!rc || !worker_id || !remote_thread_id) return false;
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
    if (!rc || !worker_id || !remote_thread_id) return false;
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
    if (!rc || !thread || !mcode_thread_is_remote(thread) || !prompt || !prompt[0]) return false;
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
    if (!rc || !thread || !mcode_thread_is_remote(thread) || !prompt || !prompt[0]) return false;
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
    if (!rc || !thread || !mcode_thread_is_remote(thread)) return false;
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
    if (!rc || !thread || !mcode_thread_is_remote(thread)) return false;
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
    if (!rc || !thread || !mcode_thread_is_remote(thread)) return false;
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
