#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_relay.h"
#include "mcode_net.h"
#include "mcode_thread.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    RELAY_MAX_PEERS = 64,
    RELAY_ID_MAX = 64,
    RELAY_NAME_MAX = 96,
};

typedef enum {
    PEER_ROLE_NONE = 0,
    PEER_ROLE_WORKER,
    PEER_ROLE_CLIENT,
} peer_role;

typedef struct relay_peer {
    mcode_relay *relay;
    mcode_conn conn;
    int refcount;
    bool registered;
    peer_role role;
    char id[RELAY_ID_MAX];
    char name[RELAY_NAME_MAX];
    char os[32];
    char hostname[RELAY_NAME_MAX];
} relay_peer;

struct mcode_relay {
    mcode_sock listen_fd;
    char auth_key[256];
    bool verbose;
    bool stop;
    mcode_thread_handle accept_thread;
    bool accept_thread_started;

    mcode_mutex mu;
    mcode_cond cv;
    int active_peer_threads;
    uint64_t next_peer_seq;
    relay_peer *peers[RELAY_MAX_PEERS];
    int peer_count;
};

static void peer_release(relay_peer *p) {
    if (!p) return;
    mcode_relay *r = p->relay;
    mcode_mutex_lock(&r->mu);
    int left = --p->refcount;
    mcode_mutex_unlock(&r->mu);
    if (left == 0) {
        mcode_conn_destroy(&p->conn);
        free(p);
    }
}

static bool send_json_doc(mcode_conn *conn, yyjson_mut_doc *doc) {
    size_t len = 0;
    char *s = yyjson_mut_write(doc, 0, &len);
    if (!s) return false;
    bool ok = mcode_conn_send(conn, s, len);
    free(s);
    return ok;
}

static char *build_workers_list_json_locked(mcode_relay *r, size_t *out_len) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "workers");
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    yyjson_mut_obj_add_val(doc, root, "workers", arr);
    for (int i = 0; i < r->peer_count; ++i) {
        const relay_peer *p = r->peers[i];
        if (p->role != PEER_ROLE_WORKER) continue;
        yyjson_mut_val *w = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, w, "id", p->id);
        yyjson_mut_obj_add_str(doc, w, "name", p->name);
        yyjson_mut_obj_add_str(doc, w, "os", p->os);
        yyjson_mut_obj_add_str(doc, w, "hostname", p->hostname);
        yyjson_mut_arr_append(arr, w);
    }
    char *json = yyjson_mut_write(doc, 0, out_len);
    yyjson_mut_doc_free(doc);
    return json;
}

static void broadcast_workers_list(mcode_relay *r) {
    relay_peer *targets[RELAY_MAX_PEERS];
    int n = 0;
    size_t len = 0;

    mcode_mutex_lock(&r->mu);
    char *json = build_workers_list_json_locked(r, &len);
    if (json) {
        for (int i = 0; i < r->peer_count; ++i) {
            if (r->peers[i]->role == PEER_ROLE_CLIENT) {
                r->peers[i]->refcount++;
                targets[n++] = r->peers[i];
            }
        }
    }
    mcode_mutex_unlock(&r->mu);

    if (json) {
        for (int i = 0; i < n; ++i) {
            (void)mcode_conn_send(&targets[i]->conn, json, len);
            peer_release(targets[i]);
        }
        free(json);
    }
}

static void broadcast_client_offline(mcode_relay *r, const char *client_id) {
    if (!r || !client_id || !client_id[0]) return;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "error");
    yyjson_mut_obj_add_str(doc, root, "code", "offline");
    yyjson_mut_obj_add_str(doc, root, "to", client_id);
    yyjson_mut_obj_add_str(doc, root, "message", "Client disconnected.");
    size_t len = 0;
    char *json = yyjson_mut_write(doc, 0, &len);
    yyjson_mut_doc_free(doc);
    if (!json) return;

    relay_peer *targets[RELAY_MAX_PEERS];
    int n = 0;
    mcode_mutex_lock(&r->mu);
    if (!r->stop) {
        for (int i = 0; i < r->peer_count; ++i) {
            if (r->peers[i]->role == PEER_ROLE_WORKER) {
                r->peers[i]->refcount++;
                targets[n++] = r->peers[i];
            }
        }
    }
    mcode_mutex_unlock(&r->mu);

    for (int i = 0; i < n; ++i) {
        (void)mcode_conn_send(&targets[i]->conn, json, len);
        peer_release(targets[i]);
    }
    free(json);
}

