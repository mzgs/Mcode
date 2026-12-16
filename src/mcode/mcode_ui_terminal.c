#include "mcode_ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cui_vterm_desc make_term_desc(const char *cwd) {
    return (cui_vterm_desc){
        .cwd = (cwd && cwd[0]) ? cwd : NULL,
        .scrollback_lines = 5000,
    };
}

typedef struct {
    mcode_app *app;
    int tab_id;
} remote_term_cb_ctx;

static mcode_term_tab *find_term_tab_by_id(mcode_app *app, int tab_id) {
    if (!app || tab_id <= 0) return NULL;
    for (int i = 0; i < app->term_count; ++i) {
        if (app->terms[i].id == tab_id) return &app->terms[i];
    }
    return NULL;
}

static bool resolve_terminal_remote_ws(const mcode_app *app, const char *project_id,
                                       const char *cwd, const mcode_thread *thread,
                                       mcode_remote_ws_ref *out_ws,
                                       const mcode_project **out_proj) {
    if (out_ws) memset(out_ws, 0, sizeof *out_ws);
    if (out_proj) *out_proj = NULL;
    if (!app) return false;

    const mcode_project *p = NULL;
    if (project_id && project_id[0]) {
        for (int i = 0; i < app->store.project_count; ++i) {
            if (strcmp(app->store.projects[i].id, project_id) == 0) {
                p = &app->store.projects[i];
                break;
            }
        }
    } else if (thread && thread->project_id[0]) {
        for (int i = 0; i < app->store.project_count; ++i) {
            if (strcmp(app->store.projects[i].id, thread->project_id) == 0) {
                p = &app->store.projects[i];
                break;
            }
        }
    }
    if (!p || !mcode_project_is_remote(p)) return false;

    if (out_proj) *out_proj = p;
    if (out_ws) {
        snprintf(out_ws->worker_id, sizeof out_ws->worker_id, "%s", p->remote_worker_id);
        snprintf(out_ws->project_id, sizeof out_ws->project_id, "%s", p->remote_project_id);
        const mcode_thread *t = thread;
        if (!t && app->store.selected_thread_id[0]) {
            for (int i = 0; i < app->store.thread_count; ++i) {
                if (strcmp(app->store.threads[i].id, app->store.selected_thread_id) == 0) {
                    t = &app->store.threads[i];
                    break;
                }
            }
        }
        if (t && !t->is_draft && strcmp(t->project_id, p->id) == 0 && t->remote_thread_id[0]) {
            if (!cwd || !cwd[0] || !t->workdir[0] || strcmp(t->workdir, cwd) == 0) {
                snprintf(out_ws->thread_id, sizeof out_ws->thread_id, "%s", t->remote_thread_id);
            }
        }
    }
    return true;
}

bool mcode_ui_remote_term_is_ready(const mcode_app *app, const mcode_remote_ws_ref *ws) {
    if (!app || !app->remote || !mcode_remote_ws_is_set(ws)) return false;
    const mcode_remote_worker *w = mcode_remote_find_worker(app->remote, ws->worker_id);
    return w && w->online && w->state_synced && w->supports_terminal_rpc;
}

static void on_remote_term_input(void *user, const char *data, size_t len) {
    remote_term_cb_ctx *ctx = (remote_term_cb_ctx *)user;
    if (!ctx || !ctx->app || !data || len == 0) return;
    mcode_term_tab *tab = find_term_tab_by_id(ctx->app, ctx->tab_id);
    if (!tab || !tab->is_remote) return;
    /* Ignore synchronous VT query replies generated while feeding worker output;
     * the worker's own libvterm already answered those queries locally. */
    if (tab->remote_feeding) return;
    if (tab->remote_ready && tab->remote_term_id[0] && ctx->app->remote) {
        (void)mcode_remote_term_input(ctx->app->remote, tab->remote.worker_id,
                                      tab->remote_term_id, data, len);
    } else if (tab->remote_connecting) {
        const size_t max_buf = 16384;
        if (tab->remote_pending_in.len < max_buf) {
            size_t avail = max_buf - tab->remote_pending_in.len;
            size_t take = len < avail ? len : avail;
            mcode_str_append(&tab->remote_pending_in, data, take);
        }
    }
}

static void remote_term_feed(mcode_term_tab *tab, const char *data, size_t len) {
    if (!tab || !tab->session || !data || len == 0) return;
    tab->remote_feeding = true;
    cui_vterm_feed(tab->session, data, len);
    tab->remote_feeding = false;
}

static void destroy_term_tab_resources(mcode_app *app, mcode_term_tab *tab) {
    if (!tab) return;
    if (tab->is_remote && tab->remote_term_id[0] && app && app->remote) {
        (void)mcode_remote_term_close(app->remote, tab->remote.worker_id, tab->remote_term_id);
        tab->remote_term_id[0] = '\0';
    }
    if (tab->session) {
        cui_vterm_destroy(tab->session);
        tab->session = NULL;
    }
    free(tab->remote_cb_ctx);
    tab->remote_cb_ctx = NULL;
    mcode_str_free(&tab->remote_pending_in);
    free(tab->pending_cmd);
    tab->pending_cmd = NULL;
    tab->pending_cmd_at = 0.0;
}

static bool term_tab_is_exited(const mcode_term_tab *tab) {
    if (!tab || !tab->session) return true;
    return tab->is_remote ? tab->remote_exited : cui_vterm_has_exited(tab->session);
}

static int term_tab_exit_code(const mcode_term_tab *tab) {
    if (!tab || !tab->session) return 0;
    return tab->is_remote ? tab->remote_exit_code : cui_vterm_exit_code(tab->session);
}

static mcode_term_tab *active_term_tab(mcode_app *app) {
    if (!app || app->term_count <= 0) return NULL;
    if (app->active_term < 0 || app->active_term >= app->term_count) {
        app->active_term = 0;
    }
    return &app->terms[app->active_term];
}

static const char *resolve_project_id_for_cwd(mcode_app *app, const char *cwd) {
    if (!app) return "";
    if (cwd && cwd[0]) {
        mcode_project *cp = mcode_store_find_project_by_path(&app->store, cwd);
        if (cp) return cp->id;
    }
    mcode_thread *sel = mcode_store_selected_thread(&app->store);
    if (sel && sel->project_id[0]) return sel->project_id;
    if (app->store.selected_project_id[0]) return app->store.selected_project_id;
    if (app->store.project_count > 0) return app->store.projects[0].id;
    return "";
}

