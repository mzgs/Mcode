#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_remote.h"
#include "app_log.h"
#include "mcode_net.h"
#include "mcode_proc.h"
#include "mcode_remote_proto.h"
#include "mcode_thread.h"
#include <yyjson.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

typedef struct rem_ws_node {
    mcode_remote_ws_event ev;
    struct rem_ws_node *next;
} rem_ws_node;

struct mcode_remote_client {
    mcode_mutex mu;
    bool enabled;
    char relay_url[256];
    char auth_key[128];
    char client_name[96];

    bool thread_started;
    bool stop;
    uint64_t reconnect_gen;
    bool config_changed_clear;
    bool probe_requested;
    int keepalive_idle_ms;
    int keepalive_timeout_ms;
    int offline_grace_reconnecting_ms;
    int offline_grace_offline_ms;

    mcode_remote_status status;
    char last_error[192];
    mcode_conn conn;
    bool conn_active;

    rem_msg *inbox_head;
    rem_msg *inbox_tail;

    mcode_thread_handle net_thread;

    /* UI-thread-owned worker list & pending create-thread selection */
    mcode_remote_worker workers[MCODE_MAX_REMOTE_WORKERS];
    double worker_state_req_mono[MCODE_MAX_REMOTE_WORKERS];
    int worker_state_req_attempts[MCODE_MAX_REMOTE_WORKERS];
    int worker_count;
    uint64_t req_seq;
    char pending_select_req[32];
    char pending_draft_id[MCODE_ID_MAX];
    char restore_thread_id[MCODE_ID_MAX];
    char restore_fallback_id[MCODE_ID_MAX];
    bool restore_fallback_set;
    char *pending_prompt;
    mcode_image_list pending_images;
    mcode_remote_auth_prompt auth_prompt;
    mcode_remote_clone_state clone;
    struct {
        char msg[256];
        cui_tone tone;
    } notices[MCODE_MAX_REMOTE_WORKERS];
    int notice_head;
    int notice_count;
    rem_ws_node *ws_head;
    rem_ws_node *ws_tail;
};

static void remote_push_notice(mcode_remote_client *rc, const char *msg, cui_tone tone) {
    if (!rc || !msg || !msg[0]) return;
    int cap = (int)(sizeof rc->notices / sizeof rc->notices[0]);
    if (rc->notice_count >= cap) {
        rc->notice_head = (rc->notice_head + 1) % cap;
        rc->notice_count--;
    }
    int slot = (rc->notice_head + rc->notice_count) % cap;
    snprintf(rc->notices[slot].msg, sizeof rc->notices[slot].msg, "%s", msg);
    rc->notices[slot].tone = tone;
    rc->notice_count++;
}

static mcode_remote_app_update_state parse_app_update_state(const char *s) {
    if (!s || !s[0]) return MCODE_REMOTE_APP_UPDATE_IDLE;
    if (strcmp(s, "checking") == 0) return MCODE_REMOTE_APP_UPDATE_CHECKING;
    if (strcmp(s, "updating") == 0) return MCODE_REMOTE_APP_UPDATE_UPDATING;
    if (strcmp(s, "queued") == 0) return MCODE_REMOTE_APP_UPDATE_QUEUED;
    if (strcmp(s, "restarting") == 0) return MCODE_REMOTE_APP_UPDATE_RESTARTING;
    if (strcmp(s, "up_to_date") == 0) return MCODE_REMOTE_APP_UPDATE_UP_TO_DATE;
    if (strcmp(s, "error") == 0) return MCODE_REMOTE_APP_UPDATE_ERROR;
    return MCODE_REMOTE_APP_UPDATE_IDLE;
}

static void ws_event_push(mcode_remote_client *rc, const mcode_remote_ws_event *ev) {
    if (!rc || !ev) return;
    rem_ws_node *n = calloc(1, sizeof *n);
    if (!n) return;
    n->ev = *ev;
    if (rc->ws_tail) rc->ws_tail->next = n;
    else rc->ws_head = n;
    rc->ws_tail = n;
}

void mcode_remote_ws_event_free(mcode_remote_ws_event *ev) {
    if (!ev) return;
    free(ev->files);
    free(ev->ignored_paths);
    if (ev->dirs) {
        for (int i = 0; i < ev->dir_count; ++i) {
            free(ev->dirs[i].entries);
        }
        free(ev->dirs);
    }
    free(ev->entries);
    free(ev->text);
    free(ev->deleted_paths);
    free(ev->paths);
    free(ev->hits);
    free(ev->old_text);
    free(ev->new_text);
    free(ev->branches);
    free(ev->stashes);
    free(ev->commits);
    free(ev->worktrees);
    free(ev->patch);
    free(ev->context);
    memset(ev, 0, sizeof *ev);
}

bool mcode_remote_take_ws_event(mcode_remote_client *rc, mcode_remote_ws_event *out) {
    if (!rc || !out || !rc->ws_head) return false;
    rem_ws_node *n = rc->ws_head;
    rc->ws_head = n->next;
    if (!rc->ws_head) rc->ws_tail = NULL;
    *out = n->ev;
    free(n);
    return true;
}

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

static bool remote_check_worker_online(const mcode_remote_client *rc, const char *worker_id,
                                       char *err_out, size_t err_cap) {
    if (!rc || !worker_id || !worker_id[0]) return false;
    const mcode_remote_worker *w = mcode_remote_find_worker(rc, worker_id);
    if (w && !w->online) {
        if (err_out && err_cap) {
            const char *wname = w->name[0] ? w->name : w->id;
            mcode_worker_link_state lk = mcode_remote_worker_link(rc, w);
            if (lk == MCODE_WORKER_LINK_OFFLINE) {
                snprintf(err_out, err_cap, "%s is offline — wait for it to reconnect.", wname);
            } else {
                snprintf(err_out, err_cap, "%s is reconnecting — try again in a moment.", wname);
            }
        }
        return false;
    }
    return true;
}

static bool send_doc(mcode_remote_client *rc, yyjson_mut_doc *doc) {
    yyjson_mut_val *root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_val *tov = yyjson_mut_is_obj(root) ? yyjson_mut_obj_get(root, "to") : NULL;
    if (yyjson_mut_is_str(tov)) {
        const mcode_remote_worker *w = mcode_remote_find_worker(rc, yyjson_mut_get_str(tov));
        if (w && !w->online) return false;
    }
    size_t len = 0;
    yyjson_write_err werr;
    char *wire = yyjson_mut_write_opts(doc, 0, NULL, &len, &werr);
    if (!wire) {
        app_log_error("Remote client JSON serialize failed (%u): %s",
                      (unsigned)werr.code, werr.msg ? werr.msg : "unknown");
        return false;
    }
    bool ok = false;
    mcode_mutex_lock(&rc->mu);
    if (rc->conn_active && rc->status == MCODE_REMOTE_CONNECTED) {
        ok = mcode_conn_send(&rc->conn, wire, len);
    }
    mcode_mutex_unlock(&rc->mu);
    free(wire);
    return ok;
}