static void send_error_reply(relay_peer *sender, const char *to, const char *req_id,
                             const char *code, const char *message) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "error");
    if (code) yyjson_mut_obj_add_str(doc, root, "code", code);
    if (message) yyjson_mut_obj_add_str(doc, root, "message", message);
    if (to && to[0]) yyjson_mut_obj_add_str(doc, root, "to", to);
    if (req_id && req_id[0]) yyjson_mut_obj_add_str(doc, root, "req_id", req_id);
    (void)send_json_doc(&sender->conn, doc);
    yyjson_mut_doc_free(doc);
}

static void route_message(mcode_relay *r, relay_peer *sender, yyjson_val *root) {
    yyjson_val *to_v = yyjson_obj_get(root, "to");
    if (!yyjson_is_str(to_v)) return;
    const char *to = yyjson_get_str(to_v);
    if (!to || !to[0]) return;

    yyjson_val *req_v = yyjson_obj_get(root, "req_id");
    const char *req_id = yyjson_is_str(req_v) ? yyjson_get_str(req_v) : NULL;

    /* Copy message and stamp authoritative "from" peer ID */
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *mroot = yyjson_val_mut_copy(mdoc, root);
    if (!mroot) {
        yyjson_mut_doc_free(mdoc);
        return;
    }
    yyjson_mut_doc_set_root(mdoc, mroot);
    yyjson_mut_obj_remove_key(mroot, "from");
    yyjson_mut_obj_add_strcpy(mdoc, mroot, "from", sender->id);

    size_t len = 0;
    char *wire = yyjson_mut_write(mdoc, 0, &len);
    yyjson_mut_doc_free(mdoc);
    if (!wire) return;

    relay_peer *targets[RELAY_MAX_PEERS];
    int n = 0;
    bool is_broadcast = (strcmp(to, "*") == 0);

    mcode_mutex_lock(&r->mu);
    for (int i = 0; i < r->peer_count; ++i) {
        relay_peer *p = r->peers[i];
        if (p == sender) continue;
        if (is_broadcast) {
            if (sender->role == PEER_ROLE_WORKER && p->role == PEER_ROLE_CLIENT) {
                p->refcount++;
                targets[n++] = p;
            }
        } else if (strcmp(p->id, to) == 0) {
            p->refcount++;
            targets[n++] = p;
            break;
        }
    }
    mcode_mutex_unlock(&r->mu);

    if (n == 0 && !is_broadcast) {
        send_error_reply(sender, to, req_id, "offline", "Target machine is not connected.");
    } else {
        for (int i = 0; i < n; ++i) {
            (void)mcode_conn_send(&targets[i]->conn, wire, len);
            peer_release(targets[i]);
        }
    }
    free(wire);
}

static void sanitize_ident(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    size_t j = 0;
    if (src) {
        for (size_t i = 0; src[i] && j + 1 < cap; ++i) {
            unsigned char c = (unsigned char)src[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
                dst[j++] = (char)c;
            }
        }
    }
    dst[j] = '\0';
}

typedef struct {
    mcode_relay *relay;
    mcode_sock fd;
} peer_start_arg;