bool mcode_ui_term_tab_matches(const mcode_term_tab *tab, const char *project_id, const char *cwd) {
    if (!tab) return false;
    bool want_proj = (project_id && project_id[0] != '\0');
    bool has_proj = (tab->project_id[0] != '\0');
    bool want_cwd = (cwd && cwd[0] != '\0');
    bool has_cwd = (tab->cwd[0] != '\0');

    if (want_proj && has_proj) {
        if (strcmp(tab->project_id, project_id) != 0) return false;
        if (want_cwd && has_cwd && strcmp(tab->cwd, cwd) != 0) return false;
        return true;
    }
    if (!want_proj && !has_proj) {
        if (want_cwd && has_cwd) return strcmp(tab->cwd, cwd) == 0;
        return true;
    }
    if (want_cwd && has_cwd) {
        return strcmp(tab->cwd, cwd) == 0;
    }
    return false;
}

static int count_scope_tabs(const mcode_app *app, const char *project_id, const char *cwd) {
    if (!app) return 0;
    int count = 0;
    for (int i = 0; i < app->term_count; ++i) {
        if (mcode_ui_term_tab_matches(&app->terms[i], project_id, cwd)) count++;
    }
    return count;
}

bool mcode_ui_can_add_terminal_tab(const mcode_app *app, const char *project_id, const char *cwd) {
    if (!app) return false;
    mcode_remote_ws_ref rem_ws;
    if (resolve_terminal_remote_ws(app, project_id, cwd, NULL, &rem_ws, NULL) &&
        !mcode_ui_remote_term_is_ready(app, &rem_ws)) {
        return false;
    }
    int scope_count = count_scope_tabs(app, project_id, cwd);
    if (scope_count >= MCODE_MAX_PROJECT_TERM_TABS) return false;
    if (app->term_count < MCODE_MAX_TERM_TABS) return true;
    /* Room exists via LRU eviction as long as at least one tab belongs to another scope. */
    return scope_count < app->term_count;
}

static int find_best_tab_for_scope(const mcode_app *app, const char *project_id, const char *cwd) {
    if (!app) return -1;
    int best = -1;
    uint64_t best_seq = 0;
    for (int i = 0; i < app->term_count; ++i) {
        const mcode_term_tab *t = &app->terms[i];
        if (!t->session || !mcode_ui_term_tab_matches(t, project_id, cwd)) continue;
        if (best < 0 || t->last_active_seq >= best_seq) {
            best = i;
            best_seq = t->last_active_seq;
        }
    }
    return best;
}

static void select_term_tab(mcode_app *app, int idx, bool close_search, bool want_focus) {
    if (!app || idx < 0 || idx >= app->term_count) return;
    if (app->active_term >= 0 && app->active_term < app->term_count &&
        app->active_term != idx && app->terms[app->active_term].session) {
        cui_vterm_search_clear(app->terms[app->active_term].session);
    }
    app->active_term = idx;
    app->terms[idx].last_active_seq = ++app->term_active_seq;
    app->term_search_applied[0] = '\0';
    if (close_search) app->term_search_open = false;
    if (want_focus) app->term_want_focus = true;
}

static bool evict_lru_other_scope_tab(mcode_app *app, const char *project_id, const char *cwd) {
    if (!app || app->term_count <= 0) return false;
    int victim = -1;
    int victim_tier = 99;
    uint64_t victim_seq = UINT64_MAX;
    for (int i = 0; i < app->term_count; ++i) {
        const mcode_term_tab *t = &app->terms[i];
        if (mcode_ui_term_tab_matches(t, project_id, cwd)) continue;
        int tier = term_tab_is_exited(t) ? 0
                 : (!t->is_custom_cmd ? 1 : 2);
        if (victim < 0 || tier < victim_tier ||
            (tier == victim_tier && t->last_active_seq < victim_seq)) {
            victim = i;
            victim_tier = tier;
            victim_seq = t->last_active_seq;
        }
    }
    if (victim < 0) return false;
    destroy_term_tab_resources(app, &app->terms[victim]);
    if (victim + 1 < app->term_count) {
        memmove(&app->terms[victim], &app->terms[victim + 1],
                (size_t)(app->term_count - victim - 1) * sizeof app->terms[0]);
    }
    app->term_count--;
    memset(&app->terms[app->term_count], 0, sizeof app->terms[0]);
    if (victim == app->active_term) app->active_term = -1;
    else if (victim < app->active_term) app->active_term--;
    return true;
}

cui_vterm_session *mcode_ui_active_terminal(mcode_app *app) {
    mcode_term_tab *tab = active_term_tab(app);
    return tab ? tab->session : NULL;
}

bool mcode_ui_add_terminal_tab(mcode_app *app, const char *cwd, const char *project_id) {
    return mcode_ui_add_terminal_tab_cmd(app, cwd, project_id, NULL, NULL, NULL);
}