static void remote_backoff_sleep(mcode_remote_client *rc, uint64_t seen_gen, int *backoff_ms) {
    int wait_ms = *backoff_ms;
    bool manual_wake = false;
    for (int w = 0; w < wait_ms; w += 100) {
        mcode_mutex_lock(&rc->mu);
        bool wake = rc->stop || rc->reconnect_gen != seen_gen || !rc->enabled;
        if (rc->reconnect_gen != seen_gen) manual_wake = true;
        mcode_mutex_unlock(&rc->mu);
        if (wake) break;
        rem_sleep_ms(100);
    }
    if (manual_wake) {
        *backoff_ms = 1000;
    } else if (*backoff_ms < 5000) {
        *backoff_ms *= 2;
        if (*backoff_ms > 5000) *backoff_ms = 5000;
    }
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
            remote_backoff_sleep(rc, seen_gen, &backoff_ms);
            continue;
        }

        if (!mcode_conn_handshake_client(fd, key, 5000, &rc->conn, err, sizeof err)) {
            mcode_mutex_lock(&rc->mu);
            rc->status = MCODE_REMOTE_ERROR;
            snprintf(rc->last_error, sizeof rc->last_error, "%s", err[0] ? err : "Authentication failed.");
            mcode_mutex_unlock(&rc->mu);
            remote_backoff_sleep(rc, seen_gen, &backoff_ms);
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
        yyjson_write_err hwerr;
        char *hjson = yyjson_mut_write_opts(hdoc, 0, NULL, &hlen, &hwerr);
        if (!hjson) {
            app_log_error("Remote client hello serialize failed (%u): %s",
                          (unsigned)hwerr.code, hwerr.msg ? hwerr.msg : "unknown");
        }
        yyjson_mut_doc_free(hdoc);
        bool sent = hjson && mcode_conn_send(&rc->conn, hjson, hlen);
        free(hjson);
        if (!sent) {
            mcode_conn_destroy(&rc->conn);
            mcode_mutex_lock(&rc->mu);
            rc->status = MCODE_REMOTE_ERROR;
            snprintf(rc->last_error, sizeof rc->last_error, "Connection lost during handshake.");
            mcode_mutex_unlock(&rc->mu);
            remote_backoff_sleep(rc, seen_gen, &backoff_ms);
            continue;
        }

        mcode_mutex_lock(&rc->mu);
        bool abort_now = rc->stop || rc->reconnect_gen != seen_gen ||
                         !rc->enabled || !rc->relay_url[0] || !rc->auth_key[0];
        if (!abort_now) {
            rc->conn_active = true;
            rc->probe_requested = false;
            rc->status = MCODE_REMOTE_CONNECTED;
            rc->last_error[0] = '\0';
        }
        mcode_mutex_unlock(&rc->mu);
        if (abort_now) {
            mcode_conn_destroy(&rc->conn);
            continue;
        }

        double last_rx_mono = mcode_now_mono();
        int64_t last_wall = mcode_now_epoch();
        bool ping_pending = false;
        double ping_sent_mono = 0.0;
        bool got_any_frame = false;
        for (;;) {
            mcode_mutex_lock(&rc->mu);
            bool abort_loop = rc->stop || rc->reconnect_gen != seen_gen ||
                              !rc->enabled || !rc->relay_url[0] || !rc->auth_key[0];
            bool probe_now = rc->probe_requested;
            rc->probe_requested = false;
            int idle_lim_ms = rc->keepalive_idle_ms > 0 ? rc->keepalive_idle_ms : 15000;
            int pong_lim_ms = rc->keepalive_timeout_ms > 0 ? rc->keepalive_timeout_ms : 12000;
            mcode_mutex_unlock(&rc->mu);
            if (abort_loop) break;

            int poll_ms = 200;
            if (idle_lim_ms >= 40 && poll_ms > idle_lim_ms / 2) poll_ms = idle_lim_ms / 2;
            if (pong_lim_ms >= 40 && poll_ms > pong_lim_ms / 2) poll_ms = pong_lim_ms / 2;
            if (poll_ms < 20) poll_ms = 20;

            char *buf = NULL;
            size_t len = 0;
            int r = mcode_conn_recv(&rc->conn, poll_ms, &buf, &len);
            if (r == 0) {
                double now = mcode_now_mono();
                int64_t wall = mcode_now_epoch();
                bool woke = (wall - last_wall >= 5 || last_wall - wall >= 5);
                last_wall = wall;
                if (!got_any_frame && (now - last_rx_mono) * 1000.0 >= (double)pong_lim_ms) {
                    break;
                }
                if (!ping_pending) {
                    if (probe_now || woke || (now - last_rx_mono) * 1000.0 >= (double)idle_lim_ms) {
                        static const char ping_msg[] = "{\"type\":\"ping\"}";
                        if (!mcode_conn_send(&rc->conn, ping_msg, sizeof(ping_msg) - 1)) break;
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

            if (len < 64 && strstr(buf, "\"ping\"")) {
                static const char pong_msg[] = "{\"type\":\"pong\"}";
                bool pok = mcode_conn_send(&rc->conn, pong_msg, sizeof(pong_msg) - 1);
                free(buf);
                if (!pok) break;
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
        bool keep_reconnecting = rc->enabled && rc->relay_url[0] && rc->auth_key[0] && !rc->stop;
        if (keep_reconnecting) {
            rc->status = MCODE_REMOTE_CONNECTING;
        } else {
            rc->status = MCODE_REMOTE_OFF;
        }
        mcode_mutex_unlock(&rc->mu);

        /* Notify UI thread that connection dropped so stale online flags clear cleanly */
        char *disc = strdup("{\"type\":\"_disconnected\"}");
        if (disc) inbox_push(rc, disc, strlen(disc));

        if (keep_reconnecting && !got_any_frame) {
            remote_backoff_sleep(rc, seen_gen, &backoff_ms);
        }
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
    mcode_remote_ws_event wev;
    while (mcode_remote_take_ws_event(rc, &wev)) {
        mcode_remote_ws_event_free(&wev);
    }
    mcode_mutex_destroy(&rc->mu);
    free(rc->pending_prompt);
    rc->pending_prompt = NULL;
    mcode_image_list_free(&rc->pending_images);
    memset(rc->auth_key, 0, sizeof rc->auth_key);
    free(rc);
}

void mcode_remote_configure(mcode_remote_client *rc, bool enabled,
                            const char *relay_url, const char *auth_key) {
    if (!rc) return;
    const char *u = relay_url ? relay_url : "";
    const char *k = auth_key ? auth_key : "";
    mcode_mutex_lock(&rc->mu);
    bool target_changed = (strcmp(rc->relay_url, u) != 0) ||
                          (strcmp(rc->auth_key, k) != 0);
    bool changed = (rc->enabled != enabled) || target_changed;
    if (changed) {
        rc->enabled = enabled;
        snprintf(rc->relay_url, sizeof rc->relay_url, "%s", u);
        snprintf(rc->auth_key, sizeof rc->auth_key, "%s", k);
        rc->reconnect_gen++;
        if (target_changed) rc->config_changed_clear = true;
        if (!enabled || !u[0] || !k[0]) {
            rc->status = MCODE_REMOTE_OFF;
            rc->last_error[0] = '\0';
        }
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

void mcode_remote_set_keepalive_ms(mcode_remote_client *rc, int idle_ms, int timeout_ms) {
    if (!rc) return;
    mcode_mutex_lock(&rc->mu);
    rc->keepalive_idle_ms = idle_ms;
    rc->keepalive_timeout_ms = timeout_ms;
    mcode_mutex_unlock(&rc->mu);
}

void mcode_remote_set_offline_grace_ms(mcode_remote_client *rc,
                                       int reconnecting_ms, int offline_ms) {
    if (!rc) return;
    mcode_mutex_lock(&rc->mu);
    rc->offline_grace_reconnecting_ms = reconnecting_ms;
    rc->offline_grace_offline_ms = offline_ms;
    mcode_mutex_unlock(&rc->mu);
}

mcode_worker_link_state mcode_remote_worker_link(const mcode_remote_client *rc,
                                                 const mcode_remote_worker *w) {
    if (!w) return MCODE_WORKER_LINK_OFFLINE;
    if (w->online) return MCODE_WORKER_LINK_ONLINE;
    int recon_ms = 3000;
    int off_ms = 15000;
    if (rc) {
        mcode_remote_client *m = (mcode_remote_client *)rc;
        mcode_mutex_lock(&m->mu);
        if (m->offline_grace_reconnecting_ms < 0) recon_ms = 0;
        else if (m->offline_grace_reconnecting_ms > 0) recon_ms = m->offline_grace_reconnecting_ms;
        if (m->offline_grace_offline_ms < 0) off_ms = 0;
        else if (m->offline_grace_offline_ms > 0) off_ms = m->offline_grace_offline_ms;
        mcode_mutex_unlock(&m->mu);
    }
    if (off_ms < recon_ms) off_ms = recon_ms;
    double elapsed_ms = (w->offline_since_mono > 0.0)
        ? (mcode_now_mono() - w->offline_since_mono) * 1000.0
        : (double)off_ms;
    if (elapsed_ms < (double)recon_ms) return MCODE_WORKER_LINK_GRACE;
    if (elapsed_ms < (double)off_ms) return MCODE_WORKER_LINK_RECONNECTING;
    return MCODE_WORKER_LINK_OFFLINE;
}

static void remote_request_probe(mcode_remote_client *rc) {
    if (!rc) return;
    mcode_mutex_lock(&rc->mu);
    if (rc->conn_active) rc->probe_requested = true;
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

bool mcode_remote_set_worker_collapsed(mcode_remote_client *rc, const char *worker_id,
                                       bool collapsed) {
    mcode_remote_worker *w = find_worker_mut(rc, worker_id);
    if (!w) return false;
    w->collapsed = collapsed;
    return true;
}

static bool request_worker_state(mcode_remote_client *rc, const char *worker_id) {
    if (!rc || !worker_id || !worker_id[0]) return false;
    char req[32];
    snprintf(req, sizeof req, "sg-%llu", (unsigned long long)++rc->req_seq);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "state.get");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "req_id", req);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

static bool remove_worker_mirrors(mcode_remote_client *rc, mcode_store *store,
                                  const char *worker_id) {
    if (!store) return false;
    if (rc) {
        const mcode_thread *sel = mcode_store_selected_thread(store);
        if (sel && mcode_thread_is_remote(sel) && !sel->is_draft && sel->remote_thread_id[0] &&
            (!worker_id || strcmp(sel->remote_worker_id, worker_id) == 0)) {
            snprintf(rc->restore_thread_id, sizeof rc->restore_thread_id, "%s", sel->id);
            rc->restore_fallback_set = false;
        }
    }
    bool removed = false;
    for (int i = store->thread_count - 1; i >= 0; --i) {
        const mcode_thread *t = &store->threads[i];
        if (!mcode_thread_is_remote(t)) continue;
        if (!worker_id || strcmp(t->remote_worker_id, worker_id) == 0) {
            if (mcode_store_remove_thread(store, t->id)) removed = true;
        }
    }
    for (int i = store->project_count - 1; i >= 0; --i) {
        const mcode_project *p = &store->projects[i];
        if (!mcode_project_is_remote(p)) continue;
        if (!worker_id || strcmp(p->remote_worker_id, worker_id) == 0) {
            (void)mcode_store_set_remote_project_collapsed(store, p->id, p->collapsed);
            if (mcode_store_remove_project(store, p->id)) removed = true;
        }
    }
    if (rc && rc->restore_thread_id[0] && !rc->restore_fallback_set &&
        strcmp(store->selected_thread_id, rc->restore_thread_id) != 0) {
        snprintf(rc->restore_fallback_id, sizeof rc->restore_fallback_id, "%s",
                 store->selected_thread_id);
        rc->restore_fallback_set = true;
    }
    return removed;
}

static mcode_project *upsert_remote_project(mcode_store *store, yyjson_val *pobj,
                                            const char *worker_id, const char *worker_name,
                                            const char *req_id) {
    yyjson_val *idv = yyjson_obj_get(pobj, "id");
    if (!yyjson_is_str(idv)) return NULL;
    char local_id[MCODE_ID_MAX];
    mcode_remote_make_local_id(worker_id, yyjson_get_str(idv), local_id, sizeof local_id);

    mcode_project *existing = mcode_store_find_project(store, local_id);
    if (existing) {
        bool collapsed = existing->collapsed;
        if (existing->remote_config_pending_req[0] && req_id && req_id[0] &&
            strcmp(existing->remote_config_pending_req, req_id) == 0) {
            existing->remote_config_pending_req[0] = '\0';
        }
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
    p->collapsed = mcode_store_is_remote_project_collapsed(store, p->id);
    store->revision++;
    return p;
}

static const char *jstr_or(yyjson_val *o, const char *k, const char *def) {
    yyjson_val *v = yyjson_obj_get(o, k);
    return yyjson_is_str(v) ? yyjson_get_str(v) : def;
}

static void block_free_fields(mcode_block *b) {
    if (!b) return;
    mcode_str_free(&b->text);
    mcode_str_free(&b->input);
    mcode_str_free(&b->output);
    mcode_image_list_free(&b->images);
}

static bool turn_matches_optimistic_snap(const mcode_turn *opt, yyjson_val *turns_arr,
                                         int base_turns) {
    if (!opt || !yyjson_is_arr(turns_arr)) return false;
    int snap_n = (int)yyjson_arr_size(turns_arr);
    if (snap_n <= base_turns) return false;
    int start = base_turns > 0 ? base_turns : 0;
    const char *opt_prompt = mcode_str_cstr(&opt->prompt);
    bool opt_has_imgs = (opt->prompt_images.count > 0);
    for (int i = start; i < snap_n; ++i) {
        yyjson_val *tv = yyjson_arr_get(turns_arr, (size_t)i);
        if (!yyjson_is_obj(tv)) continue;
        const char *sp = jstr_or(tv, "prompt", "");
        yyjson_val *simgs = yyjson_obj_get(tv, "prompt_images");
        bool snap_has_imgs = yyjson_is_arr(simgs) && yyjson_arr_size(simgs) > 0;
        if (strcmp(sp, opt_prompt) == 0 && (!opt_has_imgs || snap_has_imgs)) {
            return true;
        }
    }
    return false;
}

static int snap_steer_count_since(yyjson_val *turns_arr, int base_blocks) {
    if (!yyjson_is_arr(turns_arr) || yyjson_arr_size(turns_arr) == 0) return 0;
    yyjson_val *last = yyjson_arr_get(turns_arr, yyjson_arr_size(turns_arr) - 1);
    if (!yyjson_is_obj(last)) return 0;
    yyjson_val *blocks = yyjson_obj_get(last, "blocks");
    if (!yyjson_is_arr(blocks)) return 0;
    size_t n = yyjson_arr_size(blocks);
    int start = base_blocks > 0 ? base_blocks : 0;
    int count = 0;
    for (size_t i = (size_t)start; i < n; ++i) {
        yyjson_val *bv = yyjson_arr_get(blocks, i);
        if (!yyjson_is_obj(bv)) continue;
        yyjson_val *kv = yyjson_obj_get(bv, "kind");
        if (yyjson_is_int(kv) && yyjson_get_int(kv) == (int)MCODE_BLOCK_STEER) {
            ++count;
        }
    }
    return count;
}

static void rollback_optimistic_turn(mcode_thread *t, bool restore_composer) {
    if (!t) return;
    t->remote_pending_turn_req[0] = '\0';
    t->remote_pending_base_turns = 0;
    if (t->turn_count > 0 && t->turns[t->turn_count - 1].optimistic) {
        mcode_turn *opt = &t->turns[t->turn_count - 1];
        if (restore_composer) {
            if (!t->composer_draft[0] && opt->prompt.len > 0) {
                snprintf(t->composer_draft, sizeof t->composer_draft, "%s",
                         mcode_str_cstr(&opt->prompt));
            }
            if (t->composer_images.count == 0 && opt->prompt_images.count > 0) {
                mcode_image_list_copy(&t->composer_images, &opt->prompt_images);
            }
        }
        mcode_turn_free(opt);
        t->turn_count--;
        if (t->turns_loaded) t->stored_turn_count = t->turn_count;
    }
    t->remote_running = false;
    t->status_text[0] = '\0';
}

static void rollback_optimistic_steer(mcode_thread *t, bool restore_composer) {
    if (!t) return;
    t->remote_pending_steer_req[0] = '\0';
    t->remote_pending_steer_base_blocks = 0;
    if (t->turn_count <= 0) return;
    mcode_turn *cur = &t->turns[t->turn_count - 1];
    if (cur->block_count > 0 && cur->blocks[cur->block_count - 1].optimistic) {
        mcode_block *opt = &cur->blocks[cur->block_count - 1];
        if (restore_composer) {
            if (!t->composer_draft[0] && opt->text.len > 0) {
                snprintf(t->composer_draft, sizeof t->composer_draft, "%s",
                         mcode_str_cstr(&opt->text));
            }
            if (t->composer_images.count == 0 && opt->images.count > 0) {
                mcode_image_list_copy(&t->composer_images, &opt->images);
            }
        }
        block_free_fields(opt);
        cur->block_count--;
    }
}

static mcode_thread *upsert_remote_thread(mcode_store *store, yyjson_val *tobj,
                                          const char *worker_id, const char *worker_name,
                                          bool full_snapshot, const char *req_id,
                                          bool worker_supports_queue) {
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
        bool has_saved_opt_turn = false;
        mcode_turn saved_opt_turn;
        memset(&saved_opt_turn, 0, sizeof saved_opt_turn);
        double confirmed_started_mono = 0.0;
        char saved_status[sizeof existing->status_text] = "";
        double saved_run_started = existing->run_started_mono;

        mcode_block *saved_opt_steers = NULL;
        int saved_opt_steer_count = 0;

        yyjson_val *turns_arr = yyjson_obj_get(tobj, "turns");
        int snap_turns = yyjson_is_arr(turns_arr) ? (int)yyjson_arr_size(turns_arr) : 0;

        bool was_stale = existing->remote_stale;
        bool apply_queue = worker_supports_queue;
        int saved_remote_qcount = existing->remote_queued_count;
        if (existing->remote_pending_queue_req[0]) {
            if ((req_id && req_id[0] && strcmp(req_id, existing->remote_pending_queue_req) == 0) ||
                was_stale) {
                existing->remote_pending_queue_req[0] = '\0';
            } else {
                apply_queue = false;
            }
        }

        if (existing->remote_pending_turn_req[0]) {
            bool has_opt = (existing->turn_count > 0 &&
                            existing->turns[existing->turn_count - 1].optimistic);
            const mcode_turn *opt = has_opt ? &existing->turns[existing->turn_count - 1] : NULL;
            bool confirms = (req_id && req_id[0] &&
                             strcmp(req_id, existing->remote_pending_turn_req) == 0) ||
                            (opt ? turn_matches_optimistic_snap(opt, turns_arr, existing->remote_pending_base_turns)
                                 : (snap_turns > existing->remote_pending_base_turns));
            if (confirms) {
                if (opt && opt->started_mono > 0.0) confirmed_started_mono = opt->started_mono;
                existing->remote_pending_turn_req[0] = '\0';
                existing->remote_pending_base_turns = 0;
            } else if (was_stale) {
                rollback_optimistic_turn(existing, true);
            } else if (has_opt) {
                snprintf(saved_status, sizeof saved_status, "%s", existing->status_text);
                saved_opt_turn = existing->turns[--existing->turn_count];
                has_saved_opt_turn = true;
            }
        }
        if (!has_saved_opt_turn && existing->remote_pending_steer_req[0] && existing->turn_count > 0) {
            yyjson_val *rv = yyjson_obj_get(tobj, "running");
            bool snap_running = yyjson_is_bool(rv) && yyjson_get_bool(rv);
            yyjson_val *spv = yyjson_obj_get(tobj, "steer_pending");
            bool snap_steer_pending = yyjson_is_bool(spv) && yyjson_get_bool(spv);
            mcode_turn *ct = &existing->turns[existing->turn_count - 1];
            int n_opt = 0;
            while (n_opt < ct->block_count &&
                   ct->blocks[ct->block_count - 1 - n_opt].optimistic) {
                ++n_opt;
            }
            int snap_steers = (snap_turns == existing->turn_count)
                ? snap_steer_count_since(turns_arr, existing->remote_pending_steer_base_blocks) : 0;
            bool confirms_steer = (req_id && req_id[0] &&
                                   strcmp(req_id, existing->remote_pending_steer_req) == 0) ||
                                  !snap_running ||
                                  snap_steer_pending ||
                                  snap_turns > existing->turn_count ||
                                  (snap_turns == existing->turn_count &&
                                   snap_steers >= (n_opt > 0 ? n_opt : 1));
            if (confirms_steer) {
                existing->remote_pending_steer_req[0] = '\0';
                existing->remote_pending_steer_base_blocks = 0;
            } else if (was_stale) {
                rollback_optimistic_steer(existing, true);
            } else {
                int remain = n_opt - snap_steers;
                if (remain > 0) {
                    saved_opt_steers = (mcode_block *)malloc((size_t)remain * sizeof *saved_opt_steers);
                    if (saved_opt_steers) {
                        int first = ct->block_count - remain;
                        for (int si = 0; si < remain; ++si) {
                            saved_opt_steers[si] = ct->blocks[first + si];
                        }
                        ct->block_count = first;
                        saved_opt_steer_count = remain;
                        snprintf(saved_status, sizeof saved_status, "%s", existing->status_text);
                    }
                }
            }
        }

        mcode_remote_apply_thread_full_ex(existing, tobj, worker_id, worker_name, apply_queue);
        existing->remote_stale = false;
        if (!apply_queue) {
            existing->remote_queued_count = saved_remote_qcount;
        }

        if (has_saved_opt_turn) {
            if (existing->turn_count >= existing->turn_cap) {
                int new_cap = existing->turn_cap ? existing->turn_cap * 2 : 8;
                mcode_turn *grown = (mcode_turn *)realloc(existing->turns, (size_t)new_cap * sizeof *grown);
                if (grown) {
                    existing->turns = grown;
                    existing->turn_cap = new_cap;
                }
            }
            if (existing->turn_count < existing->turn_cap) {
                existing->remote_pending_base_turns = existing->turn_count;
                existing->turns[existing->turn_count++] = saved_opt_turn;
                existing->stored_turn_count = existing->turn_count;
                existing->remote_running = true;
                existing->run_started_mono = saved_run_started;
                if (saved_status[0]) {
                    snprintf(existing->status_text, sizeof existing->status_text, "%s", saved_status);
                }
            } else {
                mcode_turn_free(&saved_opt_turn);
                existing->remote_pending_turn_req[0] = '\0';
                existing->remote_pending_base_turns = 0;
            }
        } else if (confirmed_started_mono > 0.0 && existing->turn_count > 0 &&
                   existing->turns[existing->turn_count - 1].running) {
            existing->turns[existing->turn_count - 1].started_mono = confirmed_started_mono;
        }

        if (saved_opt_steer_count > 0) {
            if (existing->turn_count > 0 && existing->turns[existing->turn_count - 1].running) {
                mcode_turn *ct = &existing->turns[existing->turn_count - 1];
                existing->remote_pending_steer_base_blocks = ct->block_count;
                int need = ct->block_count + saved_opt_steer_count;
                if (need > ct->block_cap) {
                    int ncap = ct->block_cap ? ct->block_cap : 8;
                    while (ncap < need) ncap *= 2;
                    mcode_block *grown = (mcode_block *)realloc(ct->blocks, (size_t)ncap * sizeof *grown);
                    if (grown) {
                        ct->blocks = grown;
                        ct->block_cap = ncap;
                    }
                }
                if (ct->block_count + saved_opt_steer_count <= ct->block_cap) {
                    for (int si = 0; si < saved_opt_steer_count; ++si) {
                        ct->blocks[ct->block_count++] = saved_opt_steers[si];
                    }
                    if (!existing->status_text[0] && saved_status[0]) {
                        snprintf(existing->status_text, sizeof existing->status_text, "%s", saved_status);
                    }
                } else {
                    for (int si = 0; si < saved_opt_steer_count; ++si) {
                        block_free_fields(&saved_opt_steers[si]);
                    }
                    existing->remote_pending_steer_req[0] = '\0';
                    existing->remote_pending_steer_base_blocks = 0;
                }
            } else {
                for (int si = 0; si < saved_opt_steer_count; ++si) {
                    block_free_fields(&saved_opt_steers[si]);
                }
                existing->remote_pending_steer_req[0] = '\0';
                existing->remote_pending_steer_base_blocks = 0;
            }
            free(saved_opt_steers);
        }

        if (strcmp(store->selected_thread_id, existing->id) == 0 &&
            (existing->scroll_at_bottom || !existing->has_scroll_y)) {
            existing->scroll_to_bottom_frames = 2;
        }
        if (was_running && !existing->remote_running &&
            strcmp(store->selected_thread_id, existing->id) != 0) {
            existing->has_unread = true;
        }
    } else {
        bool keep_pending_turn = (existing->remote_pending_turn_req[0] != '\0');
        bool keep_pending_queue = (existing->remote_pending_queue_req[0] != '\0');
        char saved_status[sizeof existing->status_text] = "";
        bool saved_turns_loaded = existing->turns_loaded;
        int saved_stored_turns = existing->stored_turn_count;
        int saved_remote_qcount = existing->remote_queued_count;
        if (keep_pending_turn) {
            snprintf(saved_status, sizeof saved_status, "%s", existing->status_text);
        }
        mcode_remote_apply_thread_header(existing, tobj, worker_id, worker_name);
        if (keep_pending_queue || !worker_supports_queue) {
            existing->remote_queued_count = saved_remote_qcount;
        }
        if (keep_pending_turn) {
            existing->remote_running = true;
            if (saved_status[0]) {
                snprintf(existing->status_text, sizeof existing->status_text, "%s", saved_status);
            }
            existing->turns_loaded = saved_turns_loaded;
            if (existing->stored_turn_count < saved_stored_turns) {
                existing->stored_turn_count = saved_stored_turns;
            }
        } else if (prev_turns == 0 && !existing->remote_hydrated) {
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

static uint64_t hash_projects_order(yyjson_val *projs) {
    uint64_t h = 14695981039346656037ULL;
    size_t i = 0, max = 0;
    yyjson_val *pv = NULL;
    yyjson_arr_foreach(projs, i, max, pv) {
        const char *rid = jstr_or(pv, "id", "");
        for (const unsigned char *s = (const unsigned char *)rid; *s; ++s) {
            h ^= (uint64_t)*s;
            h *= 1099511628211ULL;
        }
        h ^= 0xffULL;
        h *= 1099511628211ULL;
    }
    return h;
}

static void align_worker_projects_order(mcode_store *store, const char *worker_id,
                                        yyjson_val *projs) {
    int scan = 0;
    size_t i = 0, max = 0;
    yyjson_val *pv = NULL;
    yyjson_arr_foreach(projs, i, max, pv) {
        const char *rid = jstr_or(pv, "id", "");
        if (!rid[0]) continue;
        while (scan < store->project_count &&
               (!mcode_project_is_remote(&store->projects[scan]) ||
                strcmp(store->projects[scan].remote_worker_id, worker_id) != 0)) {
            ++scan;
        }
        if (scan >= store->project_count) break;
        int found = -1;
        for (int pi = scan; pi < store->project_count; ++pi) {
            const mcode_project *p = &store->projects[pi];
            if (mcode_project_is_remote(p) &&
                strcmp(p->remote_worker_id, worker_id) == 0 &&
                strcmp(p->remote_project_id, rid) == 0) {
                found = pi;
                break;
            }
        }
        if (found >= 0) {
            if (found != scan) {
                mcode_project tmp = store->projects[scan];
                store->projects[scan] = store->projects[found];
                store->projects[found] = tmp;
                store->revision++;
            }
            ++scan;
        }
    }
}

static void rollback_pending_draft_create(mcode_remote_client *rc, mcode_store *store,
                                          const char *worker_id) {
    if (!rc || !rc->pending_select_req[0]) return;
    if (rc->pending_draft_id[0]) {
        mcode_thread *dt = store ? mcode_store_find_thread(store, rc->pending_draft_id) : NULL;
        if (dt && dt->is_draft) {
            if (worker_id && strcmp(dt->remote_worker_id, worker_id) != 0) return;
            rollback_optimistic_turn(dt, true);
            if (dt->steer_pending) {
                if (dt->pending_steer.len > 0 || dt->pending_steer_images.count > 0) {
                    mcode_thread_queue_push_front_ex(
                        dt, mcode_str_cstr(&dt->pending_steer),
                        (const char *const *)dt->pending_steer_images.items,
                        dt->pending_steer_images.count);
                }
                dt->steer_pending = false;
                mcode_str_clear(&dt->pending_steer);
                mcode_image_list_clear(&dt->pending_steer_images);
            }
            if (dt->queued_count > 0) dt->queue_paused = true;
            if (rc->pending_prompt && rc->pending_prompt[0] && !dt->composer_draft[0]) {
                snprintf(dt->composer_draft, sizeof dt->composer_draft, "%s",
                         rc->pending_prompt);
            }
            if (rc->pending_images.count > 0 && dt->composer_images.count == 0) {
                mcode_image_list_copy(&dt->composer_images, &rc->pending_images);
            }
            if (store) store->revision++;
        } else if (worker_id) {
            return;
        }
    } else if (worker_id) {
        return;
    }
    rc->pending_select_req[0] = '\0';
    rc->pending_draft_id[0] = '\0';
    free(rc->pending_prompt);
    rc->pending_prompt = NULL;
    mcode_image_list_clear(&rc->pending_images);
}

static bool mark_worker_offline(mcode_remote_client *rc, mcode_store *store,
                                int widx, double now, const char *clone_err) {
    if (!rc || widx < 0 || widx >= rc->worker_count) return false;
    mcode_remote_worker *w = &rc->workers[widx];
    bool changed = false;
    if (w->online || w->state_synced || w->offline_since_mono <= 0.0) {
        if (w->online || w->offline_since_mono <= 0.0) {
            w->offline_since_mono = now;
        }
        w->online = false;
        w->state_synced = false;
        rc->worker_state_req_mono[widx] = 0.0;
        rc->worker_state_req_attempts[widx] = 0;
        changed = true;
    }
    if (rc->clone.active && strcmp(rc->clone.worker_id, w->id) == 0) {
        rc->clone.active = false;
        rc->clone.done = true;
        rc->clone.ok = false;
        snprintf(rc->clone.error, sizeof rc->clone.error, "%s",
                 clone_err ? clone_err : "Remote machine disconnected during clone.");
        changed = true;
    }
    if (rc->auth_prompt.active && strcmp(rc->auth_prompt.worker_id, w->id) == 0) {
        rc->auth_prompt.active = false;
        changed = true;
    }
    rollback_pending_draft_create(rc, store, w->id);
    if (store) {
        for (int ti = 0; ti < store->thread_count; ++ti) {
            mcode_thread *t = &store->threads[ti];
            if (!mcode_thread_is_remote(t) || t->is_draft) continue;
            if (strcmp(t->remote_worker_id, w->id) != 0) continue;
            if (!t->remote_stale || t->remote_hydrating) {
                t->remote_stale = true;
                t->remote_hydrating = false;
                changed = true;
            }
        }
    }
    return changed;
}

static bool mark_all_workers_offline(mcode_remote_client *rc, mcode_store *store) {
    if (!rc) return false;
    double now = mcode_now_mono();
    bool changed = false;
    for (int i = 0; i < rc->worker_count; ++i) {
        if (mark_worker_offline(rc, store, i, now,
                                "Connection to remote relay lost during clone.")) {
            changed = true;
        }
    }
    if (rc->clone.active) {
        rc->clone.active = false;
        rc->clone.done = true;
        rc->clone.ok = false;
        snprintf(rc->clone.error, sizeof rc->clone.error,
                 "Connection to remote relay lost during clone.");
        changed = true;
    }
    if (rc->auth_prompt.active) {
        rc->auth_prompt.active = false;
        changed = true;
    }
    rollback_pending_draft_create(rc, store, NULL);
    return changed;
}

bool mcode_remote_dismiss_worker(mcode_remote_client *rc, mcode_store *store,
                                 const char *worker_id) {
    if (!rc || !worker_id || !worker_id[0]) return false;
    int idx = -1;
    for (int i = 0; i < rc->worker_count; ++i) {
        if (strcmp(rc->workers[i].id, worker_id) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0 || rc->workers[idx].online) return false;
    if (rc->clone.active && strcmp(rc->clone.worker_id, worker_id) == 0) {
        memset(&rc->clone, 0, sizeof rc->clone);
    }
    if (rc->auth_prompt.active && strcmp(rc->auth_prompt.worker_id, worker_id) == 0) {
        rc->auth_prompt.active = false;
    }
    rollback_pending_draft_create(rc, store, worker_id);
    if (store) {
        (void)mcode_store_set_remote_worker_collapsed(store, worker_id, rc->workers[idx].collapsed);
        (void)remove_worker_mirrors(NULL, store, worker_id);
    }
    if (idx + 1 < rc->worker_count) {
        size_t tail = (size_t)(rc->worker_count - idx - 1);
        memmove(&rc->workers[idx], &rc->workers[idx + 1], tail * sizeof rc->workers[0]);
        memmove(&rc->worker_state_req_mono[idx], &rc->worker_state_req_mono[idx + 1],
                tail * sizeof rc->worker_state_req_mono[0]);
        memmove(&rc->worker_state_req_attempts[idx], &rc->worker_state_req_attempts[idx + 1],
                tail * sizeof rc->worker_state_req_attempts[0]);
    }
    rc->worker_count--;
    return true;
}

static bool clear_remote_session(mcode_remote_client *rc, mcode_store *store,
                                 bool clear_restore) {
    bool changed = false;
    rc->pending_select_req[0] = '\0';
    rc->pending_draft_id[0] = '\0';
    free(rc->pending_prompt);
    rc->pending_prompt = NULL;
    mcode_image_list_clear(&rc->pending_images);
    if (rc->clone.active) {
        rc->clone.active = false;
        rc->clone.done = true;
        rc->clone.ok = false;
        snprintf(rc->clone.error, sizeof rc->clone.error,
                 "Connection to remote relay lost during clone.");
        changed = true;
    }
    if (rc->auth_prompt.active) {
        rc->auth_prompt.active = false;
        changed = true;
    }
    if (clear_restore) {
        rc->restore_thread_id[0] = '\0';
        rc->restore_fallback_id[0] = '\0';
        rc->restore_fallback_set = false;
    }
    if (store) {
        for (int i = 0; i < rc->worker_count; ++i) {
            if (rc->workers[i].id[0]) {
                (void)mcode_store_set_remote_worker_collapsed(
                    store, rc->workers[i].id, rc->workers[i].collapsed);
            }
        }
    }
    if (remove_worker_mirrors(clear_restore ? NULL : rc, store, NULL) || rc->worker_count > 0) {
        rc->worker_count = 0;
        memset(rc->worker_state_req_mono, 0, sizeof rc->worker_state_req_mono);
        memset(rc->worker_state_req_attempts, 0, sizeof rc->worker_state_req_attempts);
        changed = true;
    }
    return changed;
}

bool mcode_remote_poll(mcode_remote_client *rc, mcode_store *store,
                       char *err_out, size_t err_cap,
                       char *select_thread_out, size_t select_thread_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    if (select_thread_out && select_thread_cap) select_thread_out[0] = '\0';
    if (!rc || !store) return false;

    mcode_mutex_lock(&rc->mu);
    bool active_cfg = rc->enabled && rc->relay_url[0] && rc->auth_key[0];
    bool reset_mirrors = rc->config_changed_clear;
    rc->config_changed_clear = false;
    mcode_mutex_unlock(&rc->mu);

    if (!active_cfg) {
        /* Drop stale inbox frames and clear mirrored state immediately instead of waiting on poll(). */
        rem_msg *stale = inbox_pop_all(rc);
        while (stale) {
            rem_msg *next = stale->next;
            free(stale->json);
            free(stale);
            stale = next;
        }
        return clear_remote_session(rc, store, true);
    }

    bool changed = false;
    if (reset_mirrors && clear_remote_session(rc, store, true)) {
        changed = true;
    }

    if (rc->restore_thread_id[0] && rc->restore_fallback_set &&
        strcmp(store->selected_thread_id, rc->restore_fallback_id) != 0) {
        rc->restore_thread_id[0] = '\0';
        rc->restore_fallback_set = false;
    }

    rem_msg *msgs = inbox_pop_all(rc);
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
            if (mark_all_workers_offline(rc, store)) changed = true;
        } else if (strcmp(type, "workers") == 0) {
            yyjson_val *arr = yyjson_obj_get(root, "workers");
            bool seen[MCODE_MAX_REMOTE_WORKERS] = {0};
            double now = mcode_now_mono();
            if (yyjson_is_arr(arr)) {
                size_t i = 0, max = 0;
                yyjson_val *wv = NULL;
                yyjson_arr_foreach(arr, i, max, wv) {
                    if (!yyjson_is_obj(wv)) continue;
                    const char *wid = jstr_or(wv, "id", "");
                    if (!wid[0]) continue;
                    mcode_remote_worker *w = find_worker_mut(rc, wid);
                    if (!w) {
                        if (rc->worker_count >= MCODE_MAX_REMOTE_WORKERS) continue;
                        int nidx = rc->worker_count++;
                        w = &rc->workers[nidx];
                        memset(w, 0, sizeof *w);
                        for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) w->cli_auth[ci] = -1;
                        w->collapsed = mcode_store_is_remote_worker_collapsed(store, wid);
                        rc->worker_state_req_mono[nidx] = 0.0;
                        rc->worker_state_req_attempts[nidx] = 0;
                    }
                    snprintf(w->id, sizeof w->id, "%s", wid);
                    snprintf(w->name, sizeof w->name, "%s", jstr_or(wv, "name", wid));
                    snprintf(w->os, sizeof w->os, "%s", jstr_or(wv, "os", ""));
                    snprintf(w->hostname, sizeof w->hostname, "%s", jstr_or(wv, "hostname", ""));
                    w->online = true;
                    w->offline_since_mono = 0.0;
                    int widx = (int)(w - rc->workers);
                    if (widx >= 0 && widx < MCODE_MAX_REMOTE_WORKERS) {
                        seen[widx] = true;
                        /* Always refresh state on relay worker-list events so in-place worker reconnects resync too */
                        bool sent = request_worker_state(rc, w->id);
                        rc->worker_state_req_mono[widx] = now;
                        rc->worker_state_req_attempts[widx] = sent ? 1 : 0;
                    }
                }
            }
            /* Keep missing workers and their cached mirrors visible as offline/reconnecting */
            for (int i = rc->worker_count - 1; i >= 0; --i) {
                if (!seen[i]) {
                    (void)mark_worker_offline(rc, store, i, now,
                                              "Remote machine disconnected during clone.");
                }
            }
            changed = true;
        } else if (strcmp(type, "state.snapshot") == 0 && from[0]) {
            mcode_remote_worker *w = find_worker_mut(rc, from);
            if (!w && rc->worker_count < MCODE_MAX_REMOTE_WORKERS) {
                int nidx = rc->worker_count++;
                w = &rc->workers[nidx];
                memset(w, 0, sizeof *w);
                for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) w->cli_auth[ci] = -1;
                snprintf(w->id, sizeof w->id, "%s", from);
                w->collapsed = mcode_store_is_remote_worker_collapsed(store, from);
                w->online = true;
                rc->worker_state_req_mono[nidx] = 0.0;
                rc->worker_state_req_attempts[nidx] = 0;
            }
            if (w) {
                w->online = true;
                w->offline_since_mono = 0.0;
                yyjson_val *wo = yyjson_obj_get(root, "worker");
                if (yyjson_is_obj(wo)) {
                    snprintf(w->name, sizeof w->name, "%s", jstr_or(wo, "name", w->id));
                    snprintf(w->os, sizeof w->os, "%s", jstr_or(wo, "os", w->os));
                    snprintf(w->hostname, sizeof w->hostname, "%s", jstr_or(wo, "hostname", w->hostname));
                    snprintf(w->app_version, sizeof w->app_version, "%s",
                             jstr_or(wo, "app_version", ""));
                    snprintf(w->default_project_dir, sizeof w->default_project_dir, "%s",
                             jstr_or(wo, "default_project_dir", ""));
                    yyjson_val *gha = yyjson_obj_get(wo, "github_auth");
                    w->github_auth = yyjson_is_int(gha) ? (int8_t)yyjson_get_int(gha) : -1;
                    snprintf(w->github_user, sizeof w->github_user, "%s",
                             jstr_or(wo, "github_user", ""));
                    yyjson_val *wrpc = yyjson_obj_get(wo, "workspace_rpc");
                    w->supports_workspace_rpc = yyjson_is_bool(wrpc) && yyjson_get_bool(wrpc);
                    yyjson_val *trpc = yyjson_obj_get(wo, "terminal_rpc");
                    w->supports_terminal_rpc = yyjson_is_bool(trpc) && yyjson_get_bool(trpc);
                    yyjson_val *irpc = yyjson_obj_get(wo, "image_rpc");
                    w->supports_image_rpc = yyjson_is_bool(irpc) && yyjson_get_bool(irpc);
                    yyjson_val *pirpc = yyjson_obj_get(wo, "prompt_image_rpc");
                    w->supports_prompt_image_rpc = yyjson_is_bool(pirpc) && yyjson_get_bool(pirpc);
                    yyjson_val *pcrpc = yyjson_obj_get(wo, "project_config_rpc");
                    w->supports_project_config_rpc = yyjson_is_bool(pcrpc) && yyjson_get_bool(pcrpc);
                    yyjson_val *aurpc = yyjson_obj_get(wo, "app_update_rpc");
                    w->supports_app_update_rpc = yyjson_is_bool(aurpc) && yyjson_get_bool(aurpc);
                    yyjson_val *qrpc = yyjson_obj_get(wo, "queue_rpc");
                    w->supports_queue_rpc = yyjson_is_bool(qrpc) && yyjson_get_bool(qrpc);
                    yyjson_val *csu = yyjson_obj_get(wo, "can_self_update");
                    w->can_self_update = yyjson_is_bool(csu) && yyjson_get_bool(csu);
                    w->app_update_state = parse_app_update_state(jstr_or(wo, "app_update_state", ""));
                    snprintf(w->app_update_target, sizeof w->app_update_target, "%s",
                             jstr_or(wo, "app_update_target", ""));
                    snprintf(w->app_update_error, sizeof w->app_update_error, "%s",
                             jstr_or(wo, "app_update_error", ""));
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
                {
                    int widx = (int)(w - rc->workers);
                    if (widx >= 0 && widx < MCODE_MAX_REMOTE_WORKERS) {
                        rc->worker_state_req_attempts[widx] = 0;
                    }
                }

                /* Track live project/thread IDs to prune removed ones */
                yyjson_val *projs = yyjson_obj_get(root, "projects");
                yyjson_val *thrs = yyjson_obj_get(root, "threads");

                if (yyjson_is_arr(projs)) {
                    int count_before = store->project_count;
                    size_t i = 0, max = 0;
                    yyjson_val *pv = NULL;
                    yyjson_arr_foreach(projs, i, max, pv) {
                        (void)upsert_remote_project(store, pv, w->id, w->name, req_id);
                    }
                    bool any_added = (store->project_count > count_before);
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
                        if (!found) {
                            (void)mcode_store_set_remote_project_collapsed(store, p->id, false);
                            mcode_store_remove_project(store, p->id);
                        }
                    }
                    /* Prune persisted collapse entries for projects deleted from this worker */
                    {
                        char wprefix[MCODE_ID_MAX + 8];
                        snprintf(wprefix, sizeof wprefix, "rem:%s:", w->id);
                        size_t wplen = strlen(wprefix);
                        for (int ci = store->collapsed_remote_project_count - 1; ci >= 0; --ci) {
                            char cid[MCODE_ID_MAX];
                            snprintf(cid, sizeof cid, "%s", store->collapsed_remote_projects[ci]);
                            if (strncmp(cid, wprefix, wplen) != 0) continue;
                            bool found = false;
                            yyjson_arr_foreach(projs, i, max, pv) {
                                char lid[MCODE_ID_MAX];
                                mcode_remote_make_local_id(w->id, jstr_or(pv, "id", ""),
                                                           lid, sizeof lid);
                                if (strcmp(lid, cid) == 0) {
                                    found = true;
                                    break;
                                }
                            }
                            if (!found) {
                                (void)mcode_store_set_remote_project_collapsed(store, cid, false);
                            }
                        }
                    }
                    /* Follow worker order whenever the worker's list/order changed, without
                     * letting an unchanged snapshot undo an optimistic local promotion. */
                    uint64_t order_hash = hash_projects_order(projs);
                    if (!w->has_projects_order || any_added || order_hash != w->projects_order_hash) {
                        align_worker_projects_order(store, w->id, projs);
                        w->has_projects_order = true;
                        w->projects_order_hash = order_hash;
                    }
                }

                if (yyjson_is_arr(thrs)) {
                    double now = mcode_now_mono();
                    size_t i = 0, max = 0;
                    yyjson_val *tv = NULL;
                    yyjson_arr_foreach(thrs, i, max, tv) {
                        const char *rtid = jstr_or(tv, "id", "");
                        bool had_hydrated = false;
                        int64_t prev_updated_at = 0;
                        int prev_turns = 0;
                        bool prev_running = false;
                        int prev_queued = 0;
                        bool prev_steer_pending = false;
                        if (rtid[0]) {
                            char lid[MCODE_ID_MAX];
                            mcode_remote_make_local_id(w->id, rtid, lid, sizeof lid);
                            mcode_thread *ex = mcode_store_find_thread(store, lid);
                            if (ex && ex->remote_hydrated &&
                                !ex->remote_pending_turn_req[0] &&
                                !ex->remote_pending_steer_req[0] &&
                                !ex->remote_pending_queue_req[0]) {
                                had_hydrated = true;
                                prev_updated_at = ex->updated_at;
                                prev_turns = ex->stored_turn_count;
                                prev_running = ex->remote_running;
                                prev_queued = ex->remote_queued_count;
                                prev_steer_pending = ex->steer_pending;
                            }
                        }
                        mcode_thread *mt = upsert_remote_thread(store, tv, w->id, w->name, false, NULL,
                                                                w->supports_queue_rpc);
                        if (!mt) continue;
                        yyjson_val *spv = yyjson_obj_get(tv, "steer_pending");
                        bool steer_pending_changed = yyjson_is_bool(spv) &&
                                                     (yyjson_get_bool(spv) != prev_steer_pending);
                        bool header_changed = had_hydrated &&
                            (mt->updated_at != prev_updated_at ||
                             mt->stored_turn_count != prev_turns ||
                             mt->remote_running != prev_running ||
                             mt->remote_queued_count != prev_queued ||
                             steer_pending_changed);
                        if (rc->restore_thread_id[0] && strcmp(mt->id, rc->restore_thread_id) == 0) {
                            if (select_thread_out && select_thread_cap && !select_thread_out[0] &&
                                (!rc->restore_fallback_set ||
                                 strcmp(store->selected_thread_id, rc->restore_fallback_id) == 0)) {
                                snprintf(select_thread_out, select_thread_cap, "%s", mt->id);
                            }
                            rc->restore_thread_id[0] = '\0';
                            rc->restore_fallback_set = false;
                        }
                        if (strcmp(store->selected_thread_id, mt->id) == 0) {
                            if (((!mt->remote_hydrated || mt->remote_stale) &&
                                 (!mt->remote_hydrating || (now - mt->remote_hydrate_req_mono) >= 1.5)) ||
                                header_changed) {
                                if (mcode_remote_fetch_thread(rc, w->id, mt->remote_thread_id)) {
                                    mt->remote_hydrating = true;
                                    mt->remote_hydrate_req_mono = now;
                                } else {
                                    mt->remote_hydrating = false;
                                }
                            }
                        } else if (header_changed) {
                            mt->remote_stale = true;
                            mt->remote_hydrating = false;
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
                bool was_running = false;
                const char *rtid = jstr_or(tobj, "id", "");
                if (rtid[0]) {
                    char lid[MCODE_ID_MAX];
                    mcode_remote_make_local_id(from, rtid, lid, sizeof lid);
                    mcode_thread *prev = mcode_store_find_thread(store, lid);
                    if (prev) was_running = prev->remote_running;
                }
                mcode_thread *mt = upsert_remote_thread(store, tobj, from, wname, true, req_id,
                                                        w ? w->supports_queue_rpc : true);
                if (mt && was_running && !mt->remote_running) {
                    const mcode_project *mp = mcode_store_find_project(store, mt->project_id);
                    if (mp && mp->remote_project_id[0]) {
                        mcode_remote_ws_event tev;
                        memset(&tev, 0, sizeof tev);
                        tev.kind = MCODE_REM_WS_TURN_FINISHED;
                        snprintf(tev.ws.worker_id, sizeof tev.ws.worker_id, "%s", from);
                        snprintf(tev.ws.project_id, sizeof tev.ws.project_id, "%s", mp->remote_project_id);
                        snprintf(tev.ws.thread_id, sizeof tev.ws.thread_id, "%s", mt->remote_thread_id);
                        tev.ok = true;
                        ws_event_push(rc, &tev);
                    }
                }
                if (mt && req_id[0] && strcmp(req_id, rc->pending_select_req) == 0) {
                    double draft_started_mono = 0.0;
                    bool draft_has_steer = false;
                    mcode_str draft_steer_text;
                    mcode_image_list draft_steer_imgs;
                    mcode_str_init(&draft_steer_text);
                    mcode_image_list_init(&draft_steer_imgs);
                    bool draft_queue_paused = false;
                    int draft_q_count = 0;
                    mcode_queued_msg *draft_q = NULL;
                    if (rc->pending_draft_id[0]) {
                        mcode_thread *dt = mcode_store_find_thread(store, rc->pending_draft_id);
                        if (dt && dt->is_draft) {
                            if (!mt->composer_draft[0] && dt->composer_draft[0]) {
                                snprintf(mt->composer_draft, sizeof mt->composer_draft, "%s",
                                         dt->composer_draft);
                            }
                            if (mt->composer_images.count == 0 && dt->composer_images.count > 0) {
                                mcode_image_list_copy(&mt->composer_images, &dt->composer_images);
                            }
                            if (dt->turn_count > 0 && dt->turns[0].optimistic &&
                                dt->turns[0].started_mono > 0.0) {
                                draft_started_mono = dt->turns[0].started_mono;
                            }
                            if (dt->steer_pending &&
                                (dt->pending_steer.len > 0 || dt->pending_steer_images.count > 0)) {
                                draft_has_steer = true;
                                mcode_str_set(&draft_steer_text, mcode_str_cstr(&dt->pending_steer));
                                mcode_image_list_copy(&draft_steer_imgs, &dt->pending_steer_images);
                                dt->steer_pending = false;
                                mcode_str_clear(&dt->pending_steer);
                                mcode_image_list_clear(&dt->pending_steer_images);
                            }
                            if (dt->queued_count > 0) {
                                draft_q = dt->queued_msgs;
                                draft_q_count = dt->queued_count;
                                draft_queue_paused = dt->queue_paused;
                                dt->queued_msgs = NULL;
                                dt->queued_count = 0;
                                dt->queued_cap = 0;
                                dt->queue_paused = false;
                            }
                        }
                    }
                    if (draft_started_mono > 0.0 && mt->turn_count > 0 && mt->turns[0].running) {
                        mt->turns[0].started_mono = draft_started_mono;
                    }
                    /* Fallback for older workers that ignore `prompt` on `thread.create`. */
                    if (((rc->pending_prompt && rc->pending_prompt[0]) || rc->pending_images.count > 0) &&
                        mt->turn_count == 0 && !mt->remote_running) {
                        char start_req[32] = "";
                        if (mcode_remote_start_turn(rc, mt,
                                                    rc->pending_prompt ? rc->pending_prompt : "",
                                                    (const char *const *)rc->pending_images.items,
                                                    rc->pending_images.count,
                                                    start_req, sizeof start_req, NULL, 0)) {
                            mcode_remote_begin_optimistic_turn(
                                mt,
                                rc->pending_prompt ? rc->pending_prompt : "",
                                (const char *const *)rc->pending_images.items,
                                rc->pending_images.count,
                                start_req);
                            if (draft_started_mono > 0.0 && mt->turn_count > 0) {
                                mt->turns[0].started_mono = draft_started_mono;
                            }
                        }
                    }
                    if (draft_has_steer) {
                        char sreq[32] = "";
                        if (mcode_remote_steer_turn(rc, mt, mcode_str_cstr(&draft_steer_text),
                                                    (const char *const *)draft_steer_imgs.items,
                                                    draft_steer_imgs.count,
                                                    sreq, sizeof sreq, NULL, 0)) {
                            if (mt->remote_running) {
                                mcode_remote_begin_optimistic_steer(
                                    mt, mcode_str_cstr(&draft_steer_text),
                                    (const char *const *)draft_steer_imgs.items,
                                    draft_steer_imgs.count, sreq);
                            } else {
                                mcode_remote_begin_optimistic_turn(
                                    mt, mcode_str_cstr(&draft_steer_text),
                                    (const char *const *)draft_steer_imgs.items,
                                    draft_steer_imgs.count, sreq);
                            }
                        }
                    }
                    if (draft_q_count > 0 && draft_q) {
                        bool wk_queue = mcode_remote_worker_supports_queue(rc, mt->remote_worker_id);
                        for (int qi = 0; qi < draft_q_count; ++qi) {
                            const char *qtxt = mcode_str_cstr(&draft_q[qi].text);
                            const char *const *qimgs = (const char *const *)draft_q[qi].images.items;
                            int qimg_n = draft_q[qi].images.count;
                            mcode_queued_msg *qm = mcode_thread_queue_push_ex(mt, qtxt, qimgs, qimg_n);
                            if (qm) {
                                if (draft_q[qi].id[0]) snprintf(qm->id, sizeof qm->id, "%s", draft_q[qi].id);
                                if (draft_q[qi].created_at > 0) qm->created_at = draft_q[qi].created_at;
                                if (wk_queue) {
                                    char qreq[32] = "";
                                    if (mcode_remote_queue_push(rc, mt, qm->id, qtxt, qimgs, qimg_n,
                                                                qreq, sizeof qreq, NULL, 0)) {
                                        snprintf(mt->remote_pending_queue_req,
                                                 sizeof mt->remote_pending_queue_req, "%s", qreq);
                                    }
                                }
                            }
                            mcode_str_free(&draft_q[qi].text);
                            mcode_image_list_free(&draft_q[qi].images);
                        }
                        free(draft_q);
                        mt->queue_paused = draft_queue_paused && !mt->remote_running;
                        mt->remote_queued_count = mt->queued_count;
                    }
                    mcode_str_free(&draft_steer_text);
                    mcode_image_list_free(&draft_steer_imgs);
                    bool should_select = !rc->pending_draft_id[0] ||
                                         strcmp(store->selected_thread_id, rc->pending_draft_id) == 0;
                    if (should_select) {
                        mt->scroll_to_bottom_frames = 3;
                        if (select_thread_out && select_thread_cap) {
                            snprintf(select_thread_out, select_thread_cap, "%s", mt->id);
                        }
                    }
                    rc->pending_select_req[0] = '\0';
                    rc->pending_draft_id[0] = '\0';
                    free(rc->pending_prompt);
                    rc->pending_prompt = NULL;
                    mcode_image_list_clear(&rc->pending_images);
                }
                changed = true;
            }
        } else if (strcmp(type, "notice") == 0) {
            const char *msg = jstr_or(root, "message", "");
            const char *tone = jstr_or(root, "tone", "info");
            if (msg[0]) {
                cui_tone nt = CUI_TONE_INFO;
                if (strcmp(tone, "success") == 0) nt = CUI_TONE_SUCCESS;
                else if (strcmp(tone, "danger") == 0) nt = CUI_TONE_DANGER;
                else if (strcmp(tone, "warning") == 0) nt = CUI_TONE_WARNING;
                remote_push_notice(rc, msg, nt);
                changed = true;
            }
        } else if (strcmp(type, "auth.login_prompt") == 0 && from[0]) {
            const mcode_remote_worker *w = mcode_remote_find_worker(rc, from);
            yyjson_val *av = yyjson_obj_get(root, "agent");
            int ag = yyjson_is_int(av) ? yyjson_get_int(av) : (int)APP_AGENT_AGY;
            if (ag >= 0 && ag < APP_AGENT_COUNT) {
                rc->auth_prompt.active = true;
                snprintf(rc->auth_prompt.worker_id, sizeof rc->auth_prompt.worker_id, "%s", from);
                snprintf(rc->auth_prompt.worker_name, sizeof rc->auth_prompt.worker_name, "%s",
                         w ? w->name : from);
                rc->auth_prompt.agent = (app_agent_kind)ag;
                snprintf(rc->auth_prompt.url, sizeof rc->auth_prompt.url, "%s", jstr_or(root, "url", ""));
                snprintf(rc->auth_prompt.code, sizeof rc->auth_prompt.code, "%s", jstr_or(root, "code", ""));
                yyjson_val *nc = yyjson_obj_get(root, "needs_code");
                rc->auth_prompt.needs_code = yyjson_is_bool(nc) ? yyjson_get_bool(nc) : true;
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
            remote_push_notice(rc, msg, ok ? CUI_TONE_SUCCESS : CUI_TONE_DANGER);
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
        } else if (strcmp(type, "ws.status_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_STATUS;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            yyjson_val *igv = yyjson_obj_get(root, "is_git_repo");
            ev.is_git_repo = yyjson_is_bool(igv) && yyjson_get_bool(igv);
            yyjson_val *tav = yyjson_obj_get(root, "total_added");
            yyjson_val *trv = yyjson_obj_get(root, "total_removed");
            ev.total_added = yyjson_is_int(tav) ? yyjson_get_int(tav) : 0;
            ev.total_removed = yyjson_is_int(trv) ? yyjson_get_int(trv) : 0;
            mcode_remote_parse_sync_status(yyjson_obj_get(root, "sync"), &ev.sync);

            yyjson_val *farr = yyjson_obj_get(root, "files");
            if (yyjson_is_arr(farr) && yyjson_arr_size(farr) > 0) {
                size_t fn = yyjson_arr_size(farr);
                if (fn > 8192) fn = 8192;
                ev.files = calloc(fn, sizeof *ev.files);
                if (ev.files) {
                    size_t i = 0, max = 0;
                    yyjson_val *fv = NULL;
                    yyjson_arr_foreach(farr, i, max, fv) {
                        if ((size_t)ev.file_count >= fn) break;
                        if (mcode_remote_parse_diff_file(fv, &ev.files[ev.file_count])) {
                            ev.file_count++;
                        }
                    }
                }
            }
            yyjson_val *igarr = yyjson_obj_get(root, "ignored");
            if (yyjson_is_arr(igarr) && yyjson_arr_size(igarr) > 0) {
                size_t in = yyjson_arr_size(igarr);
                if (in > 4096) in = 4096;
                ev.ignored_paths = calloc(in, sizeof *ev.ignored_paths);
                if (ev.ignored_paths) {
                    size_t i = 0, max = 0;
                    yyjson_val *iv = NULL;
                    yyjson_arr_foreach(igarr, i, max, iv) {
                        if ((size_t)ev.ignored_count >= in) break;
                        if (!yyjson_is_str(iv)) continue;
                        snprintf(ev.ignored_paths[ev.ignored_count],
                                 sizeof ev.ignored_paths[0], "%s", yyjson_get_str(iv));
                        ev.ignored_count++;
                    }
                }
            }
            yyjson_val *darr = yyjson_obj_get(root, "dirs");
            if (yyjson_is_arr(darr) && yyjson_arr_size(darr) > 0) {
                size_t dn = yyjson_arr_size(darr);
                if (dn > 128) dn = 128;
                ev.dirs = calloc(dn, sizeof *ev.dirs);
                if (ev.dirs) {
                    size_t i = 0, max = 0;
                    yyjson_val *dv = NULL;
                    yyjson_arr_foreach(darr, i, max, dv) {
                        if ((size_t)ev.dir_count >= dn) break;
                        if (!yyjson_is_obj(dv)) continue;
                        mcode_dir_listing *dl = &ev.dirs[ev.dir_count];
                        snprintf(dl->rel_path, sizeof dl->rel_path, "%s", jstr_or(dv, "path", ""));
                        dl->entry_count = mcode_remote_parse_dir_entries(
                            yyjson_obj_get(dv, "entries"), &dl->entries);
                        ev.dir_count++;
                    }
                }
            }
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "fs.list_dir_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_LIST_DIR;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            snprintf(ev.rel_path, sizeof ev.rel_path, "%s", jstr_or(root, "rel_path", ""));
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            if (ev.ok) {
                ev.entry_count = mcode_remote_parse_dir_entries(
                    yyjson_obj_get(root, "entries"), &ev.entries);
            }
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "fs.read_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_FILE_READ;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            snprintf(ev.rel_path, sizeof ev.rel_path, "%s", jstr_or(root, "rel_path", ""));
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            yyjson_val *bv = yyjson_obj_get(root, "is_binary");
            yyjson_val *trv = yyjson_obj_get(root, "truncated");
            ev.is_binary = yyjson_is_bool(bv) && yyjson_get_bool(bv);
            ev.truncated = yyjson_is_bool(trv) && yyjson_get_bool(trv);
            yyjson_val *szv = yyjson_obj_get(root, "file_size");
            yyjson_val *msv = yyjson_obj_get(root, "mtime_sec");
            yyjson_val *mnsv = yyjson_obj_get(root, "mtime_nsec");
            ev.file_size = yyjson_is_sint(szv) ? yyjson_get_sint(szv) : (yyjson_is_uint(szv) ? (int64_t)yyjson_get_uint(szv) : 0);
            ev.mtime_sec = yyjson_is_sint(msv) ? yyjson_get_sint(msv) : (yyjson_is_uint(msv) ? (int64_t)yyjson_get_uint(msv) : 0);
            ev.mtime_nsec = yyjson_is_sint(mnsv) ? yyjson_get_sint(mnsv) : (yyjson_is_uint(mnsv) ? (int64_t)yyjson_get_uint(mnsv) : 0);
            yyjson_val *tv = yyjson_obj_get(root, "text");
            if (ev.ok && yyjson_is_str(tv)) {
                size_t tl = yyjson_get_len(tv);
                ev.text = malloc(tl + 1);
                if (ev.text) {
                    memcpy(ev.text, yyjson_get_str(tv), tl);
                    ev.text[tl] = '\0';
                    ev.text_len = tl;
                }
            }
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "fs.read_image_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_IMAGE_READ;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            yyjson_val *nmv = yyjson_obj_get(root, "not_modified");
            ev.not_modified = yyjson_is_bool(nmv) && yyjson_get_bool(nmv);
            yyjson_val *szv = yyjson_obj_get(root, "file_size");
            yyjson_val *msv = yyjson_obj_get(root, "mtime_sec");
            yyjson_val *mnsv = yyjson_obj_get(root, "mtime_nsec");
            ev.file_size = yyjson_is_sint(szv) ? yyjson_get_sint(szv) : (yyjson_is_uint(szv) ? (int64_t)yyjson_get_uint(szv) : 0);
            ev.mtime_sec = yyjson_is_sint(msv) ? yyjson_get_sint(msv) : (yyjson_is_uint(msv) ? (int64_t)yyjson_get_uint(msv) : 0);
            ev.mtime_nsec = yyjson_is_sint(mnsv) ? yyjson_get_sint(mnsv) : (yyjson_is_uint(mnsv) ? (int64_t)yyjson_get_uint(mnsv) : 0);
            yyjson_val *civ = yyjson_obj_get(root, "chunk_index");
            yyjson_val *ccv = yyjson_obj_get(root, "chunk_count");
            ev.chunk_index = yyjson_is_int(civ) ? yyjson_get_int(civ) : 0;
            ev.chunk_count = yyjson_is_int(ccv) ? yyjson_get_int(ccv) : 1;
            if (ev.ok && !ev.not_modified) {
                yyjson_val *dv = yyjson_obj_get(root, "data");
                size_t raw_len = 0;
                uint8_t *raw = yyjson_is_str(dv)
                    ? mcode_b64_decode_alloc(yyjson_get_str(dv), yyjson_get_len(dv), 2 * 1024 * 1024, &raw_len)
                    : NULL;
                if (raw) { ev.text = (char *)raw; ev.text_len = raw_len; }
                else { ev.ok = false; }
            }
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "fs.write_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_FILE_WRITE;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            snprintf(ev.rel_path, sizeof ev.rel_path, "%s", jstr_or(root, "rel_path", ""));
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            yyjson_val *cfv = yyjson_obj_get(root, "conflict");
            yyjson_val *dlv = yyjson_obj_get(root, "deleted");
            ev.conflict = yyjson_is_bool(cfv) && yyjson_get_bool(cfv);
            ev.deleted = yyjson_is_bool(dlv) && yyjson_get_bool(dlv);
            yyjson_val *szv = yyjson_obj_get(root, "file_size");
            yyjson_val *msv = yyjson_obj_get(root, "mtime_sec");
            yyjson_val *mnsv = yyjson_obj_get(root, "mtime_nsec");
            ev.file_size = yyjson_is_sint(szv) ? yyjson_get_sint(szv) : (yyjson_is_uint(szv) ? (int64_t)yyjson_get_uint(szv) : 0);
            ev.mtime_sec = yyjson_is_sint(msv) ? yyjson_get_sint(msv) : (yyjson_is_uint(msv) ? (int64_t)yyjson_get_uint(msv) : 0);
            ev.mtime_nsec = yyjson_is_sint(mnsv) ? yyjson_get_sint(mnsv) : (yyjson_is_uint(mnsv) ? (int64_t)yyjson_get_uint(mnsv) : 0);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "fs.op_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_FS_OP;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            snprintf(ev.op, sizeof ev.op, "%s", jstr_or(root, "op", ""));
            snprintf(ev.rel_path, sizeof ev.rel_path, "%s", jstr_or(root, "rel_path", ""));
            snprintf(ev.new_path, sizeof ev.new_path, "%s", jstr_or(root, "new_path", ""));
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            yyjson_val *fc = yyjson_obj_get(root, "failed_count");
            ev.failed_count = yyjson_is_int(fc) ? yyjson_get_int(fc) : 0;
            yyjson_val *darr = yyjson_obj_get(root, "deleted_paths");
            if (yyjson_is_arr(darr) && yyjson_arr_size(darr) > 0) {
                size_t dn = yyjson_arr_size(darr);
                if (dn > 256) dn = 256;
                ev.deleted_paths = calloc(dn, sizeof *ev.deleted_paths);
                if (ev.deleted_paths) {
                    size_t i = 0, max = 0;
                    yyjson_val *dv = NULL;
                    yyjson_arr_foreach(darr, i, max, dv) {
                        if ((size_t)ev.deleted_count >= dn) break;
                        if (!yyjson_is_str(dv)) continue;
                        snprintf(ev.deleted_paths[ev.deleted_count],
                                 sizeof ev.deleted_paths[0], "%s", yyjson_get_str(dv));
                        ev.deleted_count++;
                    }
                }
            }
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "fs.list_files_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_LIST_FILES;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            yyjson_val *farr = yyjson_obj_get(root, "files");
            if (ev.ok && yyjson_is_arr(farr) && yyjson_arr_size(farr) > 0) {
                size_t fn = yyjson_arr_size(farr);
                if (fn > 4096) fn = 4096;
                ev.paths = calloc(fn, sizeof *ev.paths);
                if (ev.paths) {
                    size_t i = 0, max = 0;
                    yyjson_val *fv = NULL;
                    yyjson_arr_foreach(farr, i, max, fv) {
                        if ((size_t)ev.path_count >= fn) break;
                        if (!yyjson_is_str(fv)) continue;
                        snprintf(ev.paths[ev.path_count], sizeof ev.paths[0], "%s", yyjson_get_str(fv));
                        ev.path_count++;
                    }
                }
            }
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "fs.search_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_SEARCH;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            snprintf(ev.query, sizeof ev.query, "%s", jstr_or(root, "query", ""));
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            yyjson_val *harr = yyjson_obj_get(root, "hits");
            if (ev.ok && yyjson_is_arr(harr) && yyjson_arr_size(harr) > 0) {
                size_t hn = yyjson_arr_size(harr);
                if (hn > 200) hn = 200;
                ev.hits = calloc(hn, sizeof *ev.hits);
                if (ev.hits) {
                    size_t i = 0, max = 0;
                    yyjson_val *hv = NULL;
                    yyjson_arr_foreach(harr, i, max, hv) {
                        if ((size_t)ev.hit_count >= hn) break;
                        if (mcode_remote_parse_search_hit(hv, &ev.hits[ev.hit_count])) {
                            ev.hit_count++;
                        }
                    }
                }
            }
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "fs.replace_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_REPLACE;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            yyjson_val *fc = yyjson_obj_get(root, "files_changed");
            yyjson_val *rp = yyjson_obj_get(root, "replacements");
            yyjson_val *sk = yyjson_obj_get(root, "files_skipped");
            ev.replace_res.files_changed = yyjson_is_int(fc) ? yyjson_get_int(fc) : 0;
            ev.replace_res.replacements = yyjson_is_int(rp) ? yyjson_get_int(rp) : 0;
            ev.replace_res.files_skipped = yyjson_is_int(sk) ? yyjson_get_int(sk) : 0;
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "git.diff_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_GIT_DIFF;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            snprintf(ev.rel_path, sizeof ev.rel_path, "%s", jstr_or(root, "rel_path", ""));
            yyjson_val *sv = yyjson_obj_get(root, "staged");
            ev.staged = yyjson_is_bool(sv) && yyjson_get_bool(sv);
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            if (ev.ok) {
                yyjson_val *ov = yyjson_obj_get(root, "old_text");
                yyjson_val *nv = yyjson_obj_get(root, "new_text");
                ev.old_text = strdup(yyjson_is_str(ov) ? yyjson_get_str(ov) : "");
                ev.new_text = strdup(yyjson_is_str(nv) ? yyjson_get_str(nv) : "");
            }
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "git.action_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_GIT_ACTION;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            snprintf(ev.op, sizeof ev.op, "%s", jstr_or(root, "action", ""));
            snprintf(ev.rel_path, sizeof ev.rel_path, "%s", jstr_or(root, "rel_path", ""));
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.message, sizeof ev.message, "%s", jstr_or(root, "message", ""));
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            yyjson_val *sov = yyjson_obj_get(root, "started_op");
            ev.started_op = yyjson_is_bool(sov) && yyjson_get_bool(sov);
            ev.op_kind = mcode_remote_git_op_from_name(jstr_or(root, "op", ""));
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "git.op_done") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_GIT_OP_DONE;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            ev.op_kind = mcode_remote_git_op_from_name(jstr_or(root, "op", ""));
            snprintf(ev.message, sizeof ev.message, "%s", jstr_or(root, "message", ""));
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "git.tools_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_GIT_TOOLS;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            if (ev.ok) {
                yyjson_val *barr = yyjson_obj_get(root, "branches");
                if (yyjson_is_arr(barr) && yyjson_arr_size(barr) > 0) {
                    size_t bn = yyjson_arr_size(barr);
                    if (bn > 64) bn = 64;
                    ev.branches = calloc(bn, sizeof *ev.branches);
                    if (ev.branches) {
                        size_t i = 0, max = 0; yyjson_val *v = NULL;
                        yyjson_arr_foreach(barr, i, max, v) {
                            if ((size_t)ev.branch_count >= bn) break;
                            if (mcode_remote_parse_git_branch(v, &ev.branches[ev.branch_count])) ev.branch_count++;
                        }
                    }
                }
                yyjson_val *sarr = yyjson_obj_get(root, "stashes");
                if (yyjson_is_arr(sarr) && yyjson_arr_size(sarr) > 0) {
                    size_t sn = yyjson_arr_size(sarr);
                    if (sn > 32) sn = 32;
                    ev.stashes = calloc(sn, sizeof *ev.stashes);
                    if (ev.stashes) {
                        size_t i = 0, max = 0; yyjson_val *v = NULL;
                        yyjson_arr_foreach(sarr, i, max, v) {
                            if ((size_t)ev.stash_count >= sn) break;
                            if (mcode_remote_parse_git_stash(v, &ev.stashes[ev.stash_count])) ev.stash_count++;
                        }
                    }
                }
                yyjson_val *carr = yyjson_obj_get(root, "commits");
                if (yyjson_is_arr(carr) && yyjson_arr_size(carr) > 0) {
                    size_t cn = yyjson_arr_size(carr);
                    if (cn > 40) cn = 40;
                    ev.commits = calloc(cn, sizeof *ev.commits);
                    if (ev.commits) {
                        size_t i = 0, max = 0; yyjson_val *v = NULL;
                        yyjson_arr_foreach(carr, i, max, v) {
                            if ((size_t)ev.commit_count >= cn) break;
                            if (mcode_remote_parse_git_commit(v, &ev.commits[ev.commit_count])) ev.commit_count++;
                        }
                    }
                }
                yyjson_val *warr = yyjson_obj_get(root, "worktrees");
                if (yyjson_is_arr(warr) && yyjson_arr_size(warr) > 0) {
                    size_t wn = yyjson_arr_size(warr);
                    if (wn > 32) wn = 32;
                    ev.worktrees = calloc(wn, sizeof *ev.worktrees);
                    if (ev.worktrees) {
                        size_t i = 0, max = 0; yyjson_val *v = NULL;
                        yyjson_arr_foreach(warr, i, max, v) {
                            if ((size_t)ev.worktree_count >= wn) break;
                            if (mcode_remote_parse_git_worktree(v, &ev.worktrees[ev.worktree_count])) ev.worktree_count++;
                        }
                    }
                }
            }
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "git.show_commit_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_GIT_SHOW_COMMIT;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            snprintf(ev.commit_hash, sizeof ev.commit_hash, "%s", jstr_or(root, "hash", ""));
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            if (ev.ok) {
                yyjson_val *pv = yyjson_obj_get(root, "patch");
                ev.patch = strdup(yyjson_is_str(pv) ? yyjson_get_str(pv) : "");
            }
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "git.commit_ctx_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_GIT_COMMIT_CTX;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            yyjson_val *sv = yyjson_obj_get(root, "staged_only");
            ev.staged_only = yyjson_is_bool(sv) && yyjson_get_bool(sv);
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            if (ev.ok) {
                yyjson_val *cv = yyjson_obj_get(root, "context");
                ev.context = strdup(yyjson_is_str(cv) ? yyjson_get_str(cv) : "");
            }
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "git.create_pr_result") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_GIT_CREATE_PR;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            yyjson_val *apiv = yyjson_obj_get(root, "created_via_api");
            ev.created_via_api = yyjson_is_bool(apiv) && yyjson_get_bool(apiv);
            snprintf(ev.url, sizeof ev.url, "%s", jstr_or(root, "url", ""));
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "term.opened") == 0 && from[0]) {
            mcode_remote_ws_event ev;
            memset(&ev, 0, sizeof ev);
            ev.kind = MCODE_REM_WS_TERM_OPENED;
            snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
            snprintf(ev.ws.project_id, sizeof ev.ws.project_id, "%s", jstr_or(root, "project_id", ""));
            snprintf(ev.ws.thread_id, sizeof ev.ws.thread_id, "%s", jstr_or(root, "thread_id", ""));
            snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
            yyjson_val *okv = yyjson_obj_get(root, "ok");
            ev.ok = yyjson_is_bool(okv) && yyjson_get_bool(okv);
            snprintf(ev.term_id, sizeof ev.term_id, "%s", jstr_or(root, "term_id", ""));
            snprintf(ev.term_cwd, sizeof ev.term_cwd, "%s", jstr_or(root, "cwd", ""));
            snprintf(ev.error, sizeof ev.error, "%s", jstr_or(root, "error", ""));
            ws_event_push(rc, &ev);
            changed = true;
        } else if (strcmp(type, "term.output") == 0 && from[0]) {
            const char *tid = jstr_or(root, "term_id", "");
            yyjson_val *dv = yyjson_obj_get(root, "data");
            if (tid[0] && yyjson_is_str(dv)) {
                size_t b64_len = yyjson_get_len(dv);
                size_t raw_len = 0;
                uint8_t *raw = mcode_b64_decode_alloc(yyjson_get_str(dv), b64_len,
                                                      256 * 1024, &raw_len);
                if (raw && raw_len > 0) {
                    mcode_remote_ws_event ev;
                    memset(&ev, 0, sizeof ev);
                    ev.kind = MCODE_REM_WS_TERM_OUTPUT;
                    snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
                    snprintf(ev.term_id, sizeof ev.term_id, "%s", tid);
                    ev.ok = true;
                    ev.text = (char *)raw;
                    ev.text_len = raw_len;
                    ws_event_push(rc, &ev);
                    changed = true;
                } else {
                    free(raw);
                }
            }
        } else if (strcmp(type, "term.exit") == 0 && from[0]) {
            const char *tid = jstr_or(root, "term_id", "");
            if (tid[0]) {
                mcode_remote_ws_event ev;
                memset(&ev, 0, sizeof ev);
                ev.kind = MCODE_REM_WS_TERM_EXIT;
                snprintf(ev.ws.worker_id, sizeof ev.ws.worker_id, "%s", from);
                snprintf(ev.term_id, sizeof ev.term_id, "%s", tid);
                ev.ok = true;
                yyjson_val *ecv = yyjson_obj_get(root, "exit_code");
                ev.term_exit_code = yyjson_is_int(ecv) ? (int)yyjson_get_int(ecv) : -1;
                ws_event_push(rc, &ev);
                changed = true;
            }
        } else if (strcmp(type, "error") == 0) {
            const char *msg = jstr_or(root, "message", "Remote request failed.");
            const char *code = jstr_or(root, "code", "");
            bool transient_sync_offline =
                strcmp(code, "offline") == 0 &&
                (strncmp(req_id, "sg-", 3) == 0 || strncmp(req_id, "tg-", 3) == 0);
            if (strncmp(req_id, "ws-", 3) == 0) {
                mcode_remote_ws_event ev;
                memset(&ev, 0, sizeof ev);
                ev.kind = MCODE_REM_WS_ERROR;
                snprintf(ev.req_id, sizeof ev.req_id, "%s", req_id);
                ev.ok = false;
                snprintf(ev.error, sizeof ev.error, "%s", msg);
                ws_event_push(rc, &ev);
            } else if (!transient_sync_offline && err_out && err_cap) {
                snprintf(err_out, err_cap, "%s", msg);
            }
            if (strncmp(req_id, "tg-", 3) == 0 && !transient_sync_offline) {
                mcode_thread *sel = mcode_store_selected_thread(store);
                if (sel && mcode_thread_is_remote(sel) && (!sel->remote_hydrated || sel->remote_stale) &&
                    (!from[0] || strcmp(sel->remote_worker_id, from) == 0)) {
                    sel->remote_hydrating = false;
                    sel->remote_hydrated = true;
                    sel->remote_stale = false;
                    if (sel->remote_worker_id[0]) {
                        (void)request_worker_state(rc, sel->remote_worker_id);
                    }
                }
            }
            if (req_id[0]) {
                for (int pi = 0; pi < store->project_count; ++pi) {
                    mcode_project *p = &store->projects[pi];
                    if (mcode_project_is_remote(p) &&
                        strcmp(p->remote_config_pending_req, req_id) == 0) {
                        p->remote_config_pending_req[0] = '\0';
                        if (p->remote_worker_id[0]) {
                            request_worker_state(rc, p->remote_worker_id);
                        }
                    }
                }
                for (int ti = 0; ti < store->thread_count; ++ti) {
                    mcode_thread *t = &store->threads[ti];
                    if (!mcode_thread_is_remote(t)) continue;
                    bool queue_err = (t->remote_pending_queue_req[0] &&
                                      strcmp(t->remote_pending_queue_req, req_id) == 0);
                    if (t->remote_pending_turn_req[0] &&
                        strcmp(t->remote_pending_turn_req, req_id) == 0) {
                        rollback_optimistic_turn(t, !queue_err);
                        store->revision++;
                    }
                    if (t->remote_pending_steer_req[0] &&
                        strcmp(t->remote_pending_steer_req, req_id) == 0) {
                        rollback_optimistic_steer(t, !queue_err);
                        store->revision++;
                    }
                    if (queue_err) {
                        t->remote_pending_queue_req[0] = '\0';
                        if (t->remote_worker_id[0] && t->remote_thread_id[0]) {
                            (void)mcode_remote_fetch_thread(rc, t->remote_worker_id, t->remote_thread_id);
                        }
                        store->revision++;
                    }
                }
            }
            if (req_id[0] && strcmp(req_id, rc->pending_select_req) == 0) {
                rollback_pending_draft_create(rc, store, NULL);
            }
            changed = true;
        }

        yyjson_doc_free(doc);
    }

    /* Retry pending worker state syncs and selected-thread hydrations, and nudge a keepalive probe
     * when requests time out so half-open TCP drops recover quickly. */
    if (mcode_remote_get_status(rc, NULL, 0) == MCODE_REMOTE_CONNECTED) {
        double now = mcode_now_mono();
        double retry_sec = 2.5;
        mcode_mutex_lock(&rc->mu);
        int kt = rc->keepalive_timeout_ms;
        mcode_mutex_unlock(&rc->mu);
        if (kt > 0 && (double)kt / 1000.0 < retry_sec) {
            retry_sec = (double)kt / 1000.0;
            if (retry_sec < 0.15) retry_sec = 0.15;
        }

        for (int wi = 0; wi < rc->worker_count; ++wi) {
            mcode_remote_worker *w = &rc->workers[wi];
            if (!w->online || w->state_synced) continue;
            if (rc->worker_state_req_attempts[wi] == 0 ||
                (now - rc->worker_state_req_mono[wi]) >= retry_sec) {
                bool was_retry = rc->worker_state_req_attempts[wi] > 0;
                if (request_worker_state(rc, w->id)) {
                    rc->worker_state_req_mono[wi] = now;
                    rc->worker_state_req_attempts[wi]++;
                    if (was_retry) remote_request_probe(rc);
                }
            }
        }

        mcode_thread *sel = mcode_store_selected_thread(store);
        if (sel && mcode_thread_is_remote(sel) && !sel->is_draft &&
            sel->remote_thread_id[0] && (!sel->remote_hydrated || sel->remote_stale)) {
            const mcode_remote_worker *sw = mcode_remote_find_worker(rc, sel->remote_worker_id);
            if (sw && sw->online &&
                (!sel->remote_hydrating || (now - sel->remote_hydrate_req_mono) >= retry_sec)) {
                bool was_retry = sel->remote_hydrating;
                if (mcode_remote_fetch_thread(rc, sel->remote_worker_id, sel->remote_thread_id)) {
                    sel->remote_hydrating = true;
                    sel->remote_hydrate_req_mono = now;
                    changed = true;
                    if (was_retry) remote_request_probe(rc);
                } else {
                    sel->remote_hydrating = false;
                }
            }
        }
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

bool mcode_remote_update_project_config(mcode_remote_client *rc,
                                        const mcode_project *proj,
                                        char *req_id_out, size_t req_id_cap) {
    if (req_id_out && req_id_cap) req_id_out[0] = '\0';
    if (!rc || !proj || !mcode_project_is_remote(proj) || !proj->remote_project_id[0]) {
        return false;
    }
    char req[32];
    snprintf(req, sizeof req, "pc-%llu", (unsigned long long)++rc->req_seq);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "project.update_config");
    yyjson_mut_obj_add_strcpy(doc, root, "to", proj->remote_worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "req_id", req);
    yyjson_mut_obj_add_strcpy(doc, root, "project_id", proj->remote_project_id);
    mcode_remote_json_project_config(doc, root, proj);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok && req_id_out && req_id_cap) {
        snprintf(req_id_out, req_id_cap, "%s", req);
    }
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
        mcode_image_list_clear(&rc->pending_images);
    }
    return ok;
}

enum {
    MCODE_REMOTE_PROMPT_IMAGE_MAX_BYTES = 15 * 1024 * 1024,
    MCODE_REMOTE_UPLOAD_CHUNK_BYTES = 1536 * 1024,
};

static bool remote_str_is_blank(const char *s) {
    if (!s) return true;
    while (*s) {
        if (!isspace((unsigned char)*s)) return false;
        ++s;
    }
    return true;
}

static bool remote_is_abs_path(const char *p) {
    if (!p || !p[0]) return false;
    if (p[0] == '/' || p[0] == '\\') return true;
    return isalpha((unsigned char)p[0]) && p[1] == ':' && (p[2] == '/' || p[2] == '\\');
}

static const char *remote_path_basename(const char *p) {
    if (!p) return "";
    const char *sl = strrchr(p, '/');
    const char *bs = strrchr(p, '\\');
    const char *sep = (bs && (!sl || bs > sl)) ? bs : sl;
    return sep ? (sep + 1) : p;
}

static bool remote_read_local_image(const char *path, bool *out_exists,
                                    uint8_t **out_buf, size_t *out_len,
                                    char *err_out, size_t err_cap) {
    *out_exists = false;
    *out_buf = NULL;
    *out_len = 0;
    if (!remote_is_abs_path(path)) return true;

    int64_t fsz = -1;
#ifdef _WIN32
    wchar_t wp[MCODE_PATH_MAX];
    struct _stat64 st;
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, MCODE_PATH_MAX) <= 0 ||
        _wstat64(wp, &st) != 0 || (st.st_mode & _S_IFMT) != _S_IFREG) {
        return true;
    }
    fsz = (int64_t)st.st_size;
#else
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return true;
    }
    fsz = (int64_t)st.st_size;
#endif
    *out_exists = true;
    if (fsz <= 0) {
        if (err_out && err_cap) snprintf(err_out, err_cap, "Attached image file is empty.");
        return false;
    }
    if (fsz > MCODE_REMOTE_PROMPT_IMAGE_MAX_BYTES) {
        if (err_out && err_cap) snprintf(err_out, err_cap, "Attached image exceeds 15 MB limit.");
        return false;
    }

#ifdef _WIN32
    FILE *fp = _wfopen(wp, L"rb");
#else
    FILE *fp = fopen(path, "rb");
#endif
    if (!fp) {
        if (err_out && err_cap) snprintf(err_out, err_cap, "Could not read attached image.");
        return false;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf) {
        fclose(fp);
        if (err_out && err_cap) snprintf(err_out, err_cap, "Out of memory reading attached image.");
        return false;
    }
    size_t got = fread(buf, 1, (size_t)fsz, fp);
    fclose(fp);
    if (got == 0 || !mcode_image_bytes_have_magic(buf, got, path)) {
        free(buf);
        if (err_out && err_cap) snprintf(err_out, err_cap, "Unsupported or invalid image file.");
        return false;
    }
    *out_buf = buf;
    *out_len = got;
    return true;
}

typedef struct {
    bool is_local;
    const char *raw_path;
    uint8_t *buf;
    size_t len;
} remote_staged_image;

/* Validate local image files, upload them in chunks over the ordered relay stream,
 * and append the resolved "images" array to `root`.
 * shortcut: sends img.upload chunks synchronously on the caller thread like fs.write;
 *           upgrade to an async upload queue if large multi-MB uploads over slow WAN links stall UI frames. */
static bool remote_attach_prompt_images(mcode_remote_client *rc, const char *worker_id,
                                        bool blank_prompt,
                                        const char *const *images, int image_count,
                                        yyjson_mut_doc *doc, yyjson_mut_val *root,
                                        char *err_out, size_t err_cap) {
    bool has_imgs = (images && image_count > 0);
    if (!has_imgs && !blank_prompt) return true;

    const mcode_remote_worker *w = mcode_remote_find_worker(rc, worker_id);
    if (w && w->state_synced && !w->supports_prompt_image_rpc) {
        if (err_out && err_cap) {
            snprintf(err_out, err_cap,
                     "Remote host needs an Mcode update to support image prompts.");
        }
        return false;
    }
    if (!has_imgs) return true;

    remote_staged_image staged[MCODE_MAX_PROMPT_IMAGES];
    memset(staged, 0, sizeof staged);
    int staged_count = 0;
    int lim = image_count > MCODE_MAX_PROMPT_IMAGES ? MCODE_MAX_PROMPT_IMAGES : image_count;
    bool ok = true;

    for (int i = 0; i < lim; ++i) {
        if (!images[i] || !images[i][0]) continue;
        remote_staged_image *st = &staged[staged_count];
        st->raw_path = images[i];
        if (!remote_read_local_image(images[i], &st->is_local, &st->buf, &st->len,
                                     err_out, err_cap)) {
            ok = false;
            break;
        }
        staged_count++;
    }
    if (!ok) {
        for (int i = 0; i < staged_count; ++i) free(staged[i].buf);
        return false;
    }
    if (staged_count == 0) {
        if (blank_prompt) {
            if (err_out && err_cap) snprintf(err_out, err_cap, "Prompt is empty.");
            return false;
        }
        return true;
    }

    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    for (int i = 0; i < staged_count && ok; ++i) {
        if (staged[i].is_local) {
            char uid[48];
            snprintf(uid, sizeof uid, "img-%llu-%d", (unsigned long long)++rc->req_seq, i);
            const char *base = remote_path_basename(staged[i].raw_path);
            int nchunks = (int)((staged[i].len + MCODE_REMOTE_UPLOAD_CHUNK_BYTES - 1) /
                                MCODE_REMOTE_UPLOAD_CHUNK_BYTES);
            if (nchunks < 1) nchunks = 1;
            for (int ci = 0; ci < nchunks; ++ci) {
                size_t off = (size_t)ci * MCODE_REMOTE_UPLOAD_CHUNK_BYTES;
                size_t clen = (staged[i].len - off > MCODE_REMOTE_UPLOAD_CHUNK_BYTES)
                    ? MCODE_REMOTE_UPLOAD_CHUNK_BYTES : (staged[i].len - off);
                size_t b64_len = 0;
                char *b64 = mcode_b64_encode_alloc(staged[i].buf + off, clen, &b64_len);
                if (!b64) {
                    if (err_out && err_cap) snprintf(err_out, err_cap, "Out of memory encoding image.");
                    ok = false;
                    break;
                }
                yyjson_mut_doc *udoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *uroot = yyjson_mut_obj(udoc);
                yyjson_mut_doc_set_root(udoc, uroot);
                yyjson_mut_obj_add_str(udoc, uroot, "type", "img.upload");
                yyjson_mut_obj_add_strcpy(udoc, uroot, "to", worker_id);
                yyjson_mut_obj_add_strcpy(udoc, uroot, "upload_id", uid);
                if (base[0]) yyjson_mut_obj_add_strcpy(udoc, uroot, "name", base);
                yyjson_mut_obj_add_int(udoc, uroot, "chunk_index", ci);
                yyjson_mut_obj_add_int(udoc, uroot, "chunk_count", nchunks);
                yyjson_mut_obj_add_strncpy(udoc, uroot, "data", b64, b64_len);
                bool sent = send_doc(rc, udoc);
                yyjson_mut_doc_free(udoc);
                free(b64);
                if (!sent) {
                    if (err_out && err_cap) snprintf(err_out, err_cap, "Remote relay is not connected.");
                    ok = false;
                    break;
                }
            }
            if (ok) {
                yyjson_mut_val *io = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, io, "upload_id", uid);
                yyjson_mut_arr_append(arr, io);
            }
        } else {
            yyjson_mut_val *io = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, io, "path", staged[i].raw_path);
            yyjson_mut_arr_append(arr, io);
        }
    }
    for (int i = 0; i < staged_count; ++i) free(staged[i].buf);
    if (!ok) return false;
    yyjson_mut_obj_add_val(doc, root, "images", arr);
    return true;
}

bool mcode_remote_create_thread_and_start(mcode_remote_client *rc,
                                          const mcode_project *proj,
                                          const mcode_thread *draft,
                                          const char *prompt,
                                          const char *const *images, int image_count,
                                          char *err_out, size_t err_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    bool blank_prompt = remote_str_is_blank(prompt);
    bool has_imgs = (images && image_count > 0);
    if (!rc || !proj || !mcode_project_is_remote(proj) || !proj->remote_project_id[0] ||
        !draft || (blank_prompt && !has_imgs)) return false;
    if (!remote_check_worker_online(rc, proj->remote_worker_id, err_out, err_cap)) return false;
    if (!prompt) prompt = "";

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
    if (!remote_attach_prompt_images(rc, proj->remote_worker_id, blank_prompt,
                                     images, image_count, doc, root, err_out, err_cap)) {
        yyjson_mut_doc_free(doc);
        return false;
    }
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (!ok) {
        if (err_out && err_cap && !err_out[0]) {
            snprintf(err_out, err_cap, "Remote relay is not connected.");
        }
        return false;
    }
    snprintf(rc->pending_select_req, sizeof rc->pending_select_req, "%s", req);
    snprintf(rc->pending_draft_id, sizeof rc->pending_draft_id, "%s", draft->id);
    free(rc->pending_prompt);
    rc->pending_prompt = strdup(prompt);
    mcode_image_list_clear(&rc->pending_images);
    if (has_imgs) mcode_image_list_append_from(&rc->pending_images, images, image_count);
    return true;
}

bool mcode_remote_fetch_thread(mcode_remote_client *rc, const char *worker_id,
                               const char *remote_thread_id) {
    if (!rc || !worker_id || !worker_id[0] || !remote_thread_id || !remote_thread_id[0]) return false;
    char req[32];
    snprintf(req, sizeof req, "tg-%llu", (unsigned long long)++rc->req_seq);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "thread.get");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "req_id", req);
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
                             const char *prompt,
                             const char *const *images, int image_count,
                             char *req_id_out, size_t req_id_cap,
                             char *err_out, size_t err_cap) {
    if (req_id_out && req_id_cap) req_id_out[0] = '\0';
    if (err_out && err_cap) err_out[0] = '\0';
    bool blank_prompt = remote_str_is_blank(prompt);
    bool has_imgs = (images && image_count > 0);
    if (!rc || !thread || !mcode_thread_is_remote(thread) || !thread->remote_thread_id[0] ||
        (blank_prompt && !has_imgs)) return false;
    if (!remote_check_worker_online(rc, thread->remote_worker_id, err_out, err_cap)) return false;
    if (!prompt) prompt = "";

    char req[32];
    snprintf(req, sizeof req, "ts-%llu", (unsigned long long)++rc->req_seq);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "turn.start");
    yyjson_mut_obj_add_strcpy(doc, root, "to", thread->remote_worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "req_id", req);
    yyjson_mut_obj_add_strcpy(doc, root, "thread_id", thread->remote_thread_id);
    yyjson_mut_obj_add_strcpy(doc, root, "prompt", prompt);
    yyjson_mut_obj_add_int(doc, root, "agent", (int)thread->agent);
    yyjson_mut_obj_add_strcpy(doc, root, "model", thread->model);
    yyjson_mut_obj_add_strcpy(doc, root, "reasoning_effort", thread->reasoning_effort);
    yyjson_mut_obj_add_int(doc, root, "perm_mode", (int)thread->perm_mode);
    if (!remote_attach_prompt_images(rc, thread->remote_worker_id, blank_prompt,
                                     images, image_count, doc, root, err_out, err_cap)) {
        yyjson_mut_doc_free(doc);
        return false;
    }
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok) {
        if (req_id_out && req_id_cap) snprintf(req_id_out, req_id_cap, "%s", req);
    } else if (err_out && err_cap && !err_out[0]) {
        snprintf(err_out, err_cap, "Remote relay is not connected.");
    }
    return ok;
}