static void *peer_thread_fn(void *arg) {
    peer_start_arg *sa = (peer_start_arg *)arg;
    mcode_relay *r = sa->relay;
    mcode_sock fd = sa->fd;
    free(sa);

    relay_peer *p = (relay_peer *)calloc(1, sizeof *p);
    if (!p) {
        mcode_net_close(fd);
        goto done_thread;
    }
    p->relay = r;
    p->refcount = 1;

    char err[128] = "";
    if (!mcode_conn_handshake_server(fd, r->auth_key, 5000, &p->conn, err, sizeof err)) {
        if (r->verbose) fprintf(stderr, "[mcode-relay] rejected connection: %s\n", err);
        peer_release(p);
        goto done_thread;
    }

    /* Expect initial "hello" frame within 10s */
    char *msg = NULL;
    size_t msg_len = 0;
    if (mcode_conn_recv(&p->conn, 10000, &msg, &msg_len) != 1 || !msg) {
        peer_release(p);
        goto done_thread;
    }

    yyjson_doc *doc = yyjson_read(msg, msg_len, 0);
    free(msg);
    if (!doc) {
        peer_release(p);
        goto done_thread;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *type_v = yyjson_obj_get(root, "type");
    yyjson_val *role_v = yyjson_obj_get(root, "role");
    if (!yyjson_is_str(type_v) || strcmp(yyjson_get_str(type_v), "hello") != 0 ||
        !yyjson_is_str(role_v)) {
        yyjson_doc_free(doc);
        peer_release(p);
        goto done_thread;
    }

    const char *role_str = yyjson_get_str(role_v);
    if (strcmp(role_str, "worker") == 0) p->role = PEER_ROLE_WORKER;
    else if (strcmp(role_str, "client") == 0) p->role = PEER_ROLE_CLIENT;
    else {
        yyjson_doc_free(doc);
        peer_release(p);
        goto done_thread;
    }

    yyjson_val *id_v = yyjson_obj_get(root, "id");
    yyjson_val *name_v = yyjson_obj_get(root, "name");
    yyjson_val *os_v = yyjson_obj_get(root, "os");
    yyjson_val *host_v = yyjson_obj_get(root, "hostname");

    if (yyjson_is_str(id_v)) sanitize_ident(yyjson_get_str(id_v), p->id, sizeof p->id);
    if (yyjson_is_str(name_v)) snprintf(p->name, sizeof p->name, "%s", yyjson_get_str(name_v));
    if (yyjson_is_str(os_v)) snprintf(p->os, sizeof p->os, "%s", yyjson_get_str(os_v));
    if (yyjson_is_str(host_v)) snprintf(p->hostname, sizeof p->hostname, "%s", yyjson_get_str(host_v));
    yyjson_doc_free(doc);

    /* Register peer; replace any stale worker with the same ID */
    relay_peer *replaced = NULL;
    bool registered = false;
    mcode_mutex_lock(&r->mu);
    if (!r->stop) {
        if (!p->id[0]) {
            snprintf(p->id, sizeof p->id, "%s-%llu",
                     p->role == PEER_ROLE_WORKER ? "wk" : "cl",
                     (unsigned long long)++r->next_peer_seq);
        }
        if (!p->name[0]) snprintf(p->name, sizeof p->name, "%s", p->id);

        if (p->role == PEER_ROLE_WORKER) {
            for (int i = 0; i < r->peer_count; ++i) {
                if (r->peers[i]->role == PEER_ROLE_WORKER &&
                    strcmp(r->peers[i]->id, p->id) == 0) {
                    replaced = r->peers[i];
                    replaced->registered = false;
                    r->peers[i] = p;
                    p->registered = true;
                    p->refcount++;
                    registered = true;
                    break;
                }
            }
        }
        if (!registered && r->peer_count < RELAY_MAX_PEERS) {
            r->peers[r->peer_count++] = p;
            p->registered = true;
            p->refcount++;
            registered = true;
        }
    }
    mcode_mutex_unlock(&r->mu);

    if (replaced) {
        mcode_conn_abort(&replaced->conn);
        peer_release(replaced);
    }
    if (!registered) {
        peer_release(p);
        goto done_thread;
    }

    if (r->verbose) {
        fprintf(stderr, "[mcode-relay] %s connected: id=%s name=%s os=%s\n",
                p->role == PEER_ROLE_WORKER ? "worker" : "client",
                p->id, p->name, p->os[0] ? p->os : "unknown");
    }

    /* Send welcome */
    yyjson_mut_doc *wdoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *wroot = yyjson_mut_obj(wdoc);
    yyjson_mut_doc_set_root(wdoc, wroot);
    yyjson_mut_obj_add_str(wdoc, wroot, "type", "welcome");
    yyjson_mut_obj_add_str(wdoc, wroot, "peer_id", p->id);
    yyjson_mut_obj_add_int(wdoc, wroot, "protocol", 1);
    bool ok = send_json_doc(&p->conn, wdoc);
    yyjson_mut_doc_free(wdoc);

    if (ok) {
        if (p->role == PEER_ROLE_WORKER) {
            broadcast_workers_list(r);
        } else {
            size_t wlen = 0;
            mcode_mutex_lock(&r->mu);
            char *wjson = build_workers_list_json_locked(r, &wlen);
            mcode_mutex_unlock(&r->mu);
            if (wjson) {
                (void)mcode_conn_send(&p->conn, wjson, wlen);
                free(wjson);
            }
        }
    }

    int idle_ms = 0;
    bool ping_sent = false;
    while (ok) {
        mcode_mutex_lock(&r->mu);
        bool stopping = r->stop;
        mcode_mutex_unlock(&r->mu);
        if (stopping) break;

        char *in_buf = NULL;
        size_t in_len = 0;
        int rr = mcode_conn_recv(&p->conn, 1000, &in_buf, &in_len);
        if (rr == 0) {
            idle_ms += 1000;
            if (!ping_sent && idle_ms >= 15000) {
                static const char ping_msg[] = "{\"type\":\"ping\"}";
                if (!mcode_conn_send(&p->conn, ping_msg, sizeof(ping_msg) - 1)) break;
                ping_sent = true;
            } else if (idle_ms >= 30000) {
                break;
            }
            continue;
        }
        if (rr < 0 || !in_buf) break;
        idle_ms = 0;
        ping_sent = false;

        yyjson_doc *idoc = yyjson_read(in_buf, in_len, 0);
        free(in_buf);
        if (!idoc) continue;
        yyjson_val *iroot = yyjson_doc_get_root(idoc);
        yyjson_val *itype = yyjson_obj_get(iroot, "type");
        const char *ts = yyjson_is_str(itype) ? yyjson_get_str(itype) : "";
        if (strcmp(ts, "ping") == 0) {
            static const char pong_msg[] = "{\"type\":\"pong\"}";
            if (!mcode_conn_send(&p->conn, pong_msg, sizeof(pong_msg) - 1)) {
                yyjson_doc_free(idoc);
                break;
            }
        } else if (strcmp(ts, "pong") == 0) {
            /* keepalive acknowledged */
        } else {
            route_message(r, p, iroot);
        }
        yyjson_doc_free(idoc);
    }

    /* Unregister */
    bool was_worker = false;
    bool was_registered = false;
    bool id_still_connected = false;
    mcode_mutex_lock(&r->mu);
    for (int i = 0; i < r->peer_count; ++i) {
        if (r->peers[i] == p) {
            r->peers[i] = r->peers[r->peer_count - 1];
            r->peer_count--;
            p->registered = false;
            was_registered = true;
            was_worker = (p->role == PEER_ROLE_WORKER);
            break;
        }
    }
    if (was_registered && !was_worker && p->id[0]) {
        for (int i = 0; i < r->peer_count; ++i) {
            if (strcmp(r->peers[i]->id, p->id) == 0) {
                id_still_connected = true;
                break;
            }
        }
    }
    mcode_mutex_unlock(&r->mu);

    if (r->verbose) {
        fprintf(stderr, "[mcode-relay] %s disconnected: id=%s name=%s\n",
                p->role == PEER_ROLE_WORKER ? "worker" : "client", p->id, p->name);
    }
    if (was_worker) {
        broadcast_workers_list(r);
    } else if (was_registered && !id_still_connected) {
        broadcast_client_offline(r, p->id);
    }
    if (was_registered) peer_release(p);
    peer_release(p);

done_thread:
    mcode_mutex_lock(&r->mu);
    r->active_peer_threads--;
    mcode_cond_broadcast(&r->cv);
    mcode_mutex_unlock(&r->mu);
    return NULL;
}

static void *accept_thread_fn(void *arg) {
    mcode_relay *r = (mcode_relay *)arg;
    for (;;) {
        mcode_mutex_lock(&r->mu);
        bool stopping = r->stop;
        mcode_mutex_unlock(&r->mu);
        if (stopping) break;

        bool fatal = false;
        mcode_sock cfd = mcode_net_accept(r->listen_fd, 200, &fatal);
        if (cfd == MCODE_SOCK_INVALID) {
            if (fatal) break;
            continue;
        }

        peer_start_arg *sa = (peer_start_arg *)malloc(sizeof *sa);
        if (!sa) {
            mcode_net_close(cfd);
            continue;
        }
        sa->relay = r;
        sa->fd = cfd;

        mcode_mutex_lock(&r->mu);
        if (r->stop) {
            mcode_mutex_unlock(&r->mu);
            free(sa);
            mcode_net_close(cfd);
            break;
        }
        r->active_peer_threads++;
        mcode_mutex_unlock(&r->mu);

        if (!mcode_thread_create(NULL, peer_thread_fn, sa)) {
            free(sa);
            mcode_net_close(cfd);
            mcode_mutex_lock(&r->mu);
            r->active_peer_threads--;
            mcode_cond_broadcast(&r->cv);
            mcode_mutex_unlock(&r->mu);
        }
    }
    return NULL;
}

mcode_relay *mcode_relay_start(const char *bind_host, int port,
                               const char *auth_key, bool verbose,
                               int *out_actual_port,
                               char *err, size_t err_cap) {
    if (!auth_key || !auth_key[0]) {
        if (err && err_cap) snprintf(err, err_cap, "Relay auth key is required.");
        return NULL;
    }

    int actual_port = port;
    mcode_sock lfd = mcode_net_listen(bind_host, port, &actual_port, err, err_cap);
    if (lfd == MCODE_SOCK_INVALID) return NULL;

    mcode_relay *r = (mcode_relay *)calloc(1, sizeof *r);
    if (!r) {
        mcode_net_close(lfd);
        return NULL;
    }
    r->listen_fd = lfd;
    snprintf(r->auth_key, sizeof r->auth_key, "%s", auth_key);
    r->verbose = verbose;
    mcode_mutex_init(&r->mu);
    mcode_cond_init(&r->cv);

    if (!mcode_thread_create(&r->accept_thread, accept_thread_fn, r)) {
        mcode_net_close(lfd);
        mcode_cond_destroy(&r->cv);
        mcode_mutex_destroy(&r->mu);
        free(r);
        if (err && err_cap) snprintf(err, err_cap, "Failed to start relay accept thread.");
        return NULL;
    }
    r->accept_thread_started = true;
    if (out_actual_port) *out_actual_port = actual_port;
    return r;
}

void mcode_relay_stop(mcode_relay *r) {
    if (!r) return;
    mcode_mutex_lock(&r->mu);
    r->stop = true;
    for (int i = 0; i < r->peer_count; ++i) {
        mcode_conn_abort(&r->peers[i]->conn);
    }
    mcode_mutex_unlock(&r->mu);

    mcode_net_shutdown(r->listen_fd);
    mcode_net_close(r->listen_fd);
    r->listen_fd = MCODE_SOCK_INVALID;

    if (r->accept_thread_started) {
        mcode_thread_join(r->accept_thread);
        r->accept_thread_started = false;
    }

    mcode_mutex_lock(&r->mu);
    while (r->active_peer_threads > 0) {
        for (int i = 0; i < r->peer_count; ++i) {
            mcode_conn_abort(&r->peers[i]->conn);
        }
        mcode_cond_timedwait_ms(&r->cv, &r->mu, 100);
    }
    mcode_mutex_unlock(&r->mu);

    mcode_cond_destroy(&r->cv);
    mcode_mutex_destroy(&r->mu);
    memset(r->auth_key, 0, sizeof r->auth_key);
    free(r);
}

int mcode_relay_worker_count(mcode_relay *r) {
    if (!r) return 0;
    int n = 0;
    mcode_mutex_lock(&r->mu);
    for (int i = 0; i < r->peer_count; ++i) {
        if (r->peers[i]->role == PEER_ROLE_WORKER) ++n;
    }
    mcode_mutex_unlock(&r->mu);
    return n;
}

int mcode_relay_client_count(mcode_relay *r) {
    if (!r) return 0;
    int n = 0;
    mcode_mutex_lock(&r->mu);
    for (int i = 0; i < r->peer_count; ++i) {
        if (r->peers[i]->role == PEER_ROLE_CLIENT) ++n;
    }
    mcode_mutex_unlock(&r->mu);
    return n;
}