bool mcode_ui_add_terminal_tab_cmd(mcode_app *app, const char *cwd, const char *project_id,
                                   const char *label_override,
                                   const char *exe, const char *const *argv) {
    if (!app) return false;
    mcode_remote_ws_ref rem_ws;
    bool is_remote = resolve_terminal_remote_ws(app, project_id, cwd, NULL, &rem_ws, NULL);
    if (is_remote) {
        if (exe && exe[0]) return false;
        if (!mcode_ui_remote_term_is_ready(app, &rem_ws)) return false;
    }
    if (app->term_count >= MCODE_MAX_TERM_TABS &&
        !evict_lru_other_scope_tab(app, project_id, cwd)) {
        return false;
    }

    int next_id = app->term_next_num + 1;
    cui_vterm_session *sess = NULL;
    remote_term_cb_ctx *cb_ctx = NULL;
    char rem_req_id[32] = "";
    int init_cols = 80;
    int init_rows = 24;

    if (is_remote) {
        cui_vterm_session *cur_s = mcode_ui_active_terminal(app);
        if (cur_s) {
            int cc = cui_vterm_cols(cur_s);
            int cr = cui_vterm_rows(cur_s);
            if (cc >= 2 && cc <= 500) init_cols = cc;
            if (cr >= 1 && cr <= 200) init_rows = cr;
        }
        cb_ctx = (remote_term_cb_ctx *)calloc(1, sizeof *cb_ctx);
        if (!cb_ctx) return false;
        cb_ctx->app = app;
        cb_ctx->tab_id = next_id;

        cui_vterm_desc desc;
        memset(&desc, 0, sizeof desc);
        desc.cols = init_cols;
        desc.rows = init_rows;
        desc.scrollback_lines = 5000;
        desc.no_pty = true;
        desc.user = cb_ctx;
        desc.on_input = on_remote_term_input;
        sess = cui_vterm_create(&desc);
        if (!sess) {
            free(cb_ctx);
            return false;
        }
        if (!mcode_remote_term_open(app->remote, &rem_ws, init_cols, init_rows,
                                    rem_req_id, sizeof rem_req_id)) {
            cui_vterm_destroy(sess);
            free(cb_ctx);
            return false;
        }
    } else {
        cui_vterm_desc desc = make_term_desc(cwd);
        char shell_buf[MCODE_PATH_MAX];
        const char *shell_argv[3] = { NULL, "-NoLogo", NULL };
        if (exe && exe[0]) {
            desc.shell = exe;
            if (argv && argv[0]) desc.argv = argv;
        } else if (mcode_default_terminal_shell(shell_buf, sizeof shell_buf)) {
            shell_argv[0] = shell_buf;
            desc.shell = shell_buf;
            desc.argv = shell_argv;
        }
        mcode_git_auth_env ga;
        memset(&ga, 0, sizeof ga);
        if (app->chrome && app->chrome->settings.mcode.github_token[0]) {
            if (mcode_git_auth_env_build(&ga, app->chrome->settings.mcode.github_token,
                                         -1, false, false, true)) {
                desc.env = ga.ptrs;
            }
        }
        sess = cui_vterm_create(&desc);
        mcode_git_auth_env_free(&ga);
        if (!sess) return false;
    }

    int idx = app->term_count++;
    mcode_term_tab *tab = &app->terms[idx];
    memset(tab, 0, sizeof *tab);
    tab->session = sess;
    tab->is_custom_cmd = (exe != NULL && exe[0] != '\0');
    snprintf(tab->cwd, sizeof tab->cwd, "%s", (cwd && cwd[0]) ? cwd : "");
    snprintf(tab->project_id, sizeof tab->project_id, "%s",
             (project_id && project_id[0]) ? project_id : "");
    app->term_next_num = next_id;
    tab->id = next_id;
    if (is_remote) {
        tab->is_remote = true;
        tab->remote = rem_ws;
        snprintf(tab->remote_req_id, sizeof tab->remote_req_id, "%s", rem_req_id);
        tab->remote_connecting = true;
        tab->remote_last_cols = init_cols;
        tab->remote_last_rows = init_rows;
        tab->remote_cb_ctx = cb_ctx;
        mcode_str_init(&tab->remote_pending_in);
    }
    if (label_override && label_override[0]) {
        snprintf(tab->label, sizeof tab->label, "%s", label_override);
    } else {
        const char *base = NULL;
        if (cwd && cwd[0]) {
            const char *sl = strrchr(cwd, '/');
            const char *bs = strrchr(cwd, '\\');
            if (bs && (!sl || bs > sl)) sl = bs;
            base = (sl && sl[1]) ? (sl + 1) : cwd;
        }
        if (base && base[0]) {
            snprintf(tab->label, sizeof tab->label, "%s #%d", base, app->term_next_num);
        } else {
            snprintf(tab->label, sizeof tab->label, "Terminal %d", app->term_next_num);
        }
    }
    select_term_tab(app, idx, true, true);
    return true;
}

void mcode_ui_close_terminal_tab(mcode_app *app, int idx) {
    if (!app || idx < 0 || idx >= app->term_count) return;
    char closed_proj[MCODE_ID_MAX];
    char closed_cwd[MCODE_PATH_MAX];
    snprintf(closed_proj, sizeof closed_proj, "%s", app->terms[idx].project_id);
    snprintf(closed_cwd, sizeof closed_cwd, "%s", app->terms[idx].cwd);
    bool was_active = (idx == app->active_term);

    destroy_term_tab_resources(app, &app->terms[idx]);
    if (idx + 1 < app->term_count) {
        memmove(&app->terms[idx], &app->terms[idx + 1],
                (size_t)(app->term_count - idx - 1) * sizeof app->terms[0]);
    }
    app->term_count--;
    memset(&app->terms[app->term_count], 0, sizeof app->terms[0]);
    if (app->term_count == 0) {
        app->active_term = -1;
        app->store.show_terminal_panel = false;
        app->term_search_open = false;
        app->term_search_applied[0] = '\0';
        mcode_ui_mark_dirty(app);
    } else if (was_active) {
        int next = find_best_tab_for_scope(app, closed_proj, closed_cwd);
        if (next >= 0) {
            app->active_term = next;
            app->terms[next].last_active_seq = ++app->term_active_seq;
        } else {
            app->active_term = -1;
        }
        app->term_search_applied[0] = '\0';
        app->term_want_focus = true;
    } else {
        if (idx < app->active_term) app->active_term--;
        if (app->active_term >= app->term_count) app->active_term = app->term_count - 1;
        app->term_search_applied[0] = '\0';
        app->term_want_focus = true;
    }
}

void mcode_ui_close_project_terminals(mcode_app *app, const char *project_id) {
    if (!app || !project_id || !project_id[0]) return;
    for (int i = app->term_count - 1; i >= 0; --i) {
        if (strcmp(app->terms[i].project_id, project_id) != 0) continue;
        destroy_term_tab_resources(app, &app->terms[i]);
        if (i + 1 < app->term_count) {
            memmove(&app->terms[i], &app->terms[i + 1],
                    (size_t)(app->term_count - i - 1) * sizeof app->terms[0]);
        }
        app->term_count--;
        memset(&app->terms[app->term_count], 0, sizeof app->terms[0]);
        if (i == app->active_term) {
            app->active_term = -1;
            app->term_search_open = false;
            app->term_search_applied[0] = '\0';
        } else if (i < app->active_term) {
            app->active_term--;
        }
    }
}

bool mcode_ui_terminal_is_focused(const mcode_app *app, cui_ctx *ui) {
    if (!app || !ui || !app->store.show_terminal_panel) return false;
    if (app->term_widget_id && cui_is_focused(ui, app->term_widget_id)) return true;
    if (app->term_search_open && app->term_find_id && cui_is_focused(ui, app->term_find_id)) return true;
    return false;
}