bool mcode_remote_steer_turn(mcode_remote_client *rc, const mcode_thread *thread,
                             const char *prompt,
                             const char *const *images, int image_count,
                             char *req_id_out, size_t req_id_cap,
                             char *err_out, size_t err_cap) {
    if (req_id_out && req_id_cap) req_id_out[0] = '\0';
    if (err_out && err_cap) err_out[0] = '\0';
    bool blank_prompt = remote_str_is_blank(prompt);
    bool has_imgs = (images && image_count > 0);
    if (!rc || !thread || !mcode_thread_is_remote(thread) || !thread->remote_thread_id[0] ||
        (blank_prompt && !has_imgs)) return false;
    if (!remote_check_worker_online(rc, thread->remote_worker_id, err_out, err_cap)) return false;
    if (!prompt) prompt = "";

    char req[32];
    snprintf(req, sizeof req, "st-%llu", (unsigned long long)++rc->req_seq);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "turn.steer");
    yyjson_mut_obj_add_strcpy(doc, root, "to", thread->remote_worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "req_id", req);
    yyjson_mut_obj_add_strcpy(doc, root, "thread_id", thread->remote_thread_id);
    yyjson_mut_obj_add_strcpy(doc, root, "prompt", prompt);
    if (!remote_attach_prompt_images(rc, thread->remote_worker_id, blank_prompt,
                                     images, image_count, doc, root, err_out, err_cap)) {
        yyjson_mut_doc_free(doc);
        return false;
    }
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok) {
        if (req_id_out && req_id_cap) snprintf(req_id_out, req_id_cap, "%s", req);
    } else if (err_out && err_cap && !err_out[0]) {
        snprintf(err_out, err_cap, "Remote relay is not connected.");
    }
    return ok;
}