bool mcode_ui_poll_terminals(mcode_app *app, bool *out_any_visible_running) {
    if (out_any_visible_running) *out_any_visible_running = false;
    if (!app) return false;
    bool dirty = false;
    bool vis_run = false;
    double now = mcode_now_mono();
    for (int i = 0; i < app->term_count; ++i) {
        mcode_term_tab *tab = &app->terms[i];
        cui_vterm_session *s = tab->session;
        if (!s) continue;
        if (cui_vterm_poll(s)) dirty = true;
        if (tab->pending_cmd) {
            if (term_tab_is_exited(tab)) {
                free(tab->pending_cmd);
                tab->pending_cmd = NULL;
                tab->pending_cmd_at = 0.0;
            } else {
                bool still_busy = false;
                if (!tab->is_remote && now < tab->pending_cmd_at + 2.0) {
                    int cpid = cui_vterm_child_pid(s);
                    int fpid = cui_vterm_fg_pid(s);
                    if (cpid > 0 && fpid > 0 && fpid != cpid) still_busy = true;
                }
                if (now >= tab->pending_cmd_at && !still_busy) {
                    cui_vterm_scroll_to_bottom(s);
                    cui_vterm_write(s, tab->pending_cmd, strlen(tab->pending_cmd));
                    free(tab->pending_cmd);
                    tab->pending_cmd = NULL;
                    tab->pending_cmd_at = 0.0;
                    dirty = true;
                } else {
                    vis_run = true;
                }
            }
        }
        if (app->store.show_terminal_panel) {
            bool running = tab->is_remote ? (tab->remote_ready || tab->remote_connecting)
                                          : cui_vterm_is_running(s);
            if (running) vis_run = true;
        }
    }
    if (out_any_visible_running) *out_any_visible_running = vis_run;
    return dirty;
}

void mcode_ui_destroy_all_terminals(mcode_app *app) {
    if (!app) return;
    for (int i = 0; i < app->term_count; ++i) {
        destroy_term_tab_resources(app, &app->terms[i]);
    }
    app->term_count = 0;
    app->active_term = -1;
}

void mcode_ui_handle_remote_term_event(mcode_app *app, const mcode_remote_ws_event *ev) {
    if (!app || !ev) return;

    if (ev->kind == MCODE_REM_WS_TERM_OPENED) {
        mcode_term_tab *tab = NULL;
        if (ev->req_id[0]) {
            for (int i = 0; i < app->term_count; ++i) {
                if (app->terms[i].is_remote &&
                    strcmp(app->terms[i].remote_req_id, ev->req_id) == 0) {
                    tab = &app->terms[i];
                    break;
                }
            }
        }
        if (!tab) {
            /* Tab was closed before term.opened arrived; release the remote PTY immediately. */
            if (ev->ok && ev->term_id[0] && app->remote) {
                (void)mcode_remote_term_close(app->remote, ev->ws.worker_id, ev->term_id);
            }
            return;
        }
        tab->remote_req_id[0] = '\0';
        tab->remote_connecting = false;
        if (!ev->ok || !ev->term_id[0]) {
            tab->remote_ready = false;
            tab->remote_exited = true;
            tab->remote_exit_code = -1;
            snprintf(tab->remote_error, sizeof tab->remote_error, "%s",
                     ev->error[0] ? ev->error : "Could not open remote terminal.");
            mcode_str_clear(&tab->remote_pending_in);
            return;
        }
        snprintf(tab->remote_term_id, sizeof tab->remote_term_id, "%s", ev->term_id);
        if (!tab->cwd[0] && ev->term_cwd[0]) {
            snprintf(tab->cwd, sizeof tab->cwd, "%s", ev->term_cwd);
        }
        tab->remote_ready = true;
        tab->remote_exited = false;
        tab->remote_exit_code = 0;
        tab->remote_error[0] = '\0';

        if (tab->session && app->remote) {
            int cols = cui_vterm_cols(tab->session);
            int rows = cui_vterm_rows(tab->session);
            if (cols != tab->remote_last_cols || rows != tab->remote_last_rows) {
                tab->remote_last_cols = cols;
                tab->remote_last_rows = rows;
                (void)mcode_remote_term_resize(app->remote, tab->remote.worker_id,
                                               tab->remote_term_id, cols, rows);
            }
            if (tab->remote_pending_in.len > 0) {
                (void)mcode_remote_term_input(app->remote, tab->remote.worker_id,
                                              tab->remote_term_id,
                                              tab->remote_pending_in.data,
                                              tab->remote_pending_in.len);
                mcode_str_clear(&tab->remote_pending_in);
            }
        }
    } else if (ev->kind == MCODE_REM_WS_TERM_OUTPUT) {
        if (!ev->term_id[0] || !ev->text || ev->text_len == 0) return;
        for (int i = 0; i < app->term_count; ++i) {
            mcode_term_tab *tab = &app->terms[i];
            if (tab->is_remote &&
                strcmp(tab->remote.worker_id, ev->ws.worker_id) == 0 &&
                strcmp(tab->remote_term_id, ev->term_id) == 0) {
                remote_term_feed(tab, ev->text, ev->text_len);
                break;
            }
        }
    } else if (ev->kind == MCODE_REM_WS_TERM_EXIT) {
        if (!ev->term_id[0]) return;
        for (int i = 0; i < app->term_count; ++i) {
            mcode_term_tab *tab = &app->terms[i];
            if (tab->is_remote &&
                strcmp(tab->remote.worker_id, ev->ws.worker_id) == 0 &&
                strcmp(tab->remote_term_id, ev->term_id) == 0) {
                tab->remote_ready = false;
                tab->remote_connecting = false;
                tab->remote_exited = true;
                tab->remote_exit_code = ev->term_exit_code;
                tab->remote_term_id[0] = '\0';
                mcode_str_clear(&tab->remote_pending_in);
                break;
            }
        }
    } else if (ev->kind == MCODE_REM_WS_ERROR && ev->req_id[0]) {
        for (int i = 0; i < app->term_count; ++i) {
            mcode_term_tab *tab = &app->terms[i];
            if (tab->is_remote && strcmp(tab->remote_req_id, ev->req_id) == 0) {
                tab->remote_req_id[0] = '\0';
                tab->remote_connecting = false;
                tab->remote_ready = false;
                tab->remote_exited = true;
                tab->remote_exit_code = -1;
                snprintf(tab->remote_error, sizeof tab->remote_error, "%s",
                         ev->error[0] ? ev->error : "Remote terminal failed.");
                mcode_str_clear(&tab->remote_pending_in);
                break;
            }
        }
    }
}

void mcode_ui_sync_remote_terminals(mcode_app *app) {
    if (!app) return;
    for (int i = 0; i < app->term_count; ++i) {
        mcode_term_tab *tab = &app->terms[i];
        if (!tab->is_remote) continue;
        if (!tab->remote_ready && !tab->remote_connecting) continue;
        const mcode_remote_worker *w = app->remote
            ? mcode_remote_find_worker(app->remote, tab->remote.worker_id) : NULL;
        if (!w || !w->online) {
            tab->remote_ready = false;
            tab->remote_connecting = false;
            tab->remote_exited = true;
            tab->remote_exit_code = -1;
            tab->remote_term_id[0] = '\0';
            tab->remote_req_id[0] = '\0';
            snprintf(tab->remote_error, sizeof tab->remote_error,
                     "Remote machine disconnected.");
            mcode_str_clear(&tab->remote_pending_in);
            static const char notice[] = "\r\n\x1b[2m[Remote connection closed]\x1b[0m\r\n";
            remote_term_feed(tab, notice, sizeof(notice) - 1);
        }
    }
}

bool mcode_ui_ensure_terminal_for(mcode_app *app, const char *project_id, const char *cwd,
                                  bool focus_if_switched) {
    if (!app) return false;
    if (app->active_term >= 0 && app->active_term < app->term_count) {
        mcode_term_tab *cur = &app->terms[app->active_term];
        if (cur->session && mcode_ui_term_tab_matches(cur, project_id, cwd)) {
            return true;
        }
    }
    int match = find_best_tab_for_scope(app, project_id, cwd);
    if (match >= 0) {
        select_term_tab(app, match, true, focus_if_switched);
        return true;
    }
    bool prev_want_focus = app->term_want_focus;
    bool ok = mcode_ui_add_terminal_tab(app, cwd, project_id);
    /* Passive project/thread switches should not steal focus from the chat composer. */
    if (!focus_if_switched) app->term_want_focus = prev_want_focus;
    return ok;
}

bool mcode_ui_ensure_terminal(mcode_app *app, const char *cwd) {
    if (!app) return false;
    return mcode_ui_ensure_terminal_for(app, resolve_project_id_for_cwd(app, cwd), cwd, true);
}

bool mcode_ui_restart_active_terminal(mcode_app *app, const char *project_id, const char *cwd) {
    if (!app) return false;
    app->term_search_open = false;
    app->term_search_buf[0] = '\0';
    app->term_search_applied[0] = '\0';
    mcode_term_tab *tab = (app->active_term >= 0 && app->active_term < app->term_count)
        ? &app->terms[app->active_term] : NULL;
    if (!tab || !mcode_ui_term_tab_matches(tab, project_id, cwd)) {
        return mcode_ui_ensure_terminal_for(app, project_id, cwd, true);
    }
    free(tab->pending_cmd);
    tab->pending_cmd = NULL;
    tab->pending_cmd_at = 0.0;
    if (tab->is_remote) {
        if (!mcode_ui_remote_term_is_ready(app, &tab->remote)) {
            snprintf(tab->remote_error, sizeof tab->remote_error,
                     "Remote machine is offline.");
            tab->remote_exited = true;
            tab->remote_exit_code = -1;
            return false;
        }
        if (tab->remote_term_id[0] && app->remote) {
            (void)mcode_remote_term_close(app->remote, tab->remote.worker_id, tab->remote_term_id);
            tab->remote_term_id[0] = '\0';
        }
        if (tab->session) {
            cui_vterm_restart(tab->session, NULL);
        }
        int cols = tab->session ? cui_vterm_cols(tab->session) : 80;
        int rows = tab->session ? cui_vterm_rows(tab->session) : 24;
        tab->remote_req_id[0] = '\0';
        tab->remote_error[0] = '\0';
        tab->remote_ready = false;
        tab->remote_exited = false;
        tab->remote_exit_code = 0;
        mcode_str_clear(&tab->remote_pending_in);
        if (!mcode_remote_term_open(app->remote, &tab->remote, cols, rows,
                                    tab->remote_req_id, sizeof tab->remote_req_id)) {
            tab->remote_connecting = false;
            tab->remote_exited = true;
            tab->remote_exit_code = -1;
            snprintf(tab->remote_error, sizeof tab->remote_error,
                     "Could not restart remote terminal.");
            return false;
        }
        tab->remote_connecting = true;
        tab->remote_last_cols = cols;
        tab->remote_last_rows = rows;
        app->term_want_focus = true;
        return true;
    }
    cui_vterm_desc desc = make_term_desc(cwd);
    char shell_buf[MCODE_PATH_MAX];
    const char *shell_argv[3] = { NULL, "-NoLogo", NULL };
    if (mcode_default_terminal_shell(shell_buf, sizeof shell_buf)) {
        shell_argv[0] = shell_buf;
        desc.shell = shell_buf;
        desc.argv = shell_argv;
    }
    if (tab->session) {
        cui_vterm_restart(tab->session, &desc);
    } else {
        tab->session = cui_vterm_create(&desc);
    }
    snprintf(tab->cwd, sizeof tab->cwd, "%s", (cwd && cwd[0]) ? cwd : "");
    app->term_want_focus = true;
    return tab->session != NULL;
}

static void restart_active_terminal(mcode_app *app, const char *project_id, const char *cwd) {
    (void)mcode_ui_restart_active_terminal(app, project_id, cwd);
}

static void close_term_search(mcode_app *app) {
    app->term_search_open = false;
    app->term_search_applied[0] = '\0';
    cui_vterm_session *term = mcode_ui_active_terminal(app);
    if (term) cui_vterm_search_clear(term);
    app->term_want_focus = true;
}