void mcode_remote_begin_optimistic_turn(mcode_thread *thread,
                                        const char *prompt,
                                        const char *const *images, int image_count,
                                        const char *req_id) {
    if (!thread || !mcode_thread_is_remote(thread)) return;
    if (!prompt) prompt = "";
    int base_turns = thread->remote_hydrated ? thread->turn_count : thread->stored_turn_count;
    if (base_turns < 0) base_turns = 0;

    mcode_turn *turn = mcode_thread_add_turn(thread, prompt);
    double now = mcode_now_mono();
    int64_t epoch = mcode_now_epoch();
    if (turn) {
        if (images && image_count > 0) {
            mcode_image_list_append_from(&turn->prompt_images, images, image_count);
        }
        turn->created_at = epoch;
        turn->started_mono = now;
        turn->running = true;
        turn->optimistic = true;
        thread->stored_turn_count = thread->turn_count;
    }
    thread->remote_running = true;
    thread->has_unread = false;
    thread->stop_requested = false;
    thread->queue_paused = false;
    thread->run_started_mono = now;
    thread->updated_at = epoch;
    memset(&thread->pending_approval, 0, sizeof thread->pending_approval);
    memset(&thread->pending_question, 0, sizeof thread->pending_question);
    snprintf(thread->status_text, sizeof thread->status_text, "Starting on %s...",
             thread->remote_worker_name[0] ? thread->remote_worker_name : "remote host");
    thread->scroll_to_bottom_frames = 3;
    if (req_id && req_id[0]) {
        snprintf(thread->remote_pending_turn_req, sizeof thread->remote_pending_turn_req,
                 "%s", req_id);
        thread->remote_pending_base_turns = base_turns;
    } else {
        thread->remote_pending_turn_req[0] = '\0';
        thread->remote_pending_base_turns = 0;
    }
    thread->remote_pending_steer_req[0] = '\0';
    thread->remote_pending_steer_base_blocks = 0;
}