static bool on_term_key(void *user, cui_key key, int mods) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return false;
    int exact_mods = mods & (CUI_MOD_CTRL | CUI_MOD_ALT | CUI_MOD_SHIFT | CUI_MOD_SUPER);
    if (exact_mods == CUI_MOD_PRIMARY && key == CUI_KEY_F) {
        app->term_search_open = true;
        app->term_search_want_focus = true;
        return true;
    }
    if (app->term_search_open && key == CUI_KEY_ESCAPE) {
        close_term_search(app);
        return true;
    }
    /* Intercept toggle_terminal before vterm encodes Ctrl+<key> (e.g. Ctrl+J -> LF on Linux/Windows). */
    if (!mcode_ui_any_modal_open(app) &&
        !(app->chrome && (app->chrome->settings_open ||
                          app->chrome->palette_open ||
                          app->chrome->app_modal_open))) {
        cui_key_combo toggle_combo = { CUI_MOD_PRIMARY, CUI_KEY_J };
        if (app->chrome) {
            int kb = app_settings_find_keybinding(&app->chrome->settings, "toggle_terminal");
            if (kb >= 0 && kb < app->chrome->settings.keybinding_count) {
                toggle_combo = app->chrome->settings.keybindings[kb].combo;
            }
        }
        int want_mods = toggle_combo.mods & (CUI_MOD_CTRL | CUI_MOD_ALT | CUI_MOD_SHIFT | CUI_MOD_SUPER);
        if (toggle_combo.key != CUI_KEY_NONE && key == toggle_combo.key && exact_mods == want_mods) {
            mcode_app_action_toggle_terminal(NULL, app);
            return true;
        }
    }
    return false;
}