void mcode_remote_begin_optimistic_steer(mcode_thread *thread,
                                         const char *prompt,
                                         const char *const *images, int image_count,
                                         const char *req_id) {
    if (!thread || !mcode_thread_is_remote(thread)) return;
    if (!prompt) prompt = "";
    if (thread->turn_count > 0 && thread->turns[thread->turn_count - 1].running) {
        mcode_turn *cur = &thread->turns[thread->turn_count - 1];
        int base_blocks = cur->block_count;
        while (base_blocks > 0 && cur->blocks[base_blocks - 1].optimistic) {
            --base_blocks;
        }
        mcode_block *b = mcode_turn_add_block(cur, MCODE_BLOCK_STEER);
        if (b) {
            mcode_str_set(&b->text, prompt);
            if (images && image_count > 0) {
                mcode_image_list_append_from(&b->images, images, image_count);
            }
            b->optimistic = true;
            if (req_id && req_id[0]) {
                snprintf(thread->remote_pending_steer_req,
                         sizeof thread->remote_pending_steer_req, "%s", req_id);
                thread->remote_pending_steer_base_blocks = base_blocks;
            }
        }
    }
    snprintf(thread->status_text, sizeof thread->status_text, "Steering...");
    thread->queue_paused = false;
    thread->stop_requested = false;
    thread->scroll_to_bottom_frames = 3;
}