void mcode_ui_draw_terminal(mcode_app *app, cui_ctx *ui, mcode_thread *thread) {
    mcode_project *proj = thread ? mcode_store_find_project(&app->store, thread->project_id) : NULL;
    if (!proj && app->store.selected_project_id[0]) {
        proj = mcode_store_find_project(&app->store, app->store.selected_project_id);
    }
    if (!proj && app->store.project_count > 0) proj = &app->store.projects[0];
    const char *cwd = (thread && thread->workdir[0]) ? thread->workdir
                    : (proj ? proj->path : NULL);
    const char *proj_id = proj ? proj->id : "";

    mcode_remote_ws_ref rem_ws;
    bool is_remote = resolve_terminal_remote_ws(app, proj_id, cwd, thread, &rem_ws, NULL);
    const mcode_remote_worker *rem_worker = (is_remote && app->remote)
        ? mcode_remote_find_worker(app->remote, rem_ws.worker_id) : NULL;
    bool rem_offline = is_remote && (!rem_worker || !rem_worker->online);
    bool rem_syncing = is_remote && rem_worker && rem_worker->online && !rem_worker->state_synced;
    bool rem_legacy = is_remote && rem_worker && rem_worker->online && rem_worker->state_synced &&
                      !rem_worker->supports_terminal_rpc;
    const char *rem_name = is_remote
        ? ((thread && thread->remote_worker_name[0]) ? thread->remote_worker_name
           : (proj && proj->remote_worker_name[0]) ? proj->remote_worker_name
           : (rem_worker && rem_worker->name[0]) ? rem_worker->name
                                                 : rem_ws.worker_id)
        : NULL;

    if (!is_remote || (!rem_offline && !rem_syncing && !rem_legacy)) {
        mcode_ui_ensure_terminal_for(app, proj_id, cwd, false);
    } else {
        int existing = find_best_tab_for_scope(app, proj_id, cwd);
        if (existing >= 0 && existing != app->active_term) {
            select_term_tab(app, existing, true, false);
        }
    }
    mcode_term_tab *cur_tab = (app->active_term >= 0 && app->active_term < app->term_count)
        ? &app->terms[app->active_term] : NULL;
    if (cur_tab && !mcode_ui_term_tab_matches(cur_tab, proj_id, cwd)) {
        cur_tab = NULL;
    }
    cui_vterm_session *term = cur_tab ? cur_tab->session : NULL;
    int scope_count = count_scope_tabs(app, proj_id, cwd);

    bool exited = cur_tab && term_tab_is_exited(cur_tab);
    int exit_code = cur_tab ? term_tab_exit_code(cur_tab) : 0;

    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    cui_color bar_bg = mcode_ui_chrome_bg(ui);

    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = bar_bg, .gap = 0) {
        /* Terminal toolbar with multi-tab strip + quick actions */
        cui_row(ui, .width = CUI_FILL, .height = CUI_PX(34), .bg = bar_bg,
                .pad_x = 10, .gap = 5, .align = CUI_ALIGN_CENTER) {
            cui_icon(ui, CUI_ICON_SQUARE_TERMINAL, 14, CUI_COLOR_TEXT_SECONDARY);
            if (is_remote && rem_name && rem_name[0]) {
                cui_badge(ui, rem_name, .icon = CUI_ICON_MONITOR,
                          .tone = rem_offline ? CUI_TONE_DANGER : CUI_TONE_INFO,
                          .size = CUI_SIZE_SM);
            }

            int close_idx = -1;
            int select_idx = -1;
            for (int i = 0; i < app->term_count; ++i) {
                mcode_term_tab *t = &app->terms[i];
                if (!mcode_ui_term_tab_matches(t, proj_id, cwd)) continue;
                bool is_act = (i == app->active_term);
                const char *osc = t->session ? cui_vterm_title(t->session) : NULL;
                char tab_lbl[64];
                if (osc && osc[0] && strlen(osc) <= 18) {
                    snprintf(tab_lbl, sizeof tab_lbl, "%s", osc);
                } else {
                    snprintf(tab_lbl, sizeof tab_lbl, "%s", t->label[0] ? t->label : "Terminal");
                }

                cui_push_id_int(ui, t->id ? t->id : (i + 1));
                cui_row(ui, .gap = 2, .radius = 5.0f, .align = CUI_ALIGN_CENTER,
                        .border = is_act ? 1.0f : 0.0f,
                        .border_color = dark ? cui_color_of(ui, CUI_COLOR_BORDER)
                                             : cui_alpha(fg, 0.12f),
                        .bg = is_act ? cui_color_of(ui, CUI_COLOR_SURFACE)
                                     : CUI_RGBA(0x00000001u)) {
                    bool sel_clk = cui_card_begin(ui, &(cui_card_opts){
                        .id = "ttab",
                        .dir = CUI_ROW,
                        .align = CUI_ALIGN_CENTER,
                        .pad_x = 7,
                        .pad_y = 3,
                        .gap = 4,
                        .hoverable = true,
                        .border = -1.0f,
                        .radius = 5.0f,
                        .bg = CUI_RGBA(0x00000001u),
                    });
                    cui_text(ui, tab_lbl,
                             .font = is_act ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                             .size = 11.5f,
                             .color = is_act ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY,
                             .nowrap = true);
                    cui_card_end(ui);
                    if (t->cwd[0]) cui_tooltip(ui, t->cwd);
                    if (sel_clk && i != app->active_term) {
                        select_idx = i;
                    }
                    if (scope_count > 1) {
                        if (cui_icon_button(ui, CUI_ICON_X, .size = CUI_SIZE_SM,
                                            .variant = CUI_BUTTON_GHOST, .width = CUI_PX(18),
                                            .tooltip = "Close Terminal Tab")) {
                            close_idx = i;
                        }
                    }
                }
                cui_pop_id(ui);
            }
            if (select_idx >= 0 && select_idx != app->active_term && close_idx < 0) {
                select_term_tab(app, select_idx, false, true);
                cur_tab = active_term_tab(app);
                term = cur_tab ? cur_tab->session : NULL;
                exited = cur_tab && term_tab_is_exited(cur_tab);
                exit_code = cur_tab ? term_tab_exit_code(cur_tab) : 0;
            }
            if (close_idx >= 0) {
                mcode_ui_close_terminal_tab(app, close_idx);
                cur_tab = (app->active_term >= 0 && app->active_term < app->term_count)
                    ? &app->terms[app->active_term] : NULL;
                if (cur_tab && !mcode_ui_term_tab_matches(cur_tab, proj_id, cwd)) {
                    cur_tab = NULL;
                }
                term = cur_tab ? cur_tab->session : NULL;
                exited = cur_tab && term_tab_is_exited(cur_tab);
                exit_code = cur_tab ? term_tab_exit_code(cur_tab) : 0;
            }

            if (mcode_ui_can_add_terminal_tab(app, proj_id, cwd)) {
                if (cui_icon_button(ui, CUI_ICON_PLUS, .size = CUI_SIZE_SM,
                                    .variant = CUI_BUTTON_GHOST,
                                    .tooltip = "New Terminal Tab")) {
                    mcode_ui_add_terminal_tab(app, cwd, proj_id);
                    cur_tab = active_term_tab(app);
                    term = cur_tab ? cur_tab->session : NULL;
                    exited = cur_tab && term_tab_is_exited(cur_tab);
                    exit_code = cur_tab ? term_tab_exit_code(cur_tab) : 0;
                }
            }

            if (cur_tab && cur_tab->is_remote && cur_tab->remote_connecting) {
                cui_badge(ui, "Connecting...", .size = CUI_SIZE_SM);
            } else if (exited) {
                bool rem_err = (cur_tab && cur_tab->is_remote && cur_tab->remote_error[0] != '\0');
                if (rem_err) {
                    const char *elbl = strstr(cur_tab->remote_error, "disconnected")
                        ? "Disconnected" : "Error";
                    cui_badge(ui, elbl, .tone = CUI_TONE_DANGER, .size = CUI_SIZE_SM);
                    cui_tooltip(ui, cur_tab->remote_error);
                } else {
                    char code_lbl[32];
                    snprintf(code_lbl, sizeof code_lbl, "exit %d", exit_code);
                    cui_badge(ui, code_lbl,
                              .tone = exit_code == 0 ? CUI_TONE_SUCCESS : CUI_TONE_DANGER);
                }
                bool restart_disabled = cur_tab && cur_tab->is_remote &&
                                        !mcode_ui_remote_term_is_ready(app, &cur_tab->remote);
                if (cui_button(ui, "Restart", .variant = CUI_BUTTON_OUTLINE,
                               .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW,
                               .disabled = restart_disabled,
                               .tooltip = restart_disabled
                                   ? "Remote machine is offline"
                                   : "Restart shell in this tab")) {
                    const char *rcwd = (cur_tab && cur_tab->cwd[0]) ? cur_tab->cwd : cwd;
                    restart_active_terminal(app, proj_id, rcwd);
                    cur_tab = active_term_tab(app);
                    if (cur_tab) cur_tab->is_custom_cmd = false;
                    term = cur_tab ? cur_tab->session : NULL;
                    exited = cur_tab && term_tab_is_exited(cur_tab);
                    exit_code = cur_tab ? term_tab_exit_code(cur_tab) : 0;
                }
            }

            if (proj && proj->action_count > 0) {
                cui_box(ui, .width = CUI_PX(1), .height = CUI_PX(16),
                        .bg = CUI_COLOR_BORDER) {}
                bool actions_disabled = is_remote && !mcode_ui_remote_term_is_ready(app, &rem_ws);
                for (int i = 0; i < proj->action_count && i < 4; ++i) {
                    cui_push_id_int(ui, 100 + i);
                    if (cui_button(ui, proj->actions[i].name, .variant = CUI_BUTTON_OUTLINE,
                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_PLAY,
                                   .disabled = actions_disabled,
                                   .tooltip = proj->actions[i].command)) {
                        mcode_ui_run_terminal_cmd(app, ui, proj->actions[i].command, cwd);
                        cur_tab = active_term_tab(app);
                        term = cur_tab ? cur_tab->session : NULL;
                        exited = cur_tab && term_tab_is_exited(cur_tab);
                        exit_code = cur_tab ? term_tab_exit_code(cur_tab) : 0;
                    }
                    cui_pop_id(ui);
                }
            }

            cui_spacer(ui);

            if (proj) {
                if (cui_icon_button(ui, CUI_ICON_SLIDERS_HORIZONTAL, .tooltip = "Project Quick Actions & Config")) {
                    mcode_app_action_project_actions(ui, app);
                }
            }
            if (cui_icon_button(ui, CUI_ICON_SEARCH, .tooltip = "Find in Terminal")) {
                if (app->term_search_open) {
                    close_term_search(app);
                } else {
                    app->term_search_open = true;
                    app->term_search_want_focus = true;
                }
            }
            if (cui_icon_button(ui, CUI_ICON_TRASH_2, .tooltip = "Clear Terminal")) {
                if (term) cui_vterm_clear(term, true);
                app->term_want_focus = true;
            }
            if (cui_icon_button(ui, CUI_ICON_X, .tooltip = "Close Terminal Drawer")) {
                if (term) cui_vterm_search_clear(term);
                app->store.show_terminal_panel = false;
                app->term_search_open = false;
                app->term_search_applied[0] = '\0';
                mcode_ui_mark_dirty(app);
            }
        }

        /* Optional inline find bar */
        if (app->term_search_open && term) {
            cui_separator(ui);
            cui_row(ui, .width = CUI_FILL, .pad_x = 12, .pad_y = 4, .gap = 6,
                    .align = CUI_ALIGN_CENTER) {
                cui_id pre_find_id = cui_make_id(ui, "mcode-term-find");
                bool find_was_focused = cui_is_focused(ui, pre_find_id);
                bool esc_pressed = cui_key_pressed(ui, CUI_KEY_ESCAPE);

                int sflags = cui_search(ui, "mcode-term-find",
                                        app->term_search_buf, sizeof app->term_search_buf,
                                        .placeholder = "Find in terminal...",
                                        .width = CUI_PX(240), .size = CUI_SIZE_SM);
                cui_id find_id = cui_last_id(ui);
                app->term_find_id = find_id;
                if (app->term_search_want_focus) {
                    cui_set_focus(ui, find_id);
                    app->term_search_want_focus = false;
                }
                if (strcmp(app->term_search_buf, app->term_search_applied) != 0) {
                    snprintf(app->term_search_applied, sizeof app->term_search_applied,
                             "%s", app->term_search_buf);
                    cui_vterm_search(term, app->term_search_applied, false);
                }
                if (sflags & CUI_SUBMITTED) {
                    if (cui_key_mods(ui) & CUI_MOD_SHIFT) {
                        cui_vterm_search_prev(term);
                    } else {
                        cui_vterm_search_next(term);
                    }
                }
                if (find_was_focused && esc_pressed) {
                    cui_key_consume(ui, CUI_KEY_ESCAPE);
                    close_term_search(app);
                }

                int matches = cui_vterm_search_count(term);
                int current = cui_vterm_search_current(term);
                if (app->term_search_buf[0]) {
                    char mlabel[32];
                    if (matches > 0 && current >= 0) {
                        snprintf(mlabel, sizeof mlabel, "%d / %d", current + 1, matches);
                    } else {
                        snprintf(mlabel, sizeof mlabel, "0 matches");
                    }
                    cui_text(ui, mlabel, .size = 11.5f, .color = CUI_COLOR_TEXT_SECONDARY);
                }
                if (cui_icon_button(ui, CUI_ICON_CHEVRON_UP, .tooltip = "Previous Match")) {
                    cui_vterm_search_prev(term);
                }
                if (cui_icon_button(ui, CUI_ICON_CHEVRON_DOWN, .tooltip = "Next Match")) {
                    cui_vterm_search_next(term);
                }
                cui_spacer(ui);
                if (cui_icon_button(ui, CUI_ICON_X, .tooltip = "Close Find")) {
                    close_term_search(app);
                }
            }
        }

        cui_separator(ui);

        /* Better-C-UI cui::vterm interactive terminal widget */
        if (term) {
            const app_theme_spec *ts = app_theme_current(ui);
            cui_vterm_theme term_theme;
            memset(&term_theme, 0, sizeof term_theme);
            term_theme.bg = ts->term_bg;
            term_theme.fg = ts->term_fg;
            term_theme.cursor = ts->term_cursor;
            term_theme.cursor_text = ts->term_bg;
            term_theme.selection = ts->term_selection;
            for (int i = 0; i < 16; ++i) {
                term_theme.palette[i] = CUI_RGB(ts->term_ansi[i]);
            }
            cui_push_id_int(ui, (cur_tab && cur_tab->id) ? cur_tab->id : 1);
            cui_vterm_result tr = cui_vterm(ui, "mcode-term", term,
                                            .width = CUI_FILL,
                                            .height = CUI_FILL,
                                            .font_size = 12.5f,
                                            .border = -1,
                                            .radius = -1,
                                            .cursor_style = CUI_VTERM_CURSOR_BAR,
                                            .cursor_blink = true,
                                            .visual_bell = true,
                                            .allow_osc52 = true,
                                            .no_file_drop = (cur_tab && cur_tab->is_remote),
                                            .read_only = (cur_tab && cur_tab->is_remote && cur_tab->remote_exited),
                                            .on_key = on_term_key,
                                            .user = app,
                                            .theme = &term_theme);
            cui_pop_id(ui);
            app->term_widget_id = cui_last_id(ui);
            if (cur_tab && cur_tab->is_remote && cur_tab->remote_ready &&
                cur_tab->remote_term_id[0] && app->remote &&
                (tr.cols != cur_tab->remote_last_cols || tr.rows != cur_tab->remote_last_rows)) {
                cur_tab->remote_last_cols = tr.cols;
                cur_tab->remote_last_rows = tr.rows;
                (void)mcode_remote_term_resize(app->remote, cur_tab->remote.worker_id,
                                               cur_tab->remote_term_id, tr.cols, tr.rows);
            }
            if (!app->store.show_terminal_panel) {
                cui_set_focus(ui, 0);
                cui_request_redraw(ui);
            } else if (app->term_want_focus) {
                cui_set_focus(ui, app->term_widget_id);
                app->term_want_focus = false;
            }
            if (tr.clicked_link) {
                cui_app_open_url(tr.clicked_link);
            }
            if (!mcode_ui_any_modal_open(app) && cui_last_hovered(ui) &&
                cui_mouse_clicked(ui, CUI_MOUSE_RIGHT)) {
                mcode_ui_open_terminal_context_menu(app, ui, cwd, proj_id);
            }
        } else if (is_remote && (rem_offline || rem_syncing || rem_legacy)) {
            const char *msg = rem_offline
                ? "Remote machine is offline. Reconnect the worker to use the remote terminal."
                : rem_syncing
                    ? "Connecting to remote host..."
                    : "Update Mcode on this remote machine to enable the remote terminal.";
            cui_column(ui, .id = "remote-term-placeholder", .width = CUI_FILL, .height = CUI_FILL,
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                       .pad = 24, .gap = 8) {
                if (rem_syncing) {
                    cui_spinner(ui, 20.0f);
                } else {
                    cui_icon(ui, CUI_ICON_MONITOR, 22, CUI_COLOR_TEXT_MUTED);
                }
                cui_text(ui, (rem_name && rem_name[0]) ? rem_name : "remote machine",
                         .font = CUI_FONT_MEDIUM, .size = 13.5f,
                         .color = CUI_COLOR_TEXT_SECONDARY);
                cui_text(ui, msg, .size = 12.0f, .color = CUI_COLOR_TEXT_MUTED,
                         .align = CUI_TEXT_CENTER);
            }
        } else {
            cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER, .gap = 8) {
                cui_text(ui, "Integrated terminal failed to start.", .color = CUI_COLOR_TEXT_SECONDARY);
                if (cui_button(ui, "Retry", .variant = CUI_BUTTON_PRIMARY, .size = CUI_SIZE_SM)) {
                    restart_active_terminal(app, proj_id, cwd);
                }
            }
        }
    }
}