bool mcode_remote_worker_supports_queue(const mcode_remote_client *rc, const char *worker_id) {
    const mcode_remote_worker *w = mcode_remote_find_worker(rc, worker_id);
    return w && w->supports_queue_rpc;
}

static bool remote_send_queue_rpc(mcode_remote_client *rc, const mcode_thread *thread,
                                  const char *action, const char *msg_id,
                                  int delta, bool requeue, bool has_payload,
                                  const char *prompt, const char *const *images, int image_count,
                                  bool include_turn_opts,
                                  char *req_id_out, size_t req_id_cap,
                                  char *err_out, size_t err_cap) {
    if (req_id_out && req_id_cap) req_id_out[0] = '\0';
    if (err_out && err_cap) err_out[0] = '\0';
    if (!rc || !thread || !mcode_thread_is_remote(thread) || !thread->remote_thread_id[0] ||
        !action || !action[0]) return false;
    if (!remote_check_worker_online(rc, thread->remote_worker_id, err_out, err_cap)) return false;
    bool blank_prompt = remote_str_is_blank(prompt);
    bool has_imgs = (images && image_count > 0);
    if (has_payload && blank_prompt && !has_imgs) return false;
    if (!prompt) prompt = "";

    char req[32];
    snprintf(req, sizeof req, "tq-%llu", (unsigned long long)++rc->req_seq);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "thread.queue");
    yyjson_mut_obj_add_strcpy(doc, root, "to", thread->remote_worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "req_id", req);
    yyjson_mut_obj_add_strcpy(doc, root, "thread_id", thread->remote_thread_id);
    yyjson_mut_obj_add_strcpy(doc, root, "action", action);
    if (msg_id && msg_id[0]) yyjson_mut_obj_add_strcpy(doc, root, "msg_id", msg_id);
    if (delta != 0) yyjson_mut_obj_add_int(doc, root, "delta", delta);
    if (strcmp(action, "cancel_steer") == 0) yyjson_mut_obj_add_bool(doc, root, "requeue", requeue);
    if (include_turn_opts) {
        yyjson_mut_obj_add_int(doc, root, "agent", (int)thread->agent);
        yyjson_mut_obj_add_strcpy(doc, root, "model", thread->model);
        yyjson_mut_obj_add_strcpy(doc, root, "reasoning_effort", thread->reasoning_effort);
        yyjson_mut_obj_add_int(doc, root, "perm_mode", (int)thread->perm_mode);
    }
    if (has_payload) {
        yyjson_mut_obj_add_strcpy(doc, root, "prompt", prompt);
        if (!remote_attach_prompt_images(rc, thread->remote_worker_id, blank_prompt,
                                         images, image_count, doc, root, err_out, err_cap)) {
            yyjson_mut_doc_free(doc);
            return false;
        }
    }
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok) {
        if (req_id_out && req_id_cap) snprintf(req_id_out, req_id_cap, "%s", req);
    } else if (err_out && err_cap && !err_out[0]) {
        snprintf(err_out, err_cap, "Remote relay is not connected.");
    }
    return ok;
}

bool mcode_remote_queue_push(mcode_remote_client *rc, const mcode_thread *thread,
                             const char *msg_id, const char *prompt,
                             const char *const *images, int image_count,
                             char *req_id_out, size_t req_id_cap,
                             char *err_out, size_t err_cap) {
    return remote_send_queue_rpc(rc, thread, "push", msg_id, 0, false, true,
                                 prompt, images, image_count, true,
                                 req_id_out, req_id_cap, err_out, err_cap);
}

bool mcode_remote_queue_replace(mcode_remote_client *rc, const mcode_thread *thread,
                                const char *msg_id, const char *prompt,
                                const char *const *images, int image_count,
                                char *req_id_out, size_t req_id_cap,
                                char *err_out, size_t err_cap) {
    return remote_send_queue_rpc(rc, thread, "replace", msg_id, 0, false, true,
                                 prompt, images, image_count, false,
                                 req_id_out, req_id_cap, err_out, err_cap);
}

bool mcode_remote_queue_action(mcode_remote_client *rc, const mcode_thread *thread,
                               const char *action, const char *msg_id,
                               int delta, bool requeue,
                               char *req_id_out, size_t req_id_cap,
                               char *err_out, size_t err_cap) {
    bool need_opts = action && (strcmp(action, "send_next") == 0 || strcmp(action, "steer") == 0);
    return remote_send_queue_rpc(rc, thread, action, msg_id, delta, requeue, false,
                                 NULL, NULL, 0, need_opts,
                                 req_id_out, req_id_cap, err_out, err_cap);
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

bool mcode_remote_update_worker(mcode_remote_client *rc, const char *worker_id) {
    if (!rc || !worker_id || !worker_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "app.update");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    if (ok) {
        mcode_remote_worker *w = find_worker_mut(rc, worker_id);
        if (w) {
            w->app_update_state = MCODE_REMOTE_APP_UPDATE_CHECKING;
            w->app_update_error[0] = '\0';
        }
    }
    return ok;
}

int mcode_remote_update_all_workers(mcode_remote_client *rc,
                                    int *out_unsupported,
                                    int *out_already_busy) {
    if (out_unsupported) *out_unsupported = 0;
    if (out_already_busy) *out_already_busy = 0;
    if (!rc || rc->worker_count <= 0) return 0;

    int sent = 0;
    int unsupported = 0;
    int busy = 0;
    for (int i = 0; i < rc->worker_count; ++i) {
        const mcode_remote_worker *w = &rc->workers[i];
        if (!w->online || !w->id[0]) continue;
        if (w->state_synced && !w->supports_app_update_rpc) {
            unsupported++;
            continue;
        }
        if (w->app_update_state == MCODE_REMOTE_APP_UPDATE_CHECKING ||
            w->app_update_state == MCODE_REMOTE_APP_UPDATE_UPDATING ||
            w->app_update_state == MCODE_REMOTE_APP_UPDATE_RESTARTING) {
            busy++;
            continue;
        }
        if (mcode_remote_update_worker(rc, w->id)) {
            sent++;
        }
    }
    if (out_unsupported) *out_unsupported = unsupported;
    if (out_already_busy) *out_already_busy = busy;
    return sent;
}

bool mcode_remote_sync_codex_auth(mcode_remote_client *rc, const char *worker_id,
                                  const char *home_override, char *err_out, size_t err_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    if (!rc || !worker_id || !worker_id[0]) return false;
    if (!remote_check_worker_online(rc, worker_id, err_out, err_cap)) return false;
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
    if (!remote_check_worker_online(rc, worker_id, err_out, err_cap)) return false;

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

bool mcode_remote_sync_github_token(mcode_remote_client *rc, const char *worker_id,
                                    const char *token, char *err_out, size_t err_cap) {
    if (err_out && err_cap) err_out[0] = '\0';
    if (!rc || !worker_id || !worker_id[0]) return false;
    if (!remote_check_worker_online(rc, worker_id, err_out, err_cap)) return false;

    char tok[APP_GITHUB_TOKEN_MAX] = "";
    if (token && token[0]) {
        const char *a = token;
        while (*a && isspace((unsigned char)*a)) ++a;
        size_t len = strlen(a);
        while (len > 0 && isspace((unsigned char)a[len - 1])) --len;
        if (len > 0 && len < sizeof tok) {
            memcpy(tok, a, len);
            tok[len] = '\0';
        }
    }
    if (!tok[0]) {
        if (err_out && err_cap) {
            snprintf(err_out, err_cap, "Set your GitHub token in Settings first.");
        }
        return false;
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

const mcode_remote_auth_prompt *mcode_remote_auth_prompt_get(const mcode_remote_client *rc) {
    return rc ? &rc->auth_prompt : NULL;
}

void mcode_remote_auth_prompt_clear(mcode_remote_client *rc) {
    if (rc) memset(&rc->auth_prompt, 0, sizeof rc->auth_prompt);
}

bool mcode_remote_take_notice(mcode_remote_client *rc, char *msg_out, size_t msg_cap,
                              cui_tone *tone_out) {
    if (!rc || rc->notice_count <= 0) return false;
    int cap = (int)(sizeof rc->notices / sizeof rc->notices[0]);
    int slot = rc->notice_head;
    if (msg_out && msg_cap) snprintf(msg_out, msg_cap, "%s", rc->notices[slot].msg);
    if (tone_out) *tone_out = rc->notices[slot].tone;
    rc->notices[slot].msg[0] = '\0';
    rc->notice_head = (rc->notice_head + 1) % cap;
    rc->notice_count--;
    return true;
}

static yyjson_mut_val *ws_req_begin(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                                    const char *type, yyjson_mut_doc **out_doc,
                                    char *req_id_out, size_t req_id_cap) {
    if (!rc || !mcode_remote_ws_is_set(ws)) return NULL;
    char req[32];
    snprintf(req, sizeof req, "ws-%llu", (unsigned long long)++rc->req_seq);
    if (req_id_out && req_id_cap) snprintf(req_id_out, req_id_cap, "%s", req);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", type);
    yyjson_mut_obj_add_strcpy(doc, root, "to", ws->worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "req_id", req);
    yyjson_mut_obj_add_strcpy(doc, root, "project_id", ws->project_id);
    if (ws->thread_id[0]) yyjson_mut_obj_add_strcpy(doc, root, "thread_id", ws->thread_id);
    *out_doc = doc;
    return root;
}

bool mcode_remote_ws_status(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            const char *const *expanded_dirs, int expanded_count,
                            char *req_id_out, size_t req_id_cap) {
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "ws.status", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    if (expanded_dirs && expanded_count > 0) {
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        int lim = expanded_count > 64 ? 64 : expanded_count;
        for (int i = 0; i < lim; ++i) {
            if (expanded_dirs[i] && expanded_dirs[i][0]) {
                yyjson_mut_arr_add_strcpy(doc, arr, expanded_dirs[i]);
            }
        }
        yyjson_mut_obj_add_val(doc, root, "expanded_dirs", arr);
    }
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_fs_list_dir(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                              const char *rel_path, char *req_id_out, size_t req_id_cap) {
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "fs.list_dir", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_strcpy(doc, root, "rel_path", rel_path ? rel_path : "");
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_fs_read(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                          const char *rel_path, size_t max_bytes,
                          char *req_id_out, size_t req_id_cap) {
    if (!rel_path || !rel_path[0]) return false;
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "fs.read", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_strcpy(doc, root, "rel_path", rel_path);
    if (max_bytes > 0) yyjson_mut_obj_add_uint(doc, root, "max_bytes", (uint64_t)max_bytes);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_fs_read_image(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                                const char *path, const char *git_ref,
                                bool has_if_stat, int64_t if_size,
                                int64_t if_mtime_sec, int64_t if_mtime_nsec,
                                char *req_id_out, size_t req_id_cap) {
    if (!rc || !ws || !ws->worker_id[0] || !path || !path[0]) return false;
    char req[32];
    snprintf(req, sizeof req, "ws-%llu", (unsigned long long)++rc->req_seq);
    if (req_id_out && req_id_cap) snprintf(req_id_out, req_id_cap, "%s", req);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "fs.read_image");
    yyjson_mut_obj_add_strcpy(doc, root, "to", ws->worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "req_id", req);
    if (ws->project_id[0]) yyjson_mut_obj_add_strcpy(doc, root, "project_id", ws->project_id);
    if (ws->thread_id[0]) yyjson_mut_obj_add_strcpy(doc, root, "thread_id", ws->thread_id);
    yyjson_mut_obj_add_strcpy(doc, root, "path", path);
    if (git_ref && git_ref[0]) yyjson_mut_obj_add_strcpy(doc, root, "git_ref", git_ref);
    if (has_if_stat) {
        yyjson_mut_obj_add_bool(doc, root, "has_if_stat", true);
        yyjson_mut_obj_add_sint(doc, root, "if_size", if_size);
        yyjson_mut_obj_add_sint(doc, root, "if_mtime_sec", if_mtime_sec);
        yyjson_mut_obj_add_sint(doc, root, "if_mtime_nsec", if_mtime_nsec);
    }
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_fs_write(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                           const char *rel_path, const char *text, size_t text_len,
                           bool force, bool has_expected_stat,
                           int64_t expected_size, int64_t expected_mtime_sec,
                           int64_t expected_mtime_nsec,
                           char *req_id_out, size_t req_id_cap) {
    if (!rel_path || !rel_path[0] || !text) return false;
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "fs.write", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_strcpy(doc, root, "rel_path", rel_path);
    yyjson_mut_obj_add_strncpy(doc, root, "text", text, text_len);
    yyjson_mut_obj_add_bool(doc, root, "force", force);
    yyjson_mut_obj_add_bool(doc, root, "has_expected_stat", has_expected_stat);
    if (has_expected_stat) {
        yyjson_mut_obj_add_sint(doc, root, "expected_size", expected_size);
        yyjson_mut_obj_add_sint(doc, root, "expected_mtime_sec", expected_mtime_sec);
        yyjson_mut_obj_add_sint(doc, root, "expected_mtime_nsec", expected_mtime_nsec);
    }
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_fs_create(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            const char *rel_path, bool is_dir,
                            char *req_id_out, size_t req_id_cap) {
    if (!rel_path || !rel_path[0]) return false;
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, is_dir ? "fs.mkdir" : "fs.create",
                                        &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_strcpy(doc, root, "rel_path", rel_path);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_fs_rename(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            const char *old_path, const char *new_path,
                            char *req_id_out, size_t req_id_cap) {
    if (!old_path || !old_path[0] || !new_path || !new_path[0]) return false;
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "fs.rename", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_strcpy(doc, root, "old_path", old_path);
    yyjson_mut_obj_add_strcpy(doc, root, "new_path", new_path);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_fs_delete(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            const char (*paths)[512], int path_count,
                            char *req_id_out, size_t req_id_cap) {
    if (!paths || path_count <= 0) return false;
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "fs.delete", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    int lim = path_count > 256 ? 256 : path_count;
    for (int i = 0; i < lim; ++i) {
        if (paths[i][0]) yyjson_mut_arr_add_strcpy(doc, arr, paths[i]);
    }
    yyjson_mut_obj_add_val(doc, root, "paths", arr);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_fs_list_files(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                                char *req_id_out, size_t req_id_cap) {
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "fs.list_files", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_fs_search(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            const char *query, const mcode_search_opts *opts,
                            char *req_id_out, size_t req_id_cap) {
    if (!query || !query[0]) return false;
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "fs.search", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_strcpy(doc, root, "query", query);
    if (opts) {
        yyjson_mut_obj_add_bool(doc, root, "case_sensitive", opts->case_sensitive);
        yyjson_mut_obj_add_bool(doc, root, "use_regex", opts->use_regex);
        if (opts->include_glob && opts->include_glob[0]) {
            yyjson_mut_obj_add_strcpy(doc, root, "include_glob", opts->include_glob);
        }
        if (opts->exclude_glob && opts->exclude_glob[0]) {
            yyjson_mut_obj_add_strcpy(doc, root, "exclude_glob", opts->exclude_glob);
        }
    }
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_fs_replace(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                             const char *query, const char *replacement,
                             const mcode_search_opts *opts,
                             char *req_id_out, size_t req_id_cap) {
    if (!query || !query[0]) return false;
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "fs.replace", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_strcpy(doc, root, "query", query);
    yyjson_mut_obj_add_strcpy(doc, root, "replacement", replacement ? replacement : "");
    if (opts) {
        yyjson_mut_obj_add_bool(doc, root, "case_sensitive", opts->case_sensitive);
        yyjson_mut_obj_add_bool(doc, root, "use_regex", opts->use_regex);
        if (opts->include_glob && opts->include_glob[0]) {
            yyjson_mut_obj_add_strcpy(doc, root, "include_glob", opts->include_glob);
        }
        if (opts->exclude_glob && opts->exclude_glob[0]) {
            yyjson_mut_obj_add_strcpy(doc, root, "exclude_glob", opts->exclude_glob);
        }
    }
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_git_diff(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                           const mcode_diff_file *file,
                           char *req_id_out, size_t req_id_cap) {
    if (!file || !file->path[0]) return false;
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "git.diff", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_strcpy(doc, root, "rel_path", file->path);
    yyjson_mut_obj_add_strcpy(doc, root, "status", file->status);
    yyjson_mut_obj_add_bool(doc, root, "staged", file->staged);
    yyjson_mut_obj_add_bool(doc, root, "untracked", file->untracked);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_git_action(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                             const char *action, const char *rel_path,
                             const char *arg1, const char *arg2,
                             bool flag1, bool flag2,
                             char *req_id_out, size_t req_id_cap) {
    if (!action || !action[0]) return false;
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "git.action", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_strcpy(doc, root, "action", action);
    if (rel_path && rel_path[0]) yyjson_mut_obj_add_strcpy(doc, root, "rel_path", rel_path);

    if (strcmp(action, "commit") == 0) {
        yyjson_mut_obj_add_strcpy(doc, root, "message", arg1 ? arg1 : "");
        yyjson_mut_obj_add_bool(doc, root, "staged_only", flag1);
        if (arg2 && arg2[0]) yyjson_mut_obj_add_strcpy(doc, root, "followup", arg2);
    } else if (strcmp(action, "discard") == 0) {
        yyjson_mut_obj_add_bool(doc, root, "untracked", flag1);
    } else if (strcmp(action, "resolve_conflict") == 0) {
        yyjson_mut_obj_add_bool(doc, root, "use_ours", flag1);
    } else if (strcmp(action, "branch_create") == 0 ||
               strcmp(action, "branch_checkout") == 0 ||
               strcmp(action, "branch_delete") == 0) {
        yyjson_mut_obj_add_strcpy(doc, root, "branch", arg1 ? arg1 : "");
        yyjson_mut_obj_add_bool(doc, root, "force", flag1);
    } else if (strcmp(action, "stash_push") == 0) {
        yyjson_mut_obj_add_strcpy(doc, root, "message", arg1 ? arg1 : "");
        yyjson_mut_obj_add_bool(doc, root, "include_untracked", flag1);
    } else if (strcmp(action, "stash_pop") == 0 ||
               strcmp(action, "stash_apply") == 0 ||
               strcmp(action, "stash_drop") == 0) {
        yyjson_mut_obj_add_strcpy(doc, root, "ref", arg1 ? arg1 : "");
    } else if (strcmp(action, "worktree_remove") == 0) {
        yyjson_mut_obj_add_strcpy(doc, root, "wt_path", arg1 ? arg1 : "");
        yyjson_mut_obj_add_bool(doc, root, "force", flag1);
    }
    (void)flag2;
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_git_op(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                         mcode_git_op_kind kind,
                         char *req_id_out, size_t req_id_cap) {
    const char *op_name = mcode_remote_git_op_name(kind);
    if (!op_name || !op_name[0]) return false;
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "git.op", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_str(doc, root, "op", op_name);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_git_tools(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            char *req_id_out, size_t req_id_cap) {
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "git.tools", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_git_show_commit(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                                  const char *hash,
                                  char *req_id_out, size_t req_id_cap) {
    if (!hash || !hash[0]) return false;
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "git.show_commit", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_strcpy(doc, root, "hash", hash);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_git_commit_ctx(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                                 bool staged_only,
                                 char *req_id_out, size_t req_id_cap) {
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "git.commit_ctx", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_bool(doc, root, "staged_only", staged_only);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_git_create_pr(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                                const char *title, const char *body,
                                const char *commit_msg, bool staged_only,
                                char *req_id_out, size_t req_id_cap) {
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "git.create_pr", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    yyjson_mut_obj_add_strcpy(doc, root, "title", title ? title : "");
    yyjson_mut_obj_add_strcpy(doc, root, "body", body ? body : "");
    if (commit_msg && commit_msg[0]) yyjson_mut_obj_add_strcpy(doc, root, "commit_msg", commit_msg);
    yyjson_mut_obj_add_bool(doc, root, "staged_only", staged_only);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_term_open(mcode_remote_client *rc, const mcode_remote_ws_ref *ws,
                            int cols, int rows,
                            char *req_id_out, size_t req_id_cap) {
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root = ws_req_begin(rc, ws, "term.open", &doc, req_id_out, req_id_cap);
    if (!root) return false;
    if (cols < 2) cols = 80;
    if (rows < 1) rows = 24;
    if (cols > 500) cols = 500;
    if (rows > 200) rows = 200;
    yyjson_mut_obj_add_int(doc, root, "cols", cols);
    yyjson_mut_obj_add_int(doc, root, "rows", rows);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_term_input(mcode_remote_client *rc, const char *worker_id,
                             const char *term_id, const char *data, size_t len) {
    if (!rc || !worker_id || !worker_id[0] || !term_id || !term_id[0] || !data || len == 0) {
        return false;
    }
    const size_t chunk_max = 32 * 1024;
    size_t off = 0;
    while (off < len) {
        size_t n = len - off;
        if (n > chunk_max) n = chunk_max;
        size_t b64_len = 0;
        char *b64 = mcode_b64_encode_alloc((const uint8_t *)(data + off), n, &b64_len);
        if (!b64) return false;
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "type", "term.input");
        yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
        yyjson_mut_obj_add_strcpy(doc, root, "term_id", term_id);
        yyjson_mut_obj_add_strncpy(doc, root, "data", b64, b64_len);
        bool ok = send_doc(rc, doc);
        yyjson_mut_doc_free(doc);
        free(b64);
        if (!ok) return false;
        off += n;
    }
    return true;
}

bool mcode_remote_term_resize(mcode_remote_client *rc, const char *worker_id,
                              const char *term_id, int cols, int rows) {
    if (!rc || !worker_id || !worker_id[0] || !term_id || !term_id[0]) return false;
    if (cols < 2) cols = 2;
    if (rows < 1) rows = 1;
    if (cols > 500) cols = 500;
    if (rows > 200) rows = 200;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "term.resize");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "term_id", term_id);
    yyjson_mut_obj_add_int(doc, root, "cols", cols);
    yyjson_mut_obj_add_int(doc, root, "rows", rows);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}

bool mcode_remote_term_close(mcode_remote_client *rc, const char *worker_id,
                             const char *term_id) {
    if (!rc || !worker_id || !worker_id[0] || !term_id || !term_id[0]) return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "term.close");
    yyjson_mut_obj_add_strcpy(doc, root, "to", worker_id);
    yyjson_mut_obj_add_strcpy(doc, root, "term_id", term_id);
    bool ok = send_doc(rc, doc);
    yyjson_mut_doc_free(doc);
    return ok;
}
