#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_ui_internal.h"
#include "mcode_android.h"
#include "mcode_ios.h"
#include "mcode_remote_proto.h"
#include "mcode_git.h"
#include "mcode_provider_icons.h"
#include "app_log.h"
#include "platform.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#else
#include <sys/stat.h>
#endif

void mcode_ui_format_elapsed(float seconds, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (seconds < 0.0f) seconds = 0.0f;
    int total = (int)seconds;
    if (total < 60) {
        snprintf(out, cap, "%ds", total);
    } else if (total < 3600) {
        snprintf(out, cap, "%dm %ds", total / 60, total % 60);
    } else {
        snprintf(out, cap, "%dh %dm", total / 3600, (total % 3600) / 60);
    }
}

void mcode_ui_mark_dirty(mcode_app *app) {
    if (!app) return;
    app->state_dirty = true;
    app->state_dirty_since = mcode_now_mono();
    app->store.revision++;
}

void mcode_ui_set_project_collapsed(mcode_app *app, mcode_project *proj, bool collapsed) {
    if (!app || !proj) return;
    bool changed = (proj->collapsed != collapsed);
    proj->collapsed = collapsed;
    if (mcode_project_is_remote(proj) &&
        mcode_store_set_remote_project_collapsed(&app->store, proj->id, collapsed)) {
        changed = true;
    }
    if (changed) mcode_ui_mark_dirty(app);
}

void mcode_ui_set_remote_worker_collapsed(mcode_app *app, const char *worker_id, bool collapsed) {
    if (!app || !worker_id || !worker_id[0]) return;
    bool changed = mcode_store_set_remote_worker_collapsed(&app->store, worker_id, collapsed);
    if (app->remote) {
        const mcode_remote_worker *w = mcode_remote_find_worker(app->remote, worker_id);
        if (w && w->collapsed != collapsed) changed = true;
        (void)mcode_remote_set_worker_collapsed(app->remote, worker_id, collapsed);
    }
    if (changed) mcode_ui_mark_dirty(app);
}

static void format_remote_offline_msg(const mcode_remote_client *rc, const char *worker_id,
                                      char *out, size_t cap) {
    if (!out || cap == 0) return;
    const mcode_remote_worker *w = (rc && worker_id && worker_id[0])
        ? mcode_remote_find_worker(rc, worker_id) : NULL;
    if (w && !w->online) {
        const char *wname = w->name[0] ? w->name : w->id;
        mcode_worker_link_state lk = mcode_remote_worker_link(rc, w);
        if (lk == MCODE_WORKER_LINK_OFFLINE) {
            snprintf(out, cap, "%s is offline — wait for it to reconnect.", wname);
        } else {
            snprintf(out, cap, "%s is reconnecting — try again in a moment.", wname);
        }
        return;
    }
    snprintf(out, cap, "Remote relay is not connected.");
}

bool mcode_ui_flush_remote_project_config(mcode_app *app, cui_ctx *ui, mcode_project *proj) {
    if (!app || !proj || !mcode_project_is_remote(proj)) return false;
    const mcode_remote_worker *rw = app->remote
        ? mcode_remote_find_worker(app->remote, proj->remote_worker_id) : NULL;
    if (rw && rw->online && rw->state_synced && !rw->supports_project_config_rpc) {
        proj->remote_config_dirty = false;
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "Update Mcode on this remote machine to save project quick actions & config.",
                              CUI_TONE_WARNING);
        }
        return false;
    }
    char req_id[32] = "";
    if (!mcode_remote_update_project_config(app->remote, proj, req_id, sizeof req_id)) {
        if (ui) {
            char msg[192];
            format_remote_offline_msg(app->remote, proj->remote_worker_id, msg, sizeof msg);
            app_chrome_notify(app->chrome, ui, msg, CUI_TONE_DANGER);
        }
        return false;
    }
    proj->remote_config_dirty = false;
    snprintf(proj->remote_config_pending_req, sizeof proj->remote_config_pending_req, "%s", req_id);
    app->store.revision++;
    return true;
}

void mcode_ui_flush_dirty_remote_projects(mcode_app *app, cui_ctx *ui) {
    if (!app || !app->remote) return;
    for (int i = 0; i < app->store.project_count; ++i) {
        mcode_project *p = &app->store.projects[i];
        if (mcode_project_is_remote(p) && p->remote_config_dirty) {
            (void)mcode_ui_flush_remote_project_config(app, ui, p);
        }
    }
}

void mcode_ui_focus_composer(mcode_app *app, cui_ctx *ui) {
    if (!app) return;
    app->composer_want_focus = true;
    app->term_want_focus = false;
    app->term_search_want_focus = false;
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_promote_project(mcode_app *app, const char *project_id) {
    if (!app || !project_id || !project_id[0]) return;
    uint64_t prev_rev = app->store.revision;
    mcode_project *p = mcode_store_move_project_to_top(&app->store, project_id);
    if (p && app->store.revision != prev_rev && !mcode_project_is_remote(p)) {
        mcode_ui_mark_dirty(app);
    }
}

void mcode_ui_draw_provider_icon(mcode_app *app, cui_ctx *ui, app_agent_kind agent,
                                 float size, cui_color tint) {
    if (!ui) return;
    if (agent < 0 || agent >= APP_AGENT_COUNT) {
        cui_icon(ui, CUI_ICON_CPU, size, tint);
        return;
    }
    if (app && !app->provider_icons_loaded) {
        app->provider_icons_loaded = true;
        uint8_t rgba[MCODE_PROVIDER_ICON_SIZE * MCODE_PROVIDER_ICON_SIZE * 4];
        for (int i = 0; i < APP_AGENT_COUNT; ++i) {
            const uint8_t *alpha = k_mcode_provider_icon_alpha[i];
            for (int p = 0; p < MCODE_PROVIDER_ICON_SIZE * MCODE_PROVIDER_ICON_SIZE; ++p) {
                rgba[p * 4 + 0] = 255;
                rgba[p * 4 + 1] = 255;
                rgba[p * 4 + 2] = 255;
                rgba[p * 4 + 3] = alpha[p];
            }
            app->provider_icons[i] = cui_image_create(
                ui, MCODE_PROVIDER_ICON_SIZE, MCODE_PROVIDER_ICON_SIZE, rgba);
        }
    }
    if (app && app->provider_icons[agent]) {
        cui_image(ui, app->provider_icons[agent],
                  .width = CUI_PX(size), .height = CUI_PX(size), .tint = tint);
    } else {
        cui_icon(ui, mcode_agent_icon(agent), size, tint);
    }
}

void mcode_ui_refresh_thread_diff(mcode_thread *thread) {
    if (!thread || !thread->workdir[0] || mcode_thread_is_remote(thread)) return;
    char prev_path[512] = "";
    if (thread->selected_diff_file >= 0 && thread->selected_diff_file < thread->diff_file_count) {
        snprintf(prev_path, sizeof prev_path, "%s", thread->diff_files[thread->selected_diff_file].path);
    }

    mcode_diff_file *files = NULL;
    int count = 0, add = 0, rem = 0;
    if (!mcode_git_list_changes(thread->workdir, &files, &count, &add, &rem)) {
        return;
    }
    free(thread->diff_files);
    thread->diff_files = files;
    thread->diff_file_count = count;
    thread->total_added = add;
    thread->total_removed = rem;

    int next_sel = (count > 0) ? 0 : -1;
    if (prev_path[0]) {
        for (int i = 0; i < count; ++i) {
            if (strcmp(files[i].path, prev_path) == 0) {
                next_sel = i;
                break;
            }
        }
    }
    thread->selected_diff_file = next_sel;
}

bool mcode_ui_active_workspace(mcode_app *app, char *workdir_out, size_t workdir_cap,
                               bool *out_is_git, mcode_remote_ws_ref *out_remote,
                               mcode_project **out_proj, mcode_thread **out_thread) {
    if (workdir_out && workdir_cap) workdir_out[0] = '\0';
    if (out_is_git) *out_is_git = false;
    if (out_remote) memset(out_remote, 0, sizeof *out_remote);
    if (out_proj) *out_proj = NULL;
    if (out_thread) *out_thread = NULL;
    if (!app) return false;

    mcode_thread *t = mcode_store_selected_thread(&app->store);
    mcode_project *p = t ? mcode_store_find_project(&app->store, t->project_id) : NULL;
    if (!p && app->store.selected_project_id[0]) {
        p = mcode_store_find_project(&app->store, app->store.selected_project_id);
    }
    if (!p && app->store.project_count > 0) {
        p = &app->store.projects[0];
    }
    if (out_proj) *out_proj = p;
    if (out_thread) *out_thread = t;

    const char *root = (t && t->workdir[0]) ? t->workdir
                     : (p && p->path[0]) ? p->path
                     : NULL;
    if (!root || !root[0]) return false;

    if (workdir_out && workdir_cap) {
        mcode_normalize_path(workdir_out, workdir_cap, root);
    }
    if (out_is_git) *out_is_git = (t && t->is_worktree) || (p && p->is_git_repo);

    if ((t && mcode_thread_is_remote(t)) || (p && mcode_project_is_remote(p))) {
        if (out_remote) {
            const char *wid = (t && t->remote_worker_id[0]) ? t->remote_worker_id
                            : (p ? p->remote_worker_id : "");
            const char *rpid = p ? p->remote_project_id : "";
            const char *rtid = (t && !t->is_draft && t->remote_thread_id[0]) ? t->remote_thread_id : "";
            snprintf(out_remote->worker_id, sizeof out_remote->worker_id, "%s", wid);
            snprintf(out_remote->project_id, sizeof out_remote->project_id, "%s", rpid);
            snprintf(out_remote->thread_id, sizeof out_remote->thread_id, "%s", rtid);
        }
    }
    return true;
}

bool mcode_ui_remote_ws_is_ready(const mcode_app *app, const mcode_remote_ws_ref *ws) {
    if (!app || !app->remote || !mcode_remote_ws_is_set(ws)) return false;
    const mcode_remote_worker *w = mcode_remote_find_worker(app->remote, ws->worker_id);
    return w && w->online && w->state_synced && w->supports_workspace_rpc;
}

static void resolve_active_project_root(mcode_app *app, const char **out_root,
                                        bool *out_is_git) {
    if (out_root) *out_root = NULL;
    if (out_is_git) *out_is_git = false;
    if (!app) return;

    mcode_thread *t = mcode_store_selected_thread(&app->store);
    mcode_project *p = t ? mcode_store_find_project(&app->store, t->project_id) : NULL;
    if (!p && app->store.selected_project_id[0]) {
        p = mcode_store_find_project(&app->store, app->store.selected_project_id);
    }
    if (!p && app->store.project_count > 0) {
        for (int i = 0; i < app->store.project_count; ++i) {
            if (!mcode_project_is_remote(&app->store.projects[i])) {
                p = &app->store.projects[i];
                break;
            }
        }
    }

    if ((t && mcode_thread_is_remote(t)) || (p && mcode_project_is_remote(p))) {
        return;
    }

    const char *root = (t && t->workdir[0]) ? t->workdir
                     : (p && p->path[0]) ? p->path
                     : NULL;
    if (out_root) *out_root = root;
    if (out_is_git) *out_is_git = (t && t->is_worktree) || (p && p->is_git_repo);
}

static void free_inspector_tab(mcode_inspector_tab *tab) {
    if (!tab) return;
    free(tab->text);
    free(tab->diff_old);
    free(tab->diff_new);
    memset(tab, 0, sizeof *tab);
}

const char *mcode_ui_ws_scroll_id(const mcode_app *app, const char *base, char *buf, size_t cap) {
    if (!buf || cap == 0) return base ? base : "";
    int wid = (app && app->active_ws_id > 0) ? app->active_ws_id : 0;
    if (wid > 0) snprintf(buf, cap, "%s-%d", base ? base : "", wid);
    else snprintf(buf, cap, "%s", base ? base : "");
    return buf;
}

static bool ws_key_matches(const char *wd_a, const char *rem_w_a, const char *rem_p_a,
                           const char *wd_b, const char *rem_w_b, const char *rem_p_b) {
    return strcmp(wd_a, wd_b) == 0 &&
           strcmp(rem_w_a, rem_w_b) == 0 &&
           strcmp(rem_p_a, rem_p_b) == 0;
}

static bool workspace_has_dirty_tabs(const mcode_inspector_tab *tabs, int tab_count) {
    for (int i = 0; i < tab_count; ++i) {
        if (tabs[i].kind == MCODE_TAB_FILE && tabs[i].dirty) return true;
    }
    return false;
}

static bool has_any_dirty_inspector_tabs(const mcode_app *app) {
    if (!app) return false;
    if (workspace_has_dirty_tabs(app->tabs, app->tab_count)) return true;
    for (int w = 0; w < app->saved_workspace_count; ++w) {
        if (workspace_has_dirty_tabs(app->saved_workspaces[w].tabs,
                                     app->saved_workspaces[w].tab_count)) {
            return true;
        }
    }
    return false;
}

static void free_workspace_state(mcode_workspace_state *ws) {
    if (!ws) return;
    for (int i = 0; i < ws->tab_count; ++i) {
        free_inspector_tab(&ws->tabs[i]);
    }
    mcode_file_tree_free(&ws->file_tree);
    free(ws->project_search_hits);
    memset(ws, 0, sizeof *ws);
}

static void clear_saved_workspaces(mcode_app *app) {
    if (!app) return;
    for (int i = 0; i < app->saved_workspace_count; ++i) {
        free_workspace_state(&app->saved_workspaces[i]);
    }
    free(app->saved_workspaces);
    app->saved_workspaces = NULL;
    app->saved_workspace_count = 0;
    app->saved_workspace_cap = 0;
}

static void reset_active_project_search(mcode_app *app) {
    app->project_search_want_focus = false;
    app->project_search_show_replace = false;
    app->project_search_show_filters = false;
    app->project_search_scroll_pending = false;
    app->project_search_selected = -1;
    app->project_search_restore_focus = 0;
    app->project_search_root[0] = '\0';
    memset(&app->project_search_remote, 0, sizeof app->project_search_remote);
    app->project_search_loading = false;
    app->project_search_req[0] = '\0';
    app->project_search_query[0] = '\0';
    app->project_search_replace[0] = '\0';
    app->project_search_include[0] = '\0';
    app->project_search_exclude[0] = '\0';
    app->project_search_last_query[0] = '\0';
    app->project_search_last_case = false;
    app->project_search_last_regex = false;
    app->project_search_err[0] = '\0';
    app->project_search_status[0] = '\0';
    app->project_search_case = false;
    app->project_search_regex = false;
    app->project_search_confirm_replace = false;
    app->project_search_hit_count = 0;
}

static void discard_active_workspace_state(mcode_app *app) {
    if (!app) return;
    mcode_ui_close_inspector(app);
    mcode_file_tree_clear(&app->file_tree);
    app->sidebar_commit_msg[0] = '\0';
    app->staged_expanded = true;
    app->pending_git_selected_path[0] = '\0';
    app->pending_git_selected_staged = false;
    app->has_pending_git_selected = false;
    reset_active_project_search(app);
    app->active_ws_id = 0;
    app->active_ws_project_id[0] = '\0';
    app->active_ws_workdir[0] = '\0';
    app->active_ws_remote_worker_id[0] = '\0';
    app->active_ws_remote_project_id[0] = '\0';
    app->active_ws_thread_id[0] = '\0';
}

static void remove_saved_workspace_at(mcode_app *app, int idx) {
    if (!app || idx < 0 || idx >= app->saved_workspace_count) return;
    free_workspace_state(&app->saved_workspaces[idx]);
    if (idx + 1 < app->saved_workspace_count) {
        memmove(&app->saved_workspaces[idx], &app->saved_workspaces[idx + 1],
                (size_t)(app->saved_workspace_count - idx - 1) * sizeof app->saved_workspaces[0]);
    }
    app->saved_workspace_count--;
}

static void discard_saved_workspaces_for_project(mcode_app *app, const char *project_id) {
    if (!app || !project_id || !project_id[0]) return;
    for (int i = app->saved_workspace_count - 1; i >= 0; --i) {
        if (strcmp(app->saved_workspaces[i].project_id, project_id) == 0) {
            remove_saved_workspace_at(app, i);
        }
    }
}

static void discard_workspace_by_workdir(mcode_app *app, const char *workdir,
                                         const char *rem_worker_id, const char *rem_project_id) {
    if (!app || !workdir || !workdir[0]) return;
    char norm[MCODE_PATH_MAX];
    mcode_normalize_path(norm, sizeof norm, workdir);
    if (!norm[0]) return;
    const char *rw = rem_worker_id ? rem_worker_id : "";
    const char *rp = rem_project_id ? rem_project_id : "";
    if (app->active_ws_workdir[0] &&
        ws_key_matches(app->active_ws_workdir, app->active_ws_remote_worker_id,
                       app->active_ws_remote_project_id, norm, rw, rp)) {
        discard_active_workspace_state(app);
    }
    for (int i = app->saved_workspace_count - 1; i >= 0; --i) {
        const mcode_workspace_state *ws = &app->saved_workspaces[i];
        if (ws_key_matches(ws->workdir, ws->remote_worker_id, ws->remote_project_id,
                           norm, rw, rp)) {
            remove_saved_workspace_at(app, i);
        }
    }
}

static void stash_active_workspace(mcode_app *app) {
    if (!app || !app->active_ws_workdir[0]) return;

    int slot = -1;
    for (int i = 0; i < app->saved_workspace_count; ++i) {
        const mcode_workspace_state *cur = &app->saved_workspaces[i];
        if (ws_key_matches(cur->workdir, cur->remote_worker_id, cur->remote_project_id,
                           app->active_ws_workdir, app->active_ws_remote_worker_id,
                           app->active_ws_remote_project_id)) {
            free_workspace_state(&app->saved_workspaces[i]);
            slot = i;
            break;
        }
    }
    if (slot < 0 && app->saved_workspace_count >= MCODE_MAX_SAVED_WORKSPACES) {
        int evict = -1;
        uint64_t best_seq = UINT64_MAX;
        for (int i = 0; i < app->saved_workspace_count; ++i) {
            const mcode_workspace_state *cur = &app->saved_workspaces[i];
            if (workspace_has_dirty_tabs(cur->tabs, cur->tab_count)) continue;
            if (evict < 0 || cur->last_active_seq < best_seq) {
                evict = i;
                best_seq = cur->last_active_seq;
            }
        }
        if (evict >= 0) {
            free_workspace_state(&app->saved_workspaces[evict]);
            slot = evict;
        }
    }
    if (slot < 0) {
        if (app->saved_workspace_count >= app->saved_workspace_cap) {
            int ncap = app->saved_workspace_cap > 0 ? app->saved_workspace_cap * 2 : 8;
            mcode_workspace_state *grown = realloc(
                app->saved_workspaces, (size_t)ncap * sizeof *grown);
            if (!grown) {
                discard_active_workspace_state(app);
                return;
            }
            app->saved_workspaces = grown;
            app->saved_workspace_cap = ncap;
        }
        slot = app->saved_workspace_count++;
    }

    mcode_workspace_state *ws = &app->saved_workspaces[slot];
    memset(ws, 0, sizeof *ws);
    ws->id = app->active_ws_id > 0 ? app->active_ws_id : ++app->ws_next_id;
    snprintf(ws->project_id, sizeof ws->project_id, "%s", app->active_ws_project_id);
    snprintf(ws->workdir, sizeof ws->workdir, "%s", app->active_ws_workdir);
    snprintf(ws->remote_worker_id, sizeof ws->remote_worker_id, "%s", app->active_ws_remote_worker_id);
    snprintf(ws->remote_project_id, sizeof ws->remote_project_id, "%s", app->active_ws_remote_project_id);
    snprintf(ws->last_thread_id, sizeof ws->last_thread_id, "%s", app->active_ws_thread_id);
    ws->last_active_seq = ++app->ws_active_seq;

    if (app->tab_count > 0) {
        memcpy(ws->tabs, app->tabs, (size_t)app->tab_count * sizeof ws->tabs[0]);
        memset(app->tabs, 0, (size_t)app->tab_count * sizeof app->tabs[0]);
    }
    ws->tab_count = app->tab_count;
    ws->active_tab = app->active_tab;
    app->tab_count = 0;
    app->active_tab = -1;

    ws->file_tree = app->file_tree;
    mcode_file_tree_init(&app->file_tree);

    snprintf(ws->sidebar_commit_msg, sizeof ws->sidebar_commit_msg, "%s", app->sidebar_commit_msg);
    ws->staged_expanded = app->staged_expanded;
    if (app->git_selected_idx >= 0 && app->git_selected_idx < app->git_file_count &&
        strcmp(app->git_workdir, app->active_ws_workdir) == 0 &&
        strcmp(app->git_remote.worker_id, app->active_ws_remote_worker_id) == 0 &&
        strcmp(app->git_remote.project_id, app->active_ws_remote_project_id) == 0) {
        snprintf(ws->git_selected_path, sizeof ws->git_selected_path, "%s",
                 app->git_files[app->git_selected_idx].path);
        ws->git_selected_staged = app->git_files[app->git_selected_idx].staged;
    } else if (app->has_pending_git_selected) {
        snprintf(ws->git_selected_path, sizeof ws->git_selected_path, "%s",
                 app->pending_git_selected_path);
        ws->git_selected_staged = app->pending_git_selected_staged;
    }

    ws->project_search_show_replace = app->project_search_show_replace;
    ws->project_search_show_filters = app->project_search_show_filters;
    ws->project_search_selected = app->project_search_selected;
    snprintf(ws->project_search_root, sizeof ws->project_search_root, "%s", app->project_search_root);
    ws->project_search_remote = app->project_search_remote;
    snprintf(ws->project_search_query, sizeof ws->project_search_query, "%s", app->project_search_query);
    snprintf(ws->project_search_replace, sizeof ws->project_search_replace, "%s", app->project_search_replace);
    snprintf(ws->project_search_include, sizeof ws->project_search_include, "%s", app->project_search_include);
    snprintf(ws->project_search_exclude, sizeof ws->project_search_exclude, "%s", app->project_search_exclude);
    snprintf(ws->project_search_last_query, sizeof ws->project_search_last_query, "%s", app->project_search_last_query);
    ws->project_search_last_case = app->project_search_last_case;
    ws->project_search_last_regex = app->project_search_last_regex;
    snprintf(ws->project_search_err, sizeof ws->project_search_err, "%s", app->project_search_err);
    snprintf(ws->project_search_status, sizeof ws->project_search_status, "%s", app->project_search_status);
    ws->project_search_case = app->project_search_case;
    ws->project_search_regex = app->project_search_regex;
    if (app->project_search_hit_count > 0) {
        int n = app->project_search_hit_count;
        if (n > MCODE_MAX_SEARCH_HITS) n = MCODE_MAX_SEARCH_HITS;
        ws->project_search_hits = malloc((size_t)n * sizeof *ws->project_search_hits);
        if (ws->project_search_hits) {
            memcpy(ws->project_search_hits, app->project_search_hits,
                   (size_t)n * sizeof *ws->project_search_hits);
            ws->project_search_hit_count = n;
        }
    }

    app->sidebar_commit_msg[0] = '\0';
    app->staged_expanded = true;
    app->pending_git_selected_path[0] = '\0';
    app->pending_git_selected_staged = false;
    app->has_pending_git_selected = false;
    reset_active_project_search(app);
    app->active_ws_id = 0;
    app->active_ws_project_id[0] = '\0';
    app->active_ws_workdir[0] = '\0';
    app->active_ws_remote_worker_id[0] = '\0';
    app->active_ws_remote_project_id[0] = '\0';
    app->active_ws_thread_id[0] = '\0';
}

static bool restore_saved_workspace(mcode_app *app, const char *norm_root,
                                    const mcode_remote_ws_ref *ws_rem,
                                    const char *tid, bool force_chat,
                                    bool is_project_switch) {
    int found = -1;
    for (int i = 0; i < app->saved_workspace_count; ++i) {
        const mcode_workspace_state *cur = &app->saved_workspaces[i];
        if (ws_key_matches(cur->workdir, cur->remote_worker_id, cur->remote_project_id,
                           norm_root, ws_rem->worker_id, ws_rem->project_id)) {
            found = i;
            break;
        }
    }
    if (found < 0) return false;

    mcode_workspace_state *ws = &app->saved_workspaces[found];

    /* Preserve any active state? Caller already stashed/discarded active workspace. */
    mcode_ui_close_inspector(app);
    if (ws->tab_count > 0) {
        memcpy(app->tabs, ws->tabs, (size_t)ws->tab_count * sizeof app->tabs[0]);
    }
    app->tab_count = ws->tab_count;
    app->active_tab = ws->active_tab;
    if (app->active_tab >= app->tab_count) app->active_tab = app->tab_count - 1;

    mcode_file_tree_free(&app->file_tree);
    app->file_tree = ws->file_tree;

    snprintf(app->sidebar_commit_msg, sizeof app->sidebar_commit_msg, "%s", ws->sidebar_commit_msg);
    app->staged_expanded = ws->staged_expanded;
    if (ws->git_selected_path[0]) {
        snprintf(app->pending_git_selected_path, sizeof app->pending_git_selected_path,
                 "%s", ws->git_selected_path);
        app->pending_git_selected_staged = ws->git_selected_staged;
        app->has_pending_git_selected = true;
    } else {
        app->pending_git_selected_path[0] = '\0';
        app->pending_git_selected_staged = false;
        app->has_pending_git_selected = false;
    }

    reset_active_project_search(app);
    app->project_search_show_replace = ws->project_search_show_replace;
    app->project_search_show_filters = ws->project_search_show_filters;
    app->project_search_selected = ws->project_search_selected;
    snprintf(app->project_search_root, sizeof app->project_search_root, "%s", ws->project_search_root);
    app->project_search_remote = ws->project_search_remote;
    snprintf(app->project_search_query, sizeof app->project_search_query, "%s", ws->project_search_query);
    snprintf(app->project_search_replace, sizeof app->project_search_replace, "%s", ws->project_search_replace);
    snprintf(app->project_search_include, sizeof app->project_search_include, "%s", ws->project_search_include);
    snprintf(app->project_search_exclude, sizeof app->project_search_exclude, "%s", ws->project_search_exclude);
    snprintf(app->project_search_last_query, sizeof app->project_search_last_query, "%s", ws->project_search_last_query);
    app->project_search_last_case = ws->project_search_last_case;
    app->project_search_last_regex = ws->project_search_last_regex;
    snprintf(app->project_search_err, sizeof app->project_search_err, "%s", ws->project_search_err);
    snprintf(app->project_search_status, sizeof app->project_search_status, "%s", ws->project_search_status);
    app->project_search_case = ws->project_search_case;
    app->project_search_regex = ws->project_search_regex;
    if (ws->project_search_hits && ws->project_search_hit_count > 0) {
        int n = ws->project_search_hit_count;
        if (n > MCODE_MAX_SEARCH_HITS) n = MCODE_MAX_SEARCH_HITS;
        memcpy(app->project_search_hits, ws->project_search_hits,
               (size_t)n * sizeof app->project_search_hits[0]);
        app->project_search_hit_count = n;
    }
    free(ws->project_search_hits);

    app->active_ws_id = ws->id > 0 ? ws->id : ++app->ws_next_id;
    char saved_last_tid[MCODE_ID_MAX];
    snprintf(saved_last_tid, sizeof saved_last_tid, "%s", ws->last_thread_id);

    if (found + 1 < app->saved_workspace_count) {
        memmove(&app->saved_workspaces[found], &app->saved_workspaces[found + 1],
                (size_t)(app->saved_workspace_count - found - 1) * sizeof app->saved_workspaces[0]);
    }
    app->saved_workspace_count--;

    if (mcode_remote_ws_is_set(ws_rem)) {
        for (int i = 0; i < app->tab_count; ++i) {
            mcode_inspector_tab *tab = &app->tabs[i];
            if (!tab->remote_loading && !tab->remote_saving &&
                strcmp(tab->remote.worker_id, ws_rem->worker_id) == 0 &&
                strcmp(tab->remote.project_id, ws_rem->project_id) == 0 &&
                strcmp(tab->workdir, norm_root) == 0) {
                snprintf(tab->remote.thread_id, sizeof tab->remote.thread_id,
                         "%s", ws_rem->thread_id);
            }
        }
        if (strcmp(app->project_search_remote.worker_id, ws_rem->worker_id) == 0 &&
            strcmp(app->project_search_remote.project_id, ws_rem->project_id) == 0 &&
            strcmp(app->project_search_root, norm_root) == 0) {
            snprintf(app->project_search_remote.thread_id,
                     sizeof app->project_search_remote.thread_id,
                     "%s", ws_rem->thread_id);
        }
    }

    if (force_chat) {
        app->active_tab = -1;
    } else if (!is_project_switch) {
        bool same_thread = (tid && tid[0] && saved_last_tid[0] &&
                            strcmp(saved_last_tid, tid) == 0);
        if (!same_thread) app->active_tab = -1;
    }
    return true;
}

static bool sync_active_workspace(mcode_app *app, bool want_chat_on_same_ws,
                                  bool force_chat, bool is_project_switch) {
    if (!app) return false;
    char norm_root[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref ws_rem;
    memset(&ws_rem, 0, sizeof ws_rem);
    mcode_project *proj = NULL;
    mcode_thread *thread = NULL;
    bool has_ws = mcode_ui_active_workspace(app, norm_root, sizeof norm_root, NULL,
                                            &ws_rem, &proj, &thread);
    const char *pid = proj ? proj->id : (thread ? thread->project_id : "");
    const char *tid = thread ? thread->id : "";
    if (thread && thread->project_id[0] &&
        strcmp(app->store.selected_project_id, thread->project_id) != 0) {
        snprintf(app->store.selected_project_id, sizeof app->store.selected_project_id,
                 "%s", thread->project_id);
    }

    if (!has_ws || !norm_root[0]) {
        if (app->active_ws_workdir[0]) {
            app->file_ctx_open = false;
            app->file_drag = (mcode_file_drag){0};
            stash_active_workspace(app);
        }
        return false;
    }

    if (!app->active_ws_workdir[0]) {
        bool restored = restore_saved_workspace(app, norm_root, &ws_rem, tid,
                                                force_chat, is_project_switch);
        if (!restored && app->active_ws_id <= 0) {
            app->active_ws_id = ++app->ws_next_id;
        }
        if (!restored && force_chat) app->active_tab = -1;
        snprintf(app->active_ws_project_id, sizeof app->active_ws_project_id, "%s", pid);
        snprintf(app->active_ws_workdir, sizeof app->active_ws_workdir, "%s", norm_root);
        snprintf(app->active_ws_remote_worker_id, sizeof app->active_ws_remote_worker_id,
                 "%s", ws_rem.worker_id);
        snprintf(app->active_ws_remote_project_id, sizeof app->active_ws_remote_project_id,
                 "%s", ws_rem.project_id);
        snprintf(app->active_ws_thread_id, sizeof app->active_ws_thread_id, "%s", tid);
        return restored;
    }

    if (ws_key_matches(app->active_ws_workdir, app->active_ws_remote_worker_id,
                       app->active_ws_remote_project_id,
                       norm_root, ws_rem.worker_id, ws_rem.project_id)) {
        if (pid[0]) snprintf(app->active_ws_project_id, sizeof app->active_ws_project_id, "%s", pid);
        snprintf(app->active_ws_thread_id, sizeof app->active_ws_thread_id, "%s", tid);
        if (app->active_ws_id <= 0) app->active_ws_id = ++app->ws_next_id;
        if (want_chat_on_same_ws || force_chat) app->active_tab = -1;
        return false;
    }

    app->file_ctx_open = false;
    app->file_drag = (mcode_file_drag){0};
    stash_active_workspace(app);

    if (!restore_saved_workspace(app, norm_root, &ws_rem, tid, force_chat, is_project_switch)) {
        app->active_ws_id = ++app->ws_next_id;
        app->tab_count = 0;
        app->active_tab = -1;
        app->staged_expanded = true;
    }

    snprintf(app->active_ws_project_id, sizeof app->active_ws_project_id, "%s", pid);
    snprintf(app->active_ws_workdir, sizeof app->active_ws_workdir, "%s", norm_root);
    snprintf(app->active_ws_remote_worker_id, sizeof app->active_ws_remote_worker_id,
             "%s", ws_rem.worker_id);
    snprintf(app->active_ws_remote_project_id, sizeof app->active_ws_remote_project_id,
             "%s", ws_rem.project_id);
    snprintf(app->active_ws_thread_id, sizeof app->active_ws_thread_id, "%s", tid);
    app->git_selected_idx = -1;
    return true;
}

static void keep_tabs_cui_state_alive(cui_ctx *ui, const mcode_inspector_tab *tabs, int tab_count) {
    for (int i = 0; i < tab_count; ++i) {
        const mcode_inspector_tab *tab = &tabs[i];
        int tid = tab->id ? tab->id : 1;
        if ((tab->kind == MCODE_TAB_FILE && !tab->is_binary) || tab->kind == MCODE_TAB_COMMIT) {
            const char *ed_name = (tab->kind == MCODE_TAB_COMMIT)
                ? "mcode-commit-diff" : "mcode-file-editor";
            cui_push_id_int(ui, tid);
            cui_push_id_int(ui, tab->reload_gen);
            cui_id ed_id = cui_make_id(ui, ed_name);
            cui_pop_id(ui);
            cui_pop_id(ui);
            /* Keep pinned CUI cui_editor state (scroll, cursor, undo, find bar) past 300-frame GC. */
            (void)cui_state(ui, ed_id ^ 0xED17C0DEu, 0);
            (void)cui_state(ui, ed_id ^ 0xED15C011u, 0);
            cui_id lid = ed_id ^ 0xED1B0D1u;
            if (cui_get_rect(ui, lid).w > 0.0f) (void)cui_state(ui, lid, 0);
        } else if (tab->kind == MCODE_TAB_DIFF && !mcode_image_has_supported_ext(tab->rel_path)) {
            cui_push_id_int(ui, tid);
            cui_id df_id = cui_make_id(ui, "mcode-diff-view");
            cui_pop_id(ui);
            /* Keep pinned CUI cui_diff state (scroll, folds, Myers cache) past 300-frame GC. */
            (void)cui_state(ui, df_id ^ 0xD1FF0u, 0);
            (void)cui_state(ui, df_id ^ 0xD1FF5Cu, 0);
            if (cui_get_rect(ui, df_id).w > 0.0f) (void)cui_state(ui, df_id, 0);
        }
    }
}

static void keep_ws_scrolls_alive(cui_ctx *ui, int ws_id) {
    if (ws_id <= 0) return;
    static const char *const names[] = {
        "exp-files-scroll",
        "sc-changes-scroll",
        "ws-tab-strip",
        "ps-hits",
    };
    char buf[64];
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
        snprintf(buf, sizeof buf, "%s-%d", names[i], ws_id);
        (void)cui_state(ui, cui_make_id(ui, buf), 0);
    }
}

void mcode_ui_keep_workspace_states_alive(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui) return;
    keep_ws_scrolls_alive(ui, app->active_ws_id);
    keep_tabs_cui_state_alive(ui, app->tabs, app->tab_count);
    for (int w = 0; w < app->saved_workspace_count; ++w) {
        const mcode_workspace_state *ws = &app->saved_workspaces[w];
        keep_ws_scrolls_alive(ui, ws->id);
        keep_tabs_cui_state_alive(ui, ws->tabs, ws->tab_count);
    }
}

static void close_tab_in_array(mcode_inspector_tab *tabs, int *tab_count,
                               int *active_tab, int tab_idx) {
    if (!tabs || !tab_count || tab_idx < 0 || tab_idx >= *tab_count) return;
    free_inspector_tab(&tabs[tab_idx]);
    if (tab_idx + 1 < *tab_count) {
        memmove(&tabs[tab_idx], &tabs[tab_idx + 1],
                (size_t)(*tab_count - tab_idx - 1) * sizeof tabs[0]);
    }
    (*tab_count)--;
    if (active_tab) {
        if (*tab_count == 0) {
            *active_tab = -1;
        } else if (*active_tab == tab_idx) {
            *active_tab = tab_idx < *tab_count ? tab_idx : *tab_count - 1;
        } else if (*active_tab > tab_idx) {
            (*active_tab)--;
        }
    }
}

static mcode_inspector_tab *find_remote_tab_any_ws(
    mcode_app *app, mcode_tab_kind kind, const mcode_remote_ws_ref *ws_ref,
    const char *req_id, bool match_save_req, const char *rel_or_hash,
    bool check_staged, bool staged,
    mcode_workspace_state **out_ws, int *out_idx) {
    if (out_ws) *out_ws = NULL;
    if (out_idx) *out_idx = -1;
    if (!app || !ws_ref) return NULL;
    for (int pass = -1; pass < app->saved_workspace_count; ++pass) {
        mcode_inspector_tab *tabs = (pass < 0) ? app->tabs : app->saved_workspaces[pass].tabs;
        int count = (pass < 0) ? app->tab_count : app->saved_workspaces[pass].tab_count;
        for (int i = 0; i < count; ++i) {
            mcode_inspector_tab *t = &tabs[i];
            if (t->kind != kind || !mcode_remote_ws_eq(&t->remote, ws_ref)) continue;
            const char *tab_req = match_save_req ? t->remote_save_req_id : t->remote_req_id;
            bool hit = (req_id && req_id[0] && strcmp(tab_req, req_id) == 0);
            if (!hit && rel_or_hash && rel_or_hash[0]) {
                if (kind == MCODE_TAB_COMMIT) {
                    hit = (strcmp(t->commit_hash, rel_or_hash) == 0);
                } else {
                    hit = (strcmp(t->rel_path, rel_or_hash) == 0 &&
                           (!check_staged || t->staged == staged));
                }
            }
            if (hit) {
                if (out_ws) *out_ws = (pass < 0) ? NULL : &app->saved_workspaces[pass];
                if (out_idx) *out_idx = i;
                return t;
            }
        }
    }
    return NULL;
}

static void populate_diff_tab(mcode_inspector_tab *tab, const char *workdir,
                              const mcode_diff_file *f) {
    if (!tab || !workdir || !f) return;
    char *old_t = NULL;
    char *new_t = NULL;
    if (mcode_git_load_file_diff(workdir, f, &old_t, &new_t)) {
        free(tab->diff_old);
        free(tab->diff_new);
        tab->diff_old = old_t;
        tab->diff_new = new_t;
    } else {
        free(old_t);
        free(new_t);
    }
    snprintf(tab->workdir, sizeof tab->workdir, "%s", workdir);
    snprintf(tab->rel_path, sizeof tab->rel_path, "%s", f->path);
    const char *base = strrchr(f->path, '/');
    snprintf(tab->title, sizeof tab->title, "%s", base ? base + 1 : f->path);
    tab->staged = f->staged;
    snprintf(tab->diff_status, sizeof tab->diff_status, "%s", f->status);
    tab->diff_untracked = f->untracked;
    tab->diff_conflicted = f->conflicted;
    tab->diff_added = f->added;
    tab->diff_removed = f->removed;
    tab->img_loaded_key[0] = '\0'; /* Force re-extract if image changed */
    tab->img_diff_gen++;
}

void mcode_ui_load_workspace_diff(mcode_app *app) {
    if (!app) return;
    if (!app->git_workdir[0]) {
        app->git_selected_idx = -1;
        return;
    }
    if (app->git_file_count <= 0) {
        app->git_selected_idx = -1;
    } else if (app->git_selected_idx < 0 || app->git_selected_idx >= app->git_file_count) {
        app->git_selected_idx = 0;
    }
    /* Refresh or close any open diff tabs that belong to this workdir */
    bool is_rem = mcode_remote_ws_is_set(&app->git_remote);
    for (int t = app->tab_count - 1; t >= 0; --t) {
        mcode_inspector_tab *tab = &app->tabs[t];
        if (tab->kind != MCODE_TAB_DIFF) continue;
        if (strcmp(tab->workdir, app->git_workdir) != 0) continue;
        if (is_rem != mcode_remote_ws_is_set(&tab->remote)) continue;
        if (is_rem && !mcode_remote_ws_eq(&tab->remote, &app->git_remote)) continue;
        int match = -1;
        for (int i = 0; i < app->git_file_count; ++i) {
            if (strcmp(app->git_files[i].path, tab->rel_path) == 0 &&
                app->git_files[i].staged == tab->staged) {
                match = i;
                break;
            }
        }
        if (match >= 0) {
            if (is_rem) {
                const mcode_diff_file *f = &app->git_files[match];
                snprintf(tab->diff_status, sizeof tab->diff_status, "%s", f->status);
                tab->diff_untracked = f->untracked;
                tab->diff_conflicted = f->conflicted;
                tab->diff_added = f->added;
                tab->diff_removed = f->removed;
                if (mcode_image_has_supported_ext(tab->rel_path)) {
                    tab->remote_loading = false;
                    tab->img_diff_gen++;
                } else if (mcode_ui_remote_ws_is_ready(app, &tab->remote)) {
                    (void)mcode_remote_git_diff(app->remote, &tab->remote, f,
                                                tab->remote_req_id, sizeof tab->remote_req_id);
                }
            } else {
                populate_diff_tab(tab, app->git_workdir, &app->git_files[match]);
            }
        } else {
            mcode_ui_close_inspector_tab(app, t);
        }
    }
}

void mcode_ui_toggle_file_tree_node(mcode_app *app, int node_idx) {
    if (!app || node_idx < 0 || node_idx >= app->file_tree.count) return;
    bool expanded = mcode_file_tree_toggle(&app->file_tree, node_idx);
    if (expanded && app->file_tree.is_remote && node_idx < app->file_tree.count &&
        !app->file_tree.nodes[node_idx].children_loaded &&
        mcode_ui_remote_ws_is_ready(app, &app->git_remote)) {
        (void)mcode_remote_fs_list_dir(app->remote, &app->git_remote,
                                       app->file_tree.nodes[node_idx].rel_path, NULL, 0);
    }
}

void mcode_ui_refresh_workspace_git(mcode_app *app) {
    if (!app) return;
    app->android_project_checked_path[0] = '\0';
    app->android_release_aab_path[0] = '\0';
    app->ios_project_checked_path[0] = '\0';
    (void)sync_active_workspace(app, false, false, false);
    char norm_root[MCODE_PATH_MAX] = "";
    bool is_git = false;
    mcode_remote_ws_ref ws_rem;
    memset(&ws_rem, 0, sizeof ws_rem);
    bool has_ws = mcode_ui_active_workspace(app, norm_root, sizeof norm_root, &is_git, &ws_rem, NULL, NULL);

    if (!has_ws || !norm_root[0]) {
        if (app->remote_commit_active && app->remote_commit_waiting_status) {
            mcode_ui_clear_remote_commit(app);
        }
        app->git_workdir[0] = '\0';
        memset(&app->git_remote, 0, sizeof app->git_remote);
        app->git_remote_loading = false;
        app->git_remote_loaded = false;
        app->git_remote_status_req[0] = '\0';
        memset(&app->git_sync, 0, sizeof app->git_sync);
        if ((app->commit_gen_run || app->commit_gen_remote_pending) &&
            app->commit_gen_target == MCODE_COMMIT_GEN_SIDEBAR) {
            mcode_ui_cancel_commit_msg_gen(app);
        }
        free(app->git_files);
        app->git_files = NULL;
        app->git_file_count = 0;
        app->git_total_added = 0;
        app->git_total_removed = 0;
        app->git_selected_idx = -1;
        mcode_ui_load_workspace_diff(app);
        mcode_file_tree_clear(&app->file_tree);
        return;
    }

    if (mcode_remote_ws_is_set(&ws_rem)) {
        bool same_ws = mcode_remote_ws_eq(&app->git_remote, &ws_rem) &&
                       strcmp(app->git_workdir, norm_root) == 0;
        bool tree_matches = app->file_tree.is_remote &&
                            strcmp(app->file_tree.root_path, norm_root) == 0 &&
                            strcmp(app->file_tree.remote_worker_id, ws_rem.worker_id) == 0;
        if (!same_ws) {
            if (app->remote_commit_active && app->remote_commit_waiting_status) {
                mcode_ui_clear_remote_commit(app);
            }
            if ((app->commit_gen_run || app->commit_gen_remote_pending) &&
                app->commit_gen_target == MCODE_COMMIT_GEN_SIDEBAR) {
                mcode_ui_cancel_commit_msg_gen(app);
            }
            snprintf(app->git_workdir, sizeof app->git_workdir, "%s", norm_root);
            app->git_remote = ws_rem;
            app->git_remote_loaded = false;
            app->git_remote_loading = false;
            app->git_remote_status_req[0] = '\0';
            memset(&app->git_sync, 0, sizeof app->git_sync);
            free(app->git_files);
            app->git_files = NULL;
            app->git_file_count = 0;
            app->git_total_added = 0;
            app->git_total_removed = 0;
            app->git_selected_idx = -1;
            if (!tree_matches) {
                mcode_file_tree_clear(&app->file_tree);
                snprintf(app->file_tree.root_path, sizeof app->file_tree.root_path, "%s", norm_root);
                snprintf(app->file_tree.remote_worker_id, sizeof app->file_tree.remote_worker_id,
                         "%s", ws_rem.worker_id);
                app->file_tree.is_remote = true;
            }
            mcode_ui_invalidate_project_file_cache(app);
        }

        if (!mcode_ui_remote_ws_is_ready(app, &ws_rem)) {
            if (app->remote_commit_active && app->remote_commit_waiting_status) {
                mcode_ui_clear_remote_commit(app);
            }
            app->git_remote_loading = false;
            app->git_remote_loaded = false;
            app->git_remote_status_req[0] = '\0';
            return;
        }

        const char *exp_dirs[64];
        int exp_count = 0;
        if ((same_ws || tree_matches) && app->file_tree.is_remote) {
            for (int i = 0; i < app->file_tree.count && exp_count < 64; ++i) {
                if (app->file_tree.nodes[i].is_dir && app->file_tree.nodes[i].expanded &&
                    app->file_tree.nodes[i].rel_path[0]) {
                    exp_dirs[exp_count++] = app->file_tree.nodes[i].rel_path;
                }
            }
        }
        if (mcode_remote_ws_status(app->remote, &ws_rem, exp_dirs, exp_count,
                                   app->git_remote_status_req, sizeof app->git_remote_status_req)) {
            app->git_remote_loading = true;
            double now = mcode_now_mono();
            app->last_fs_refresh_at = now;
            app->last_remote_ws_poll_at = now;
        } else {
            if (app->remote_commit_active && app->remote_commit_waiting_status) {
                mcode_ui_clear_remote_commit(app);
            }
            app->git_remote_loading = false;
        }
        return;
    }

    if (app->remote_commit_active && app->remote_commit_waiting_status) {
        mcode_ui_clear_remote_commit(app);
    }

    char prev_path[512] = "";
    bool prev_staged = false;
    if (app->has_pending_git_selected) {
        snprintf(prev_path, sizeof prev_path, "%s", app->pending_git_selected_path);
        prev_staged = app->pending_git_selected_staged;
        app->pending_git_selected_path[0] = '\0';
        app->pending_git_selected_staged = false;
        app->has_pending_git_selected = false;
    } else if (!mcode_remote_ws_is_set(&app->git_remote) &&
               strcmp(app->git_workdir, norm_root) == 0 &&
               app->git_selected_idx >= 0 && app->git_selected_idx < app->git_file_count) {
        snprintf(prev_path, sizeof prev_path, "%s", app->git_files[app->git_selected_idx].path);
        prev_staged = app->git_files[app->git_selected_idx].staged;
    }

    memset(&app->git_remote, 0, sizeof app->git_remote);
    app->git_remote_loading = false;
    app->git_remote_loaded = false;
    app->git_remote_status_req[0] = '\0';

    if ((app->commit_gen_run || app->commit_gen_remote_pending) &&
        app->commit_gen_target == MCODE_COMMIT_GEN_SIDEBAR &&
        strcmp(app->commit_gen_workdir, norm_root) != 0) {
        mcode_ui_cancel_commit_msg_gen(app);
    }

    snprintf(app->git_workdir, sizeof app->git_workdir, "%s", norm_root);

    mcode_diff_file *files = NULL;
    int count = 0, add = 0, rem = 0;
    if (!mcode_git_list_changes(norm_root, &files, &count, &add, &rem)) {
        free(files);
        files = NULL;
        count = 0;
        add = 0;
        rem = 0;
    }

    if (!mcode_git_get_sync_status(norm_root, &app->git_sync)) {
        memset(&app->git_sync, 0, sizeof app->git_sync);
    }

    free(app->git_files);
    app->git_files = files;
    app->git_file_count = count;
    app->git_total_added = add;
    app->git_total_removed = rem;

    int next_sel = (count > 0) ? 0 : -1;
    if (prev_path[0]) {
        for (int i = 0; i < count; ++i) {
            if (strcmp(files[i].path, prev_path) == 0 && files[i].staged == prev_staged) {
                next_sel = i;
                break;
            }
        }
    }
    app->git_selected_idx = next_sel;
    mcode_ui_load_workspace_diff(app);
    mcode_ui_invalidate_project_file_cache(app);

    /* Keep selected thread's diff snapshot & live branch mirrored for topbar & commit dialog */
    mcode_thread *t = mcode_store_selected_thread(&app->store);
    if (t && strcmp(t->workdir, norm_root) == 0) {
        free(t->diff_files);
        t->diff_files = NULL;
        if (count > 0) {
            t->diff_files = malloc((size_t)count * sizeof *t->diff_files);
            if (t->diff_files) {
                memcpy(t->diff_files, files, (size_t)count * sizeof *t->diff_files);
            }
        }
        t->diff_file_count = t->diff_files ? count : 0;
        t->total_added = add;
        t->total_removed = rem;
        t->selected_diff_file = (t->diff_file_count > 0) ? next_sel : -1;
        if (app->git_sync.valid && app->git_sync.branch[0] &&
            strcmp(t->branch, app->git_sync.branch) != 0) {
            snprintf(t->branch, sizeof t->branch, "%s", app->git_sync.branch);
        }
    }
    if (app->git_sync.valid && app->git_sync.branch[0]) {
        mcode_project *p = mcode_store_find_project_by_path(&app->store, norm_root);
        if (p && strcmp(p->default_branch, app->git_sync.branch) != 0) {
            snprintf(p->default_branch, sizeof p->default_branch, "%s", app->git_sync.branch);
        }
    }

    mcode_file_tree_refresh(&app->file_tree, norm_root, is_git, app->git_files, app->git_file_count);
    mcode_ui_sync_open_file_tabs(app, NULL);
    app->last_fs_refresh_at = mcode_now_mono();
}

static void on_workspace_fs_change(void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_mutex_lock(&app->fs_watch_mu);
    app->fs_watch_dirty_seq++;
    app->fs_watch_last_event_mono = mcode_now_mono();
    void *win = app->fs_watch_native_win;
    const char *be = app->fs_watch_backend;
    mcode_mutex_unlock(&app->fs_watch_mu);
    if (be) {
        (void)app_window_wake_event_loop(win, be);
    }
}

static void sync_workspace_fs_watch(mcode_app *app) {
    if (!app) return;
    if (app->chrome && app->chrome->env_screenshot_mode) {
        if (app->fs_watch) {
            app_fs_watch_stop(app->fs_watch);
            app->fs_watch = NULL;
            app->fs_watch_root[0] = '\0';
        }
        return;
    }

    void *win = app->chrome ? app->chrome->native_window : NULL;
    const char *be = app->chrome ? app->chrome->window_backend : NULL;
    mcode_mutex_lock(&app->fs_watch_mu);
    app->fs_watch_native_win = win;
    app->fs_watch_backend = be;
    mcode_mutex_unlock(&app->fs_watch_mu);
    app->fs_watch_can_wake = (be != NULL && (strcmp(be, "cocoa") == 0 || strcmp(be, "win32") == 0));

    const char *root = NULL;
    bool is_git = false;
    resolve_active_project_root(app, &root, &is_git);
    char norm_root[MCODE_PATH_MAX] = "";
    if (root && root[0]) mcode_normalize_path(norm_root, sizeof norm_root, root);

    if (strcmp(norm_root, app->fs_watch_root) == 0 &&
        ((norm_root[0] != '\0') == (app->fs_watch != NULL))) {
        return;
    }

    if (app->fs_watch) {
        app_fs_watch_stop(app->fs_watch);
        app->fs_watch = NULL;
    }
    app->fs_watch_root[0] = '\0';
    mcode_mutex_lock(&app->fs_watch_mu);
    app->fs_watch_handled_seq = app->fs_watch_dirty_seq;
    mcode_mutex_unlock(&app->fs_watch_mu);

    if (norm_root[0]) {
        app->fs_watch = app_fs_watch_start(norm_root, on_workspace_fs_change, app);
        if (app->fs_watch) {
            snprintf(app->fs_watch_root, sizeof app->fs_watch_root, "%s", norm_root);
        }
    }
}

void mcode_ui_clear_remote_commit(mcode_app *app) {
    if (!app) return;
    app->remote_commit_active = false;
    app->remote_commit_from_dialog = false;
    app->remote_commit_dialog_push = false;
    app->remote_commit_waiting_status = false;
    app->remote_commit_req[0] = '\0';
    memset(&app->remote_commit_ws, 0, sizeof app->remote_commit_ws);
}

bool mcode_ui_is_remote_commit_running(const mcode_app *app, const char *workdir) {
    if (!app || !app->remote_commit_active) return false;
    if (!workdir || !workdir[0]) return true;
    return mcode_remote_ws_eq(&app->remote_commit_ws, &app->git_remote) &&
           strcmp(app->git_workdir, workdir) == 0;
}

bool mcode_ui_is_git_op_running(const mcode_app *app, const char *workdir) {
    if (!app) return false;
    if (mcode_ui_is_remote_commit_running(app, workdir)) return true;
    if (app->remote_git_op_active) {
        if (!workdir || !workdir[0]) return true;
        if (mcode_remote_ws_eq(&app->remote_git_op_ws, &app->git_remote) &&
            strcmp(app->git_workdir, workdir) == 0) {
            return true;
        }
    }
    if (!app->git_op) return false;
    if (!workdir || !workdir[0]) return true;
    return !mcode_remote_ws_is_set(&app->git_remote) &&
           strcmp(mcode_git_op_workdir(app->git_op), workdir) == 0;
}

mcode_git_op_kind mcode_ui_active_git_op_kind(const mcode_app *app, const char *workdir) {
    if (!app) return MCODE_GIT_OP_NONE;
    if (app->remote_git_op_active &&
        (!workdir || !workdir[0] ||
         (mcode_remote_ws_eq(&app->remote_git_op_ws, &app->git_remote) &&
          strcmp(app->git_workdir, workdir) == 0))) {
        return app->remote_git_op_kind;
    }
    if (app->git_op &&
        (!workdir || !workdir[0] ||
         (!mcode_remote_ws_is_set(&app->git_remote) &&
          strcmp(mcode_git_op_workdir(app->git_op), workdir) == 0))) {
        return mcode_git_op_kind_of(app->git_op);
    }
    return MCODE_GIT_OP_NONE;
}

bool mcode_ui_start_git_op(mcode_app *app, cui_ctx *ui, mcode_git_op_kind kind,
                           const char *workdir, bool commit_followup) {
    if (!app || kind == MCODE_GIT_OP_NONE || !workdir || !workdir[0]) return false;
    if (mcode_remote_ws_is_set(&app->git_remote) && strcmp(app->git_workdir, workdir) == 0) {
        if (app->remote_git_op_active || app->remote_commit_active) {
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  "A Git operation is already in progress.", CUI_TONE_INFO);
            }
            return false;
        }
        if (!mcode_ui_remote_ws_is_ready(app, &app->git_remote) ||
            !mcode_remote_git_op(app->remote, &app->git_remote, kind,
                                 app->remote_git_op_req, sizeof app->remote_git_op_req)) {
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  "Could not start remote Git operation.", CUI_TONE_DANGER);
            }
            return false;
        }
        app->remote_git_op_active = true;
        app->remote_git_op_kind = kind;
        app->remote_git_op_ws = app->git_remote;
        app->remote_git_op_was_commit_followup = commit_followup;
        app->remote_git_op_from_refresh = false;
        if (ui) cui_request_redraw(ui);
        return true;
    }

    if (app->git_op) {
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "A Git operation is already in progress.", CUI_TONE_INFO);
        }
        return false;
    }

    mcode_git_sync_status local_st;
    const mcode_git_sync_status *st = NULL;
    if (app->git_sync.valid && strcmp(app->git_workdir, workdir) == 0) {
        st = &app->git_sync;
    } else if (mcode_git_get_sync_status(workdir, &local_st)) {
        st = &local_st;
    }

    const char *remote = (st && st->remote[0]) ? st->remote : "origin";
    bool has_upstream = (st && st->has_upstream);

    mcode_git_op *op = mcode_git_op_start(kind, workdir, remote, has_upstream);
    if (!op) {
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "Could not start Git operation.", CUI_TONE_DANGER);
        }
        return false;
    }

    app->git_op = op;
    app->git_op_was_commit_followup = commit_followup;
    app->git_op_from_refresh = false;
    app->git_op_commit_from_dialog = false;
    app->git_op_commit_followup = MCODE_POST_COMMIT_NONE;
    app->git_op_commit_project_id[0] = '\0';
    if (ui) cui_request_redraw(ui);
    return true;
}

bool mcode_ui_start_local_commit(mcode_app *app, cui_ctx *ui, const char *workdir,
                                 const char *project_id, const char *message,
                                 bool staged_only, bool from_dialog,
                                 mcode_post_commit_action post_action) {
    if (!app || !workdir || !workdir[0] || !message || !message[0]) return false;
    if (app->git_op) {
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "A Git operation is already in progress.", CUI_TONE_INFO);
        }
        return false;
    }

    char norm_wd[MCODE_PATH_MAX] = "";
    mcode_normalize_path(norm_wd, sizeof norm_wd, workdir);
    const char *use_wd = norm_wd[0] ? norm_wd : workdir;

    mcode_git_op *op = mcode_git_op_start_commit(use_wd, message, staged_only);
    if (!op) {
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "Could not start Git commit.", CUI_TONE_DANGER);
        }
        return false;
    }

    app->git_op = op;
    app->git_op_was_commit_followup = false;
    app->git_op_from_refresh = false;
    app->git_op_commit_from_dialog = from_dialog;
    app->git_op_commit_followup = post_action;
    if (project_id && project_id[0]) {
        snprintf(app->git_op_commit_project_id, sizeof app->git_op_commit_project_id, "%s", project_id);
    } else {
        app->git_op_commit_project_id[0] = '\0';
        mcode_project *p = mcode_store_find_project_by_path(&app->store, use_wd);
        if (p) {
            snprintf(app->git_op_commit_project_id, sizeof app->git_op_commit_project_id, "%s", p->id);
        } else {
            mcode_thread *t = mcode_store_selected_thread(&app->store);
            if (t && t->project_id[0]) {
                snprintf(app->git_op_commit_project_id, sizeof app->git_op_commit_project_id, "%s", t->project_id);
            } else if (app->store.selected_project_id[0]) {
                snprintf(app->git_op_commit_project_id, sizeof app->git_op_commit_project_id,
                         "%s", app->store.selected_project_id);
            }
        }
    }
    if (ui) cui_request_redraw(ui);
    return true;
}

void mcode_ui_open_discard_all_dialog(mcode_app *app, const char *workdir) {
    if (!app || !workdir || !workdir[0]) return;
    int tracked = 0;
    int untracked = 0;
    int staged = 0;
    for (int i = 0; i < app->git_file_count; ++i) {
        const mcode_diff_file *f = &app->git_files[i];
        if (f->staged) {
            ++staged;
        } else if (f->untracked) {
            ++untracked;
        } else {
            ++tracked;
        }
    }
    if (tracked + untracked == 0) return;
    app->discard_dialog_kind = MCODE_DISCARD_ALL;
    snprintf(app->discard_dialog_workdir, sizeof app->discard_dialog_workdir, "%s", workdir);
    if (mcode_remote_ws_is_set(&app->git_remote) && strcmp(app->git_workdir, workdir) == 0) {
        app->discard_dialog_remote = app->git_remote;
    } else {
        memset(&app->discard_dialog_remote, 0, sizeof app->discard_dialog_remote);
    }
    app->discard_dialog_target[0] = '\0';
    app->discard_dialog_untracked = false;
    app->discard_dialog_tracked_count = tracked;
    app->discard_dialog_untracked_count = untracked;
    app->discard_dialog_staged_count = staged;
    app->discard_dialog_open = true;
}

void mcode_ui_open_discard_file_dialog(mcode_app *app, const char *workdir,
                                       const char *rel_path, bool untracked) {
    if (!app || !workdir || !workdir[0] || !rel_path || !rel_path[0]) return;
    app->discard_dialog_kind = MCODE_DISCARD_FILE;
    snprintf(app->discard_dialog_workdir, sizeof app->discard_dialog_workdir, "%s", workdir);
    if (mcode_remote_ws_is_set(&app->git_remote) && strcmp(app->git_workdir, workdir) == 0) {
        app->discard_dialog_remote = app->git_remote;
    } else {
        memset(&app->discard_dialog_remote, 0, sizeof app->discard_dialog_remote);
    }
    snprintf(app->discard_dialog_target, sizeof app->discard_dialog_target, "%s", rel_path);
    app->discard_dialog_untracked = untracked;
    app->discard_dialog_tracked_count = untracked ? 0 : 1;
    app->discard_dialog_untracked_count = untracked ? 1 : 0;
    app->discard_dialog_staged_count = 0;
    app->discard_dialog_open = true;
}

void mcode_ui_open_drop_stash_dialog(mcode_app *app, const char *workdir, const char *stash_ref) {
    if (!app || !workdir || !workdir[0] || !stash_ref || !stash_ref[0]) return;
    app->discard_dialog_kind = MCODE_DISCARD_STASH;
    snprintf(app->discard_dialog_workdir, sizeof app->discard_dialog_workdir, "%s", workdir);
    if (mcode_remote_ws_is_set(&app->git_tools_remote) &&
        strcmp(app->git_tools_workdir, workdir) == 0) {
        app->discard_dialog_remote = app->git_tools_remote;
    } else {
        memset(&app->discard_dialog_remote, 0, sizeof app->discard_dialog_remote);
    }
    snprintf(app->discard_dialog_target, sizeof app->discard_dialog_target, "%s", stash_ref);
    app->discard_dialog_untracked = false;
    app->discard_dialog_tracked_count = 0;
    app->discard_dialog_untracked_count = 0;
    app->discard_dialog_staged_count = 0;
    app->discard_dialog_open = true;
}

void mcode_ui_perform_discard(mcode_app *app, cui_ctx *ui) {
    if (!app || !app->discard_dialog_workdir[0]) {
        if (app) app->discard_dialog_open = false;
        return;
    }

    mcode_discard_kind kind = app->discard_dialog_kind;
    char workdir[MCODE_PATH_MAX];
    char target[512];
    snprintf(workdir, sizeof workdir, "%s", app->discard_dialog_workdir);
    snprintf(target, sizeof target, "%s", app->discard_dialog_target);
    mcode_remote_ws_ref rem = app->discard_dialog_remote;
    bool untracked = app->discard_dialog_untracked;
    int staged_before = app->discard_dialog_staged_count;

    char err[256] = "";
    app->discard_dialog_open = false;

    if (mcode_remote_ws_is_set(&rem)) {
        bool sent = false;
        if (kind == MCODE_DISCARD_STASH) {
            sent = mcode_remote_git_action(app->remote, &rem, "stash_drop", NULL,
                                           target, NULL, false, false, NULL, 0);
        } else if (kind == MCODE_DISCARD_FILE) {
            sent = mcode_remote_git_action(app->remote, &rem, "discard", target,
                                           NULL, NULL, untracked, false, NULL, 0);
        } else {
            sent = mcode_remote_git_action(app->remote, &rem, "discard_all", NULL,
                                           NULL, NULL, false, false, NULL, 0);
        }
        if (!sent && ui) {
            app_chrome_notify(app->chrome, ui, "Remote machine is not connected.", CUI_TONE_DANGER);
        }
        return;
    }

    if (kind == MCODE_DISCARD_STASH) {
        bool ok = mcode_git_stash_drop(workdir, target, err, sizeof err);
        if (ok) {
            app->git_tools_err[0] = '\0';
            mcode_ui_refresh_git_tools(app);
            if (ui) app_chrome_notify(app->chrome, ui, "Dropped stash.", CUI_TONE_INFO);
        } else {
            snprintf(app->git_tools_err, sizeof app->git_tools_err, "%s",
                     err[0] ? err : "Could not drop stash.");
            if (ui) {
                app_chrome_notify(app->chrome, ui, err[0] ? err : "Could not drop stash.",
                                  CUI_TONE_DANGER);
            }
        }
        return;
    }

    bool ok = (kind == MCODE_DISCARD_FILE)
        ? mcode_git_discard_file(workdir, target, untracked, err, sizeof err)
        : mcode_git_discard_all(workdir, err, sizeof err);

    if (ok) {
        mcode_project *p = mcode_store_find_project_by_path(&app->store, workdir);
        if (p) {
            char pid[MCODE_ID_MAX];
            snprintf(pid, sizeof pid, "%s", p->id);
            mcode_ui_promote_project(app, pid);
        }
        mcode_ui_refresh_workspace_git(app);
        if (app->commit_gen_run && app->commit_gen_target == MCODE_COMMIT_GEN_SIDEBAR &&
            app->git_file_count == 0) {
            mcode_ui_cancel_commit_msg_gen(app);
        }
        for (int t = app->tab_count - 1; t >= 0; --t) {
            mcode_inspector_tab *tab = &app->tabs[t];
            if (tab->kind == MCODE_TAB_FILE && strcmp(tab->workdir, workdir) == 0 && !tab->dirty &&
                (kind == MCODE_DISCARD_ALL || strcmp(tab->rel_path, target) == 0)) {
                mcode_ui_reload_inspector_tab(app, NULL, t);
            }
        }
        if (ui) {
            const char *msg = (kind == MCODE_DISCARD_FILE)
                ? (untracked ? "Deleted untracked file." : "Discarded file changes.")
                : (staged_before > 0 ? "Discarded all unstaged changes."
                                     : "Discarded all changes.");
            app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
        }
    } else {
        mcode_ui_refresh_workspace_git(app);
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              err[0] ? err : "Could not discard changes.",
                              CUI_TONE_DANGER);
        }
    }
}

void mcode_ui_invalidate_project_file_cache(mcode_app *app) {
    if (!app) return;
    free(app->cached_project_files);
    app->cached_project_files = NULL;
    app->cached_project_file_count = 0;
    app->cached_project_files_root[0] = '\0';
    memset(&app->cached_project_files_remote, 0, sizeof app->cached_project_files_remote);
    app->cached_project_files_loading = false;
    app->cached_project_files_req[0] = '\0';
}

void mcode_ui_ensure_project_file_cache(mcode_app *app, const char *root_path, bool is_git) {
    if (!app || !root_path || !root_path[0]) return;
    char ws_root[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref ws_rem;
    memset(&ws_rem, 0, sizeof ws_rem);
    (void)mcode_ui_active_workspace(app, ws_root, sizeof ws_root, NULL, &ws_rem, NULL, NULL);
    char norm_in[MCODE_PATH_MAX];
    mcode_normalize_path(norm_in, sizeof norm_in, root_path);
    bool is_rem = mcode_remote_ws_is_set(&ws_rem) && strcmp(ws_root, norm_in) == 0;

    if (is_rem) {
        if (mcode_remote_ws_eq(&app->cached_project_files_remote, &ws_rem) &&
            strcmp(app->cached_project_files_root, norm_in) == 0 &&
            (app->cached_project_files != NULL || app->cached_project_files_loading)) {
            return;
        }
        mcode_ui_invalidate_project_file_cache(app);
        app->cached_project_files_remote = ws_rem;
        snprintf(app->cached_project_files_root, sizeof app->cached_project_files_root, "%s", norm_in);
        if (mcode_ui_remote_ws_is_ready(app, &ws_rem) &&
            mcode_remote_fs_list_files(app->remote, &ws_rem,
                                       app->cached_project_files_req,
                                       sizeof app->cached_project_files_req)) {
            app->cached_project_files_loading = true;
        }
        return;
    }

    if (app->cached_project_files &&
        !mcode_remote_ws_is_set(&app->cached_project_files_remote) &&
        strcmp(app->cached_project_files_root, root_path) == 0) {
        return;
    }
    mcode_ui_invalidate_project_file_cache(app);
    app->cached_project_file_count = mcode_project_list_files(
        root_path, is_git, &app->cached_project_files, 4096);
    snprintf(app->cached_project_files_root, sizeof app->cached_project_files_root,
             "%s", root_path);
}

void mcode_ui_close_inspector_tab(mcode_app *app, int tab_idx) {
    if (!app) return;
    close_tab_in_array(app->tabs, &app->tab_count, &app->active_tab, tab_idx);
}

static bool has_dirty_inspector_tabs(const mcode_app *app) {
    return app && workspace_has_dirty_tabs(app->tabs, app->tab_count);
}

static int find_inspector_tab_by_id(const mcode_app *app, int tab_id) {
    if (!app || tab_id <= 0) return -1;
    for (int i = 0; i < app->tab_count; ++i) {
        if (app->tabs[i].id == tab_id) return i;
    }
    return -1;
}

bool mcode_ui_request_close_tab(mcode_app *app, int tab_idx) {
    if (!app || tab_idx < 0 || tab_idx >= app->tab_count) return false;
    const mcode_inspector_tab *tab = &app->tabs[tab_idx];
    if (tab->kind == MCODE_TAB_FILE && tab->dirty) {
        app->unsaved_action = MCODE_UNSAVED_CLOSE_TAB;
        app->unsaved_tab_id = tab->id;
        app->unsaved_dialog_open = true;
        return false;
    }
    mcode_ui_close_inspector_tab(app, tab_idx);
    return true;
}

bool mcode_ui_request_close_all_tabs(mcode_app *app) {
    if (!app || app->tab_count <= 0) return false;
    if (has_dirty_inspector_tabs(app)) {
        app->unsaved_action = MCODE_UNSAVED_CLOSE_ALL_TABS;
        app->unsaved_tab_id = 0;
        app->unsaved_dialog_open = true;
        return false;
    }
    mcode_ui_close_inspector(app);
    return true;
}

bool mcode_ui_request_close_other_tabs(mcode_app *app, int keep_tab_id) {
    if (!app || app->tab_count <= 1 || find_inspector_tab_by_id(app, keep_tab_id) < 0) {
        return false;
    }
    for (int i = 0; i < app->tab_count; ++i) {
        if (app->tabs[i].id != keep_tab_id &&
            app->tabs[i].kind == MCODE_TAB_FILE && app->tabs[i].dirty) {
            app->unsaved_action = MCODE_UNSAVED_CLOSE_OTHER_TABS;
            app->unsaved_tab_id = keep_tab_id;
            app->unsaved_dialog_open = true;
            return false;
        }
    }
    for (int i = app->tab_count - 1; i >= 0; --i) {
        if (app->tabs[i].id != keep_tab_id) {
            mcode_ui_close_inspector_tab(app, i);
        }
    }
    return true;
}

void mcode_ui_close_inspector(mcode_app *app) {
    if (!app) return;
    for (int i = 0; i < app->tab_count; ++i) {
        free_inspector_tab(&app->tabs[i]);
    }
    app->tab_count = 0;
    app->active_tab = -1;
}

static int alloc_or_evict_inspector_tab(mcode_app *app, cui_ctx *ui) {
    if (app->tab_count >= MCODE_MAX_INSPECTOR_TABS) {
        int evict = -1;
        for (int i = 0; i < app->tab_count; ++i) {
            if (!app->tabs[i].dirty) { evict = i; break; }
        }
        if (evict < 0) {
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  "All open tabs have unsaved changes. Save or close a tab first.",
                                  CUI_TONE_WARNING);
            }
            return -1;
        }
        mcode_ui_close_inspector_tab(app, evict);
    }
    int idx = app->tab_count++;
    memset(&app->tabs[idx], 0, sizeof app->tabs[idx]);
    app->tabs[idx].id = ++app->tab_next_id;
    return idx;
}

void mcode_ui_open_diff_file(mcode_app *app, int file_idx) {
    if (!app || file_idx < 0 || file_idx >= app->git_file_count || !app->git_workdir[0]) return;
    (void)sync_active_workspace(app, false, false, false);
    app->git_selected_idx = file_idx;
    const mcode_diff_file *f = &app->git_files[file_idx];
    bool is_rem = mcode_remote_ws_is_set(&app->git_remote);

    for (int i = 0; i < app->tab_count; ++i) {
        mcode_inspector_tab *tab = &app->tabs[i];
        if (tab->kind == MCODE_TAB_DIFF &&
            strcmp(tab->workdir, app->git_workdir) == 0 &&
            strcmp(tab->rel_path, f->path) == 0 &&
            tab->staged == f->staged &&
            (is_rem == mcode_remote_ws_is_set(&tab->remote)) &&
            (!is_rem || mcode_remote_ws_eq(&tab->remote, &app->git_remote))) {
            if (is_rem) {
                snprintf(tab->diff_status, sizeof tab->diff_status, "%s", f->status);
                tab->diff_untracked = f->untracked;
                tab->diff_conflicted = f->conflicted;
                tab->diff_added = f->added;
                tab->diff_removed = f->removed;
                if (mcode_image_has_supported_ext(f->path)) {
                    tab->remote_loading = false;
                    tab->img_diff_gen++;
                } else if (mcode_ui_remote_ws_is_ready(app, &tab->remote)) {
                    tab->remote_loading = (!tab->diff_old && !tab->diff_new);
                    (void)mcode_remote_git_diff(app->remote, &tab->remote, f,
                                                tab->remote_req_id, sizeof tab->remote_req_id);
                }
            } else {
                populate_diff_tab(tab, app->git_workdir, f);
            }
            app->active_tab = i;
            return;
        }
    }

    int idx = alloc_or_evict_inspector_tab(app, NULL);
    if (idx < 0) return;
    mcode_inspector_tab *tab = &app->tabs[idx];
    tab->kind = MCODE_TAB_DIFF;
    if (is_rem) {
        tab->remote = app->git_remote;
        snprintf(tab->workdir, sizeof tab->workdir, "%s", app->git_workdir);
        snprintf(tab->rel_path, sizeof tab->rel_path, "%s", f->path);
        const char *base = strrchr(f->path, '/');
        snprintf(tab->title, sizeof tab->title, "%s", base ? base + 1 : f->path);
        tab->staged = f->staged;
        snprintf(tab->diff_status, sizeof tab->diff_status, "%s", f->status);
        tab->diff_untracked = f->untracked;
        tab->diff_conflicted = f->conflicted;
        tab->diff_added = f->added;
        tab->diff_removed = f->removed;
        if (mcode_image_has_supported_ext(f->path)) {
            tab->remote_loading = false;
            tab->img_diff_gen++;
        } else {
            tab->remote_loading = true;
            if (!mcode_ui_remote_ws_is_ready(app, &tab->remote) ||
                !mcode_remote_git_diff(app->remote, &tab->remote, f,
                                       tab->remote_req_id, sizeof tab->remote_req_id)) {
                tab->remote_loading = false;
            }
        }
    } else {
        populate_diff_tab(tab, app->git_workdir, f);
    }
    app->active_tab = idx;
}

static uint64_t fnv1a_bytes(const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

typedef enum {
    TAB_DISK_UNCHANGED = 0,
    TAB_DISK_CHANGED,
    TAB_DISK_DELETED,
} tab_disk_state;

static tab_disk_state check_tab_disk_state(const mcode_inspector_tab *tab) {
    if (!tab || tab->kind != MCODE_TAB_FILE || !tab->workdir[0] || !tab->rel_path[0]) {
        return TAB_DISK_UNCHANGED;
    }
    int64_t sz = 0, msec = 0, mnsec = 0;
    if (!mcode_file_stat(tab->workdir, tab->rel_path, &sz, &msec, &mnsec)) {
        return TAB_DISK_DELETED;
    }
    if (!tab->has_disk_stat) return TAB_DISK_CHANGED;
    if (sz != tab->disk_size || msec != tab->disk_mtime_sec || mnsec != tab->disk_mtime_nsec) {
        return TAB_DISK_CHANGED;
    }
    /* Guard against same-tick equal-length writes on coarse-mtime filesystems (bounded at 1 MB). */
    if (tab->has_disk_hash && !tab->is_binary && !tab->truncated && sz <= 1024 * 1024) {
        char *probe = NULL;
        size_t pcap = 0;
        bool pbin = false, ptrunc = false;
        int64_t psz = 0;
        if (mcode_file_read_preview_ex(tab->workdir, tab->rel_path, 1024 * 1024,
                                       &probe, &pcap, &pbin, &ptrunc, &psz)) {
            uint64_t h = (!pbin && !ptrunc && probe) ? fnv1a_bytes(probe, strlen(probe)) : 0;
            free(probe);
            if (pbin || ptrunc || h != tab->disk_hash) return TAB_DISK_CHANGED;
        }
    }
    return TAB_DISK_UNCHANGED;
}

typedef struct {
    char *buf;
    size_t cap;
    bool is_bin;
    bool trunc;
    int64_t fsz;
} loaded_file_preview;

static bool local_file_image_can_preview(mcode_app *app, cui_ctx *ui,
                                         const char *root_path, const char *rel_path) {
    if (!rel_path || !mcode_image_has_supported_ext(rel_path)) return false;
    if (!app || !ui || !root_path || !root_path[0]) return true;
    char full_img[MCODE_PATH_MAX];
    int n = snprintf(full_img, sizeof full_img, "%s/%s", root_path, rel_path);
    if (n <= 0 || (size_t)n >= sizeof full_img) return false;
    const mcode_image_cache_entry *pimg = mcode_ui_image_get(app, ui, full_img);
    return pimg && pimg->tex != 0;
}

static mcode_open_file_status read_previewable_local_file(
    mcode_app *app, cui_ctx *ui, const char *root_path, const char *rel_path,
    size_t max_bytes, loaded_file_preview *out) {
    if (out) memset(out, 0, sizeof *out);
    if (!root_path || !root_path[0] || !rel_path || !rel_path[0]) {
        return MCODE_OPEN_FILE_ERROR;
    }
    if (mcode_media_has_external_ext(rel_path)) {
        return MCODE_OPEN_FILE_UNPREVIEWABLE;
    }
    char *buf = NULL;
    size_t cap = 0;
    bool is_bin = false;
    bool trunc = false;
    int64_t fsz = 0;
    if (!mcode_file_read_preview_ex(root_path, rel_path, max_bytes,
                                    out ? &buf : NULL, &cap, &is_bin, &trunc, &fsz)) {
        return MCODE_OPEN_FILE_ERROR;
    }
    if (is_bin && !local_file_image_can_preview(app, ui, root_path, rel_path)) {
        free(buf);
        return MCODE_OPEN_FILE_UNPREVIEWABLE;
    }
    if (out) {
        out->buf = buf;
        out->cap = cap;
        out->is_bin = is_bin;
        out->trunc = trunc;
        out->fsz = fsz;
    } else {
        free(buf);
    }
    return MCODE_OPEN_FILE_OPENED;
}

bool mcode_ui_local_file_can_preview(mcode_app *app, cui_ctx *ui,
                                     const char *root_path, const char *rel_path) {
    return read_previewable_local_file(app, ui, root_path, rel_path,
                                       MCODE_FS_DEFAULT_MAX_BYTES, NULL) == MCODE_OPEN_FILE_OPENED;
}

static void apply_loaded_preview_to_tab(mcode_inspector_tab *tab, const char *root_path,
                                        const char *rel_path, size_t max_bytes,
                                        loaded_file_preview *lp) {
    char *buf = lp->buf;
    size_t cap = lp->cap;
    lp->buf = NULL;
    bool is_bin = lp->is_bin;
    bool trunc = lp->trunc;
    size_t text_len = (!is_bin && !trunc && buf) ? strlen(buf) : 0;
    bool do_hash = (!is_bin && !trunc && text_len <= 1024 * 1024);
    uint64_t content_hash = (do_hash && buf) ? fnv1a_bytes(buf, text_len) : 0;
    /* Allocate generous editing headroom so cui_code_editor can insert text freely. */
    if (!is_bin && !trunc) {
        size_t edit_cap = text_len + 65536;
        if (edit_cap < 65536) edit_cap = 65536;
        char *grown = realloc(buf, edit_cap);
        if (grown) {
            buf = grown;
            cap = edit_cap;
        }
    }
    free(tab->text);
    tab->text = buf;
    tab->buf_cap = cap;
    tab->dirty = false;
    tab->is_binary = is_bin;
    tab->truncated = trunc;
    tab->full_loaded = (max_bytes > (size_t)MCODE_FS_DEFAULT_MAX_BYTES && !trunc);
    tab->file_size = lp->fsz;
    tab->has_disk_stat = mcode_file_stat(root_path, rel_path, &tab->disk_size,
                                         &tab->disk_mtime_sec, &tab->disk_mtime_nsec);
    tab->has_disk_hash = do_hash;
    tab->disk_hash = content_hash;
    tab->disk_changed = false;
    tab->disk_deleted = false;
    tab->reload_gen++;
    tab->editor_cursor = 0;
    tab->editor_anchor = 0;
    tab->editor_line = 0;
    tab->img_path[0] = '\0';
    memset(&tab->img_view, 0, sizeof tab->img_view);
    if (tab->workdir != root_path) {
        snprintf(tab->workdir, sizeof tab->workdir, "%s", root_path);
    }
    if (tab->rel_path != rel_path) {
        snprintf(tab->rel_path, sizeof tab->rel_path, "%s", rel_path);
    }
    const char *base = strrchr(tab->rel_path, '/');
    snprintf(tab->title, sizeof tab->title, "%s", base ? base + 1 : tab->rel_path);
}

static mcode_open_file_status load_file_into_tab_ex(mcode_app *app, cui_ctx *ui,
                                                    mcode_inspector_tab *tab,
                                                    const char *root_path, const char *rel_path,
                                                    size_t max_bytes) {
    loaded_file_preview lp;
    mcode_open_file_status st = read_previewable_local_file(app, ui, root_path, rel_path,
                                                            max_bytes, &lp);
    if (st != MCODE_OPEN_FILE_OPENED) return st;
    apply_loaded_preview_to_tab(tab, root_path, rel_path, max_bytes, &lp);
    return MCODE_OPEN_FILE_OPENED;
}

static mcode_open_file_status load_file_into_tab(mcode_app *app, cui_ctx *ui,
                                                 mcode_inspector_tab *tab,
                                                 const char *root_path, const char *rel_path) {
    size_t max_bytes = (tab && tab->full_loaded)
        ? (size_t)MCODE_FS_FULL_MAX_BYTES : (size_t)MCODE_FS_DEFAULT_MAX_BYTES;
    return load_file_into_tab_ex(app, ui, tab, root_path, rel_path, max_bytes);
}

void mcode_ui_sync_open_file_tabs(mcode_app *app, const char *workdir_filter) {
    if (!app) return;
    for (int i = app->tab_count - 1; i >= 0; --i) {
        mcode_inspector_tab *tab = &app->tabs[i];
        if (tab->kind != MCODE_TAB_FILE) continue;
        if (mcode_remote_ws_is_set(&tab->remote)) continue;
        if (workdir_filter && workdir_filter[0] && strcmp(tab->workdir, workdir_filter) != 0) {
            continue;
        }
        tab_disk_state st = check_tab_disk_state(tab);
        if (st == TAB_DISK_DELETED) {
            if (!tab->dirty) {
                mcode_ui_close_inspector_tab(app, i);
            } else {
                tab->disk_changed = true;
                tab->disk_deleted = true;
            }
        } else if (st == TAB_DISK_CHANGED) {
            if (!tab->dirty) {
                if (load_file_into_tab(app, NULL, tab, tab->workdir, tab->rel_path) !=
                    MCODE_OPEN_FILE_OPENED) {
                    mcode_ui_close_inspector_tab(app, i);
                }
            } else {
                tab->disk_changed = true;
                tab->disk_deleted = false;
            }
        }
    }
}

mcode_open_file_status mcode_ui_open_file_preview(mcode_app *app, cui_ctx *ui,
                                                  const char *root_path, const char *rel_path) {
    return mcode_ui_open_file_at_line(app, ui, root_path, rel_path, 0);
}

mcode_open_file_status mcode_ui_open_file_at_line_ex(mcode_app *app, cui_ctx *ui,
                                                     const char *root_path,
                                                     const mcode_remote_ws_ref *remote,
                                                     const char *rel_path, int line) {
    if (!app || !root_path || !root_path[0] || !rel_path || !rel_path[0]) {
        return MCODE_OPEN_FILE_ERROR;
    }
    if (mcode_media_has_external_ext(rel_path)) {
        return MCODE_OPEN_FILE_UNPREVIEWABLE;
    }
    (void)sync_active_workspace(app, false, false, false);
    mcode_remote_ws_ref rem;
    memset(&rem, 0, sizeof rem);
    if (remote && mcode_remote_ws_is_set(remote)) {
        rem = *remote;
    } else if (mcode_remote_ws_is_set(&app->git_remote) &&
               strcmp(app->git_workdir, root_path) == 0) {
        rem = app->git_remote;
    }
    bool is_rem = mcode_remote_ws_is_set(&rem);

    for (int i = 0; i < app->tab_count; ++i) {
        mcode_inspector_tab *tab = &app->tabs[i];
        if (tab->kind == MCODE_TAB_FILE &&
            strcmp(tab->workdir, root_path) == 0 &&
            strcmp(tab->rel_path, rel_path) == 0 &&
            (is_rem == mcode_remote_ws_is_set(&tab->remote)) &&
            (!is_rem || mcode_remote_ws_eq(&tab->remote, &rem))) {
            if (!is_rem) {
                tab_disk_state st = check_tab_disk_state(tab);
                if (st == TAB_DISK_DELETED) {
                    if (!tab->dirty) {
                        mcode_ui_close_inspector_tab(app, i);
                        if (ui) app_chrome_notify(app->chrome, ui, "File no longer exists.", CUI_TONE_WARNING);
                        return MCODE_OPEN_FILE_ERROR;
                    }
                    tab->disk_changed = true;
                    tab->disk_deleted = true;
                } else if (st == TAB_DISK_CHANGED) {
                    if (!tab->dirty) {
                        mcode_open_file_status r = load_file_into_tab(app, ui, tab, root_path, rel_path);
                        if (r != MCODE_OPEN_FILE_OPENED) {
                            mcode_ui_close_inspector_tab(app, i);
                            if (r == MCODE_OPEN_FILE_ERROR && ui) {
                                app_chrome_notify(app->chrome, ui, "Could not read file.", CUI_TONE_DANGER);
                            }
                            if (ui) cui_request_redraw(ui);
                            return r;
                        }
                    } else {
                        tab->disk_changed = true;
                        tab->disk_deleted = false;
                    }
                } else if (tab->is_binary &&
                           !local_file_image_can_preview(app, ui, root_path, rel_path)) {
                    mcode_ui_close_inspector_tab(app, i);
                    if (ui) cui_request_redraw(ui);
                    return MCODE_OPEN_FILE_UNPREVIEWABLE;
                }
            } else if (!tab->dirty && !tab->remote_loading && mcode_ui_remote_ws_is_ready(app, &rem)) {
                (void)mcode_remote_fs_read(app->remote, &rem, rel_path, 0,
                                           tab->remote_req_id, sizeof tab->remote_req_id);
            }
            if (line > 0) tab->pending_goto_line = line;
            app->active_tab = i;
            if (ui) cui_request_redraw(ui);
            return MCODE_OPEN_FILE_OPENED;
        }
    }

    if (is_rem) {
        if (!mcode_ui_remote_ws_is_ready(app, &rem)) {
            if (ui) app_chrome_notify(app->chrome, ui, "Remote machine is not connected.", CUI_TONE_DANGER);
            return MCODE_OPEN_FILE_ERROR;
        }
        int idx = alloc_or_evict_inspector_tab(app, ui);
        if (idx < 0) return MCODE_OPEN_FILE_ERROR;
        mcode_inspector_tab *tab = &app->tabs[idx];
        tab->kind = MCODE_TAB_FILE;
        tab->remote = rem;
        snprintf(tab->workdir, sizeof tab->workdir, "%s", root_path);
        snprintf(tab->rel_path, sizeof tab->rel_path, "%s", rel_path);
        const char *base = strrchr(tab->rel_path, '/');
        snprintf(tab->title, sizeof tab->title, "%s", base ? base + 1 : tab->rel_path);
        tab->remote_loading = true;
        if (!mcode_remote_fs_read(app->remote, &rem, rel_path, 0,
                                  tab->remote_req_id, sizeof tab->remote_req_id)) {
            mcode_ui_close_inspector_tab(app, idx);
            if (ui) app_chrome_notify(app->chrome, ui, "Could not request remote file.", CUI_TONE_DANGER);
            return MCODE_OPEN_FILE_ERROR;
        }
        if (line > 0) tab->pending_goto_line = line;
        app->active_tab = idx;
        if (ui) cui_request_redraw(ui);
        return MCODE_OPEN_FILE_OPENED;
    }

    /* Read and verify previewability before allocating/evicting an inspector tab. */
    loaded_file_preview lp;
    mcode_open_file_status st = read_previewable_local_file(
        app, ui, root_path, rel_path, MCODE_FS_DEFAULT_MAX_BYTES, &lp);
    if (st != MCODE_OPEN_FILE_OPENED) {
        if (st == MCODE_OPEN_FILE_ERROR && ui) {
            app_chrome_notify(app->chrome, ui, "Could not read file.", CUI_TONE_DANGER);
        }
        return st;
    }
    int idx = alloc_or_evict_inspector_tab(app, ui);
    if (idx < 0) {
        free(lp.buf);
        return MCODE_OPEN_FILE_ERROR;
    }
    mcode_inspector_tab *tab = &app->tabs[idx];
    tab->kind = MCODE_TAB_FILE;
    apply_loaded_preview_to_tab(tab, root_path, rel_path, MCODE_FS_DEFAULT_MAX_BYTES, &lp);
    if (line > 0) tab->pending_goto_line = line;
    app->active_tab = idx;
    if (ui) cui_request_redraw(ui);
    return MCODE_OPEN_FILE_OPENED;
}

mcode_open_file_status mcode_ui_open_file_at_line(mcode_app *app, cui_ctx *ui,
                                                  const char *root_path, const char *rel_path,
                                                  int line) {
    return mcode_ui_open_file_at_line_ex(app, ui, root_path, NULL, rel_path, line);
}

void mcode_ui_open_commit_tab(mcode_app *app, cui_ctx *ui, const char *workdir,
                              const char *hash, const char *subject) {
    if (!app || !workdir || !workdir[0] || !hash || !hash[0]) return;
    (void)sync_active_workspace(app, false, false, false);
    mcode_remote_ws_ref rem;
    memset(&rem, 0, sizeof rem);
    if (mcode_remote_ws_is_set(&app->git_tools_remote) &&
        strcmp(app->git_tools_workdir, workdir) == 0) {
        rem = app->git_tools_remote;
    } else if (mcode_remote_ws_is_set(&app->git_remote) &&
               strcmp(app->git_workdir, workdir) == 0) {
        rem = app->git_remote;
    }
    bool is_rem = mcode_remote_ws_is_set(&rem);

    for (int i = 0; i < app->tab_count; ++i) {
        if (app->tabs[i].kind == MCODE_TAB_COMMIT &&
            strcmp(app->tabs[i].commit_hash, hash) == 0 &&
            (is_rem == mcode_remote_ws_is_set(&app->tabs[i].remote)) &&
            (!is_rem || mcode_remote_ws_eq(&app->tabs[i].remote, &rem))) {
            app->active_tab = i;
            return;
        }
    }

    if (is_rem) {
        if (!mcode_ui_remote_ws_is_ready(app, &rem)) {
            if (ui) app_chrome_notify(app->chrome, ui, "Remote machine is not connected.", CUI_TONE_DANGER);
            return;
        }
        int idx = alloc_or_evict_inspector_tab(app, ui);
        if (idx < 0) return;
        mcode_inspector_tab *tab = &app->tabs[idx];
        tab->kind = MCODE_TAB_COMMIT;
        tab->remote = rem;
        snprintf(tab->workdir, sizeof tab->workdir, "%s", workdir);
        snprintf(tab->commit_hash, sizeof tab->commit_hash, "%s", hash);
        snprintf(tab->rel_path, sizeof tab->rel_path, "%.8s \xe2\x80\x94 %s",
                 hash, (subject && subject[0]) ? subject : "Commit");
        snprintf(tab->title, sizeof tab->title, "%.8s", hash);
        tab->remote_loading = true;
        if (!mcode_remote_git_show_commit(app->remote, &rem, hash,
                                          tab->remote_req_id, sizeof tab->remote_req_id)) {
            mcode_ui_close_inspector_tab(app, idx);
            if (ui) app_chrome_notify(app->chrome, ui, "Could not load remote commit diff.", CUI_TONE_DANGER);
            return;
        }
        app->active_tab = idx;
        if (ui) cui_request_redraw(ui);
        return;
    }

    char *patch = NULL;
    if (!mcode_git_show_commit(workdir, hash, 512 * 1024, &patch) || !patch) {
        free(patch);
        if (ui) app_chrome_notify(app->chrome, ui, "Could not load commit diff.", CUI_TONE_DANGER);
        return;
    }
    int idx = alloc_or_evict_inspector_tab(app, ui);
    if (idx < 0) {
        free(patch);
        return;
    }
    mcode_inspector_tab *tab = &app->tabs[idx];
    tab->kind = MCODE_TAB_COMMIT;
    snprintf(tab->workdir, sizeof tab->workdir, "%s", workdir);
    snprintf(tab->commit_hash, sizeof tab->commit_hash, "%s", hash);
    snprintf(tab->rel_path, sizeof tab->rel_path, "%.8s \xe2\x80\x94 %s",
             hash, (subject && subject[0]) ? subject : "Commit");
    snprintf(tab->title, sizeof tab->title, "%.8s", hash);
    tab->text = patch;
    tab->buf_cap = strlen(patch) + 1;
    app->active_tab = idx;
}

static bool save_inspector_tab_ptr(mcode_app *app, cui_ctx *ui,
                                   mcode_inspector_tab *tab, int active_tab_idx, bool force) {
    if (!app || !tab) return false;
    if (tab->kind != MCODE_TAB_FILE || tab->is_binary || tab->truncated || !tab->text) return false;
    if (mcode_remote_ws_is_set(&tab->remote)) {
        if (tab->remote_loading || tab->remote_saving) return false;
        size_t text_len = strlen(tab->text);
        if (!mcode_ui_remote_ws_is_ready(app, &tab->remote) ||
            !mcode_remote_fs_write(app->remote, &tab->remote, tab->rel_path,
                                   tab->text, text_len, force, tab->has_disk_stat,
                                   tab->disk_size, tab->disk_mtime_sec, tab->disk_mtime_nsec,
                                   tab->remote_save_req_id, sizeof tab->remote_save_req_id)) {
            if (ui) app_chrome_notify(app->chrome, ui, "Could not save file on remote host.", CUI_TONE_DANGER);
            return false;
        }
        tab->remote_saving = true;
        if (ui) cui_request_redraw(ui);
        return true;
    }
    if (!force) {
        tab_disk_state st = check_tab_disk_state(tab);
        if (st == TAB_DISK_CHANGED || st == TAB_DISK_DELETED) {
            tab->disk_changed = true;
            tab->disk_deleted = (st == TAB_DISK_DELETED);
            if (active_tab_idx >= 0) app->active_tab = active_tab_idx;
            if (ui) {
                app_chrome_notify(
                    app->chrome, ui,
                    st == TAB_DISK_DELETED
                        ? "File was deleted on disk — click Save to Recreate or Close Tab."
                        : "File changed on disk — reload or click Overwrite to save.",
                    CUI_TONE_WARNING);
                cui_request_redraw(ui);
            }
            return false;
        }
    }
    size_t text_len = strlen(tab->text);
    char err[256] = "";
    if (!mcode_file_write(tab->workdir, tab->rel_path, tab->text, text_len,
                          err, sizeof err)) {
        if (ui) app_chrome_notify(app->chrome, ui, err[0] ? err : "Could not save file.", CUI_TONE_DANGER);
        return false;
    }
    tab->dirty = false;
    tab->file_size = (int64_t)text_len;
    tab->has_disk_stat = mcode_file_stat(tab->workdir, tab->rel_path, &tab->disk_size,
                                         &tab->disk_mtime_sec, &tab->disk_mtime_nsec);
    tab->has_disk_hash = true;
    tab->disk_hash = fnv1a_bytes(tab->text, text_len);
    tab->disk_changed = false;
    tab->disk_deleted = false;
    if (active_tab_idx >= 0 || strcmp(tab->workdir, app->git_workdir) == 0) {
        mcode_ui_refresh_workspace_git(app);
    }
    if (ui) cui_request_redraw(ui);
    return true;
}

bool mcode_ui_save_inspector_tab_ex(mcode_app *app, cui_ctx *ui, int tab_idx, bool force) {
    if (!app || tab_idx < 0 || tab_idx >= app->tab_count) return false;
    return save_inspector_tab_ptr(app, ui, &app->tabs[tab_idx], tab_idx, force);
}

bool mcode_ui_save_inspector_tab(mcode_app *app, cui_ctx *ui, int tab_idx) {
    return mcode_ui_save_inspector_tab_ex(app, ui, tab_idx, false);
}

void mcode_ui_reload_inspector_tab(mcode_app *app, cui_ctx *ui, int tab_idx) {
    if (!app || tab_idx < 0 || tab_idx >= app->tab_count) return;
    mcode_inspector_tab *tab = &app->tabs[tab_idx];
    if (tab->kind != MCODE_TAB_FILE) return;
    if (mcode_remote_ws_is_set(&tab->remote)) {
        if (!mcode_ui_remote_ws_is_ready(app, &tab->remote)) {
            if (ui) app_chrome_notify(app->chrome, ui, "Remote machine is not connected.", CUI_TONE_DANGER);
            return;
        }
        tab->remote_loading = true;
        if (!mcode_remote_fs_read(app->remote, &tab->remote, tab->rel_path, 0,
                                  tab->remote_req_id, sizeof tab->remote_req_id)) {
            tab->remote_loading = false;
        }
        if (ui) cui_request_redraw(ui);
        return;
    }
    mcode_open_file_status st = load_file_into_tab(app, ui, tab, tab->workdir, tab->rel_path);
    if (st != MCODE_OPEN_FILE_OPENED) {
        mcode_ui_close_inspector_tab(app, tab_idx);
        if (st == MCODE_OPEN_FILE_ERROR && ui) {
            app_chrome_notify(app->chrome, ui, "File no longer exists.", CUI_TONE_WARNING);
        }
    }
}

void mcode_ui_load_full_inspector_tab(mcode_app *app, cui_ctx *ui, int tab_idx) {
    if (!app || tab_idx < 0 || tab_idx >= app->tab_count) return;
    mcode_inspector_tab *tab = &app->tabs[tab_idx];
    if (tab->kind != MCODE_TAB_FILE) return;
    mcode_open_file_status st = load_file_into_tab_ex(
        app, ui, tab, tab->workdir, tab->rel_path, MCODE_FS_FULL_MAX_BYTES);
    if (st == MCODE_OPEN_FILE_UNPREVIEWABLE) {
        mcode_ui_close_inspector_tab(app, tab_idx);
        if (ui) cui_request_redraw(ui);
        return;
    }
    if (st != MCODE_OPEN_FILE_OPENED) {
        if (ui) app_chrome_notify(app->chrome, ui, "Could not load full file.", CUI_TONE_DANGER);
        return;
    }
    if (tab->truncated && ui) {
        app_chrome_notify(app->chrome, ui, "File exceeds 64 MB editor limit (read-only).", CUI_TONE_WARNING);
    }
    if (ui) cui_request_redraw(ui);
}

static mcode_thread *comparison_thread(mcode_app *app, mcode_thread *t) {
    if (mcode_thread_is_comparison_child(t)) {
        mcode_thread *parent = mcode_store_find_thread(&app->store, t->comparison_id);
        if (parent) return parent;
    }
    return t;
}

static void nav_history_push(mcode_app *app, const char *thread_id) {
    if (!app || !thread_id || !thread_id[0]) return;
    if (app->nav_index >= 0 && app->nav_index < app->nav_count) {
        char *current = app->nav_history[app->nav_index];
        if (strcmp(current, thread_id) == 0) return;
        const mcode_thread *next = mcode_store_find_thread(&app->store, thread_id);
        const mcode_thread *prev = mcode_store_find_thread(&app->store, current);
        if (next && prev && next->comparison_id[0] &&
            strcmp(next->comparison_id, prev->comparison_id) == 0) {
            snprintf(current, MCODE_ID_MAX, "%s", thread_id);
            return;
        }
    }
    int next_pos = (app->nav_count > 0 && app->nav_index >= 0) ? (app->nav_index + 1) : 0;
    if (next_pos >= MCODE_NAV_HISTORY_MAX) {
        memmove(app->nav_history[0], app->nav_history[1],
                (size_t)(MCODE_NAV_HISTORY_MAX - 1) * sizeof app->nav_history[0]);
        next_pos = MCODE_NAV_HISTORY_MAX - 1;
    }
    snprintf(app->nav_history[next_pos], sizeof app->nav_history[next_pos], "%s", thread_id);
    app->nav_index = next_pos;
    app->nav_count = next_pos + 1;
}

static void discard_draft_threads(mcode_app *app, const char *keep_id) {
    if (!app) return;
    for (int i = app->store.thread_count - 1; i >= 0; --i) {
        mcode_thread *t = &app->store.threads[i];
        if (!t->is_draft) continue;
        if (keep_id && keep_id[0] && strcmp(t->id, keep_id) == 0) continue;
        if (!mcode_thread_is_remote(t) && (t->active_run || t->turn_count > 0)) {
            t->is_draft = false;
            continue;
        }
        char tid[MCODE_ID_MAX];
        snprintf(tid, sizeof tid, "%s", t->id);
        mcode_store_remove_thread(&app->store, tid);
    }
}

static int nav_history_find_prev(mcode_app *app) {
    if (!app || app->nav_count <= 0 || app->nav_index < 0) return -1;
    mcode_thread *sel = mcode_store_selected_thread(&app->store);
    if (sel && sel->is_draft) {
        for (int i = app->nav_index; i >= 0; --i) {
            mcode_thread *t = mcode_store_find_thread(&app->store, app->nav_history[i]);
            if (t && !t->is_draft) return i;
        }
        return -1;
    }
    if (app->nav_count <= 1 || app->nav_index <= 0) return -1;
    for (int i = app->nav_index - 1; i >= 0; --i) {
        mcode_thread *t = mcode_store_find_thread(&app->store, app->nav_history[i]);
        if (t && !t->is_draft) return i;
    }
    return -1;
}

static int nav_history_find_next(mcode_app *app) {
    if (!app || app->nav_count <= 1 || app->nav_index < 0) return -1;
    for (int i = app->nav_index + 1; i < app->nav_count; ++i) {
        mcode_thread *t = mcode_store_find_thread(&app->store, app->nav_history[i]);
        if (t && !t->is_draft) return i;
    }
    return -1;
}

static mcode_thread *load_thread_for_selection(mcode_app *app, const char *id) {
    mcode_thread *t = mcode_store_find_or_load_thread(&app->store, id);
    if (!t) return NULL;
    if (t->comparison_id[0]) {
        if (!mcode_store_load_comparison_runs(&app->store, t->comparison_id)) return NULL;
        t = mcode_store_find_thread(&app->store, id);
    }
    (void)mcode_store_ensure_turns_loaded(&app->store, t);
    return t;
}

static void request_remote_thread_hydration(mcode_app *app, mcode_thread *t, bool allow_quick_retry) {
    if (!app || !app->remote || !t || !mcode_thread_is_remote(t) ||
        t->is_draft || !t->remote_thread_id[0]) return;
    if (t->remote_hydrated && !t->remote_stale) return;
    const mcode_remote_worker *w = mcode_remote_find_worker(app->remote, t->remote_worker_id);
    if (!w || !w->online) {
        t->remote_hydrating = false;
        return;
    }
    double now = mcode_now_mono();
    double cooldown = allow_quick_retry ? 1.0 : 2.0;
    if (t->remote_hydrating && (now - t->remote_hydrate_req_mono) < cooldown) return;
    if (mcode_remote_fetch_thread(app->remote, t->remote_worker_id, t->remote_thread_id)) {
        t->remote_hydrating = true;
        t->remote_hydrate_req_mono = now;
    } else {
        t->remote_hydrating = false;
    }
}

static void nav_history_jump(mcode_app *app, cui_ctx *ui, int target_idx) {
    if (!app || target_idx < 0 || target_idx >= app->nav_count) return;
    char target_id[MCODE_ID_MAX];
    snprintf(target_id, sizeof target_id, "%s", app->nav_history[target_idx]);
    bool was_selected = (strcmp(app->store.selected_thread_id, target_id) == 0);
    discard_draft_threads(app, target_id);
    mcode_thread *t = load_thread_for_selection(app, target_id);
    if (!t) return;
    bool had_attention = mcode_thread_needs_attention(t) || t->has_unread;
    app->nav_index = target_idx;
    t->has_unread = false;
    if (!was_selected || strcmp(app->store.selected_thread_id, t->id) != 0) {
        snprintf(app->store.selected_thread_id, sizeof app->store.selected_thread_id, "%s", t->id);
        snprintf(app->store.selected_project_id, sizeof app->store.selected_project_id,
                 "%s", t->project_id);
        request_remote_thread_hydration(app, t, false);
        (void)sync_active_workspace(app, true, had_attention, false);
        mcode_ui_refresh_workspace_git(app);
        if (!t->is_draft && !mcode_thread_is_remote(t)) mcode_ui_mark_dirty(app);
    } else {
        app->active_tab = -1;
        request_remote_thread_hydration(app, t, true);
    }
    if (app->active_tab < 0) mcode_ui_focus_composer(app, ui);
}

static void select_thread(mcode_app *app, const char *thread_id, bool focus_composer) {
    if (!app || !thread_id || !thread_id[0]) return;
    char target_id[MCODE_ID_MAX];
    snprintf(target_id, sizeof target_id, "%s", thread_id);
    bool was_selected = (strcmp(app->store.selected_thread_id, target_id) == 0);
    discard_draft_threads(app, target_id);
    mcode_thread *t = load_thread_for_selection(app, target_id);
    if (!t) return;
    bool had_attention = mcode_thread_needs_attention(t) || t->has_unread;
    t->has_unread = false;
    if (!t->is_draft) nav_history_push(app, t->id);
    if (was_selected && strcmp(app->store.selected_thread_id, t->id) == 0) {
        app->active_tab = -1;
        if (focus_composer) mcode_ui_focus_composer(app, NULL);
        request_remote_thread_hydration(app, t, true);
        if (mcode_thread_needs_attention(t)) t->scroll_to_bottom_frames = 3;
        return;
    }
    snprintf(app->store.selected_thread_id, sizeof app->store.selected_thread_id, "%s", t->id);
    snprintf(app->store.selected_project_id, sizeof app->store.selected_project_id,
             "%s", t->project_id);
    request_remote_thread_hydration(app, t, false);
    if (mcode_thread_needs_attention(t)) t->scroll_to_bottom_frames = 3;
    (void)sync_active_workspace(app, true, had_attention, false);
    mcode_ui_refresh_workspace_git(app);
    if (focus_composer && app->active_tab < 0) mcode_ui_focus_composer(app, NULL);
    if (!t->is_draft && !mcode_thread_is_remote(t)) mcode_ui_mark_dirty(app);
}

void mcode_ui_select_thread(mcode_app *app, const char *thread_id) {
    select_thread(app, thread_id, true);
}

void mcode_ui_count_active_runs(const mcode_store *store, int *out_running, int *out_waiting) {
    int running = 0;
    int waiting = 0;
    if (store) {
        for (int i = 0; i < store->thread_count; ++i) {
            const mcode_thread *t = &store->threads[i];
            if (mcode_thread_is_running(t)) ++running;
            if (mcode_thread_needs_attention(t)) ++waiting;
        }
    }
    if (out_running) *out_running = running;
    if (out_waiting) *out_waiting = waiting;
}

int mcode_ui_find_next_attention_thread(const mcode_store *store, const char *current_thread_id,
                                        bool on_inspector_tab) {
    if (!store || store->thread_count <= 0) return -1;
    int cur_idx = -1;
    if (current_thread_id && current_thread_id[0]) {
        for (int i = 0; i < store->thread_count; ++i) {
            if (strcmp(store->threads[i].id, current_thread_id) == 0) {
                cur_idx = i;
                break;
            }
        }
    }

    /* Pass 0: prioritize threads blocked on approval or question.
     * Pass 1: fall back to any actively running thread. */
    for (int pass = 0; pass < 2; ++pass) {
        if (cur_idx >= 0 && on_inspector_tab) {
            const mcode_thread *ct = &store->threads[cur_idx];
            bool match = (pass == 0) ? mcode_thread_needs_attention(ct) : mcode_thread_is_running(ct);
            if (match) return cur_idx;
        }
        int start = (cur_idx >= 0) ? cur_idx + 1 : 0;
        for (int off = 0; off < store->thread_count; ++off) {
            int idx = (start + off) % store->thread_count;
            if (idx == cur_idx) continue;
            const mcode_thread *t = &store->threads[idx];
            bool match = (pass == 0) ? mcode_thread_needs_attention(t) : mcode_thread_is_running(t);
            if (match) return idx;
        }
        if (cur_idx >= 0) {
            const mcode_thread *ct = &store->threads[cur_idx];
            bool match = (pass == 0) ? mcode_thread_needs_attention(ct) : mcode_thread_is_running(ct);
            if (match) return cur_idx;
        }
    }
    return -1;
}

void mcode_ui_finish_unsaved_action(mcode_app *app, cui_ctx *ui, bool save_first) {
    if (!app) return;
    mcode_unsaved_action act = app->unsaved_action;
    int tab_id = app->unsaved_tab_id;
    app->unsaved_dialog_open = false;
    app->unsaved_action = MCODE_UNSAVED_NONE;

    if (act == MCODE_UNSAVED_CLOSE_TAB) {
        int idx = find_inspector_tab_by_id(app, tab_id);
        if (idx < 0) return;
        if (save_first) {
            bool is_rem = mcode_remote_ws_is_set(&app->tabs[idx].remote);
            if (!mcode_ui_save_inspector_tab(app, ui, idx)) return;
            if (is_rem) {
                app->pending_unsaved_action = act;
                app->pending_unsaved_tab_id = tab_id;
                return;
            }
            idx = find_inspector_tab_by_id(app, tab_id);
            if (idx < 0) return;
        }
        mcode_ui_close_inspector_tab(app, idx);
        return;
    }

    if (act == MCODE_UNSAVED_CLOSE_OTHER_TABS) {
        if (find_inspector_tab_by_id(app, tab_id) < 0) return;
        if (save_first) {
            bool waiting_remote = false;
            for (;;) {
                int dirty_idx = -1;
                for (int i = 0; i < app->tab_count; ++i) {
                    if (app->tabs[i].id != tab_id &&
                        app->tabs[i].kind == MCODE_TAB_FILE && app->tabs[i].dirty &&
                        !app->tabs[i].remote_saving) {
                        dirty_idx = i;
                        break;
                    }
                }
                if (dirty_idx < 0) break;
                bool is_rem = mcode_remote_ws_is_set(&app->tabs[dirty_idx].remote);
                if (!mcode_ui_save_inspector_tab(app, ui, dirty_idx)) return;
                if (is_rem) waiting_remote = true;
            }
            if (waiting_remote) {
                app->pending_unsaved_action = act;
                app->pending_unsaved_tab_id = tab_id;
                return;
            }
            if (find_inspector_tab_by_id(app, tab_id) < 0) return;
        }
        for (int i = app->tab_count - 1; i >= 0; --i) {
            if (app->tabs[i].id != tab_id) {
                mcode_ui_close_inspector_tab(app, i);
            }
        }
        return;
    }

    if (save_first) {
        bool waiting_remote = false;
        for (;;) {
            int dirty_idx = -1;
            for (int i = 0; i < app->tab_count; ++i) {
                if (app->tabs[i].kind == MCODE_TAB_FILE && app->tabs[i].dirty &&
                    !app->tabs[i].remote_saving) {
                    dirty_idx = i;
                    break;
                }
            }
            if (dirty_idx < 0) break;
            bool is_rem = mcode_remote_ws_is_set(&app->tabs[dirty_idx].remote);
            if (!mcode_ui_save_inspector_tab(app, ui, dirty_idx)) return;
            if (is_rem) waiting_remote = true;
        }
        if (act == MCODE_UNSAVED_QUIT) {
            for (int w = 0; w < app->saved_workspace_count; ++w) {
                mcode_workspace_state *ws = &app->saved_workspaces[w];
                for (int i = 0; i < ws->tab_count; ++i) {
                    mcode_inspector_tab *tab = &ws->tabs[i];
                    if (tab->kind != MCODE_TAB_FILE || !tab->dirty || tab->remote_saving) continue;
                    bool is_rem = mcode_remote_ws_is_set(&tab->remote);
                    if (!save_inspector_tab_ptr(app, ui, tab, -1, false)) return;
                    if (is_rem) waiting_remote = true;
                }
            }
        }
        if (waiting_remote) {
            app->pending_unsaved_action = act;
            app->pending_unsaved_tab_id = tab_id;
            return;
        }
    }

    if (act == MCODE_UNSAVED_QUIT) {
        app_chrome_force_quit(app->chrome);
        return;
    }

    mcode_ui_close_inspector(app);
}

static void append_shell_quoted(mcode_str *out, const char *s, bool is_ps, bool is_cmd) {
    if (!out || !s) return;
    if (is_cmd) {
        mcode_str_append(out, "\"", 1);
        for (const char *p = s; *p; ++p) {
            if (*p == '"') mcode_str_append(out, "\"\"", 2);
            else mcode_str_append(out, p, 1);
        }
        mcode_str_append(out, "\"", 1);
    } else if (is_ps) {
        mcode_str_append(out, "'", 1);
        for (const char *p = s; *p; ++p) {
            if (*p == '\'') mcode_str_append(out, "''", 2);
            else mcode_str_append(out, p, 1);
        }
        mcode_str_append(out, "'", 1);
    } else {
        mcode_str_append(out, "'", 1);
        for (const char *p = s; *p; ++p) {
            if (*p == '\'') mcode_str_append(out, "'\\''", 4);
            else mcode_str_append(out, p, 1);
        }
        mcode_str_append(out, "'", 1);
    }
}

void mcode_ui_run_terminal_cmd(mcode_app *app, cui_ctx *ui, const char *cmd, const char *cwd) {
    if (!app || !cmd || !cmd[0]) return;
    app->store.show_terminal_panel = true;
    app->composer_want_focus = false;
    app->term_want_focus = true;
    mcode_ui_mark_dirty(app);

    const char *pid = "";
    mcode_thread *sel = mcode_store_selected_thread(&app->store);
    mcode_project *sel_proj = sel ? mcode_store_find_project(&app->store, sel->project_id)
        : (app->store.selected_project_id[0]
               ? mcode_store_find_project(&app->store, app->store.selected_project_id)
               : NULL);
    if (cwd && cwd[0]) {
        /* Prefer selected remote/local scope when cwd matches it; never hijack a remote
         * project for local utility commands (e.g. CLI install/update in $HOME). */
        if (sel && sel->project_id[0] &&
            ((sel->workdir[0] && strcmp(sel->workdir, cwd) == 0) ||
             (sel_proj && sel_proj->path[0] && strcmp(sel_proj->path, cwd) == 0))) {
            pid = sel->project_id;
        } else if (sel_proj && sel_proj->path[0] && strcmp(sel_proj->path, cwd) == 0) {
            pid = sel_proj->id;
        } else {
            mcode_project *cp = mcode_store_find_project_by_path(&app->store, cwd);
            if (cp && !mcode_project_is_remote(cp)) pid = cp->id;
        }
    } else {
        if (sel && sel->project_id[0]) pid = sel->project_id;
        else if (sel_proj) pid = sel_proj->id;
        else if (app->store.project_count > 0) pid = app->store.projects[0].id;
    }

    int prev_term_num = app->term_next_num;
    bool restarted = false;
    if (!mcode_ui_ensure_terminal_for(app, pid, cwd, true)) {
        if (ui) app_chrome_notify(app->chrome, ui, "Failed to start integrated terminal.", CUI_TONE_DANGER);
        return;
    }

    mcode_term_tab *tab = (app->active_term >= 0 && app->active_term < app->term_count)
        ? &app->terms[app->active_term] : NULL;
    cui_vterm_session *term = tab ? tab->session : NULL;
    bool tab_exited = !tab || !term ||
                      (tab->is_remote ? tab->remote_exited : cui_vterm_has_exited(term));
    /* Never write shell commands into a dead PTY or a custom-command tab (e.g. Neovim). */
    if (!tab || !term || tab->is_custom_cmd || tab_exited) {
        int live_shell = -1;
        for (int i = 0; i < app->term_count; ++i) {
            const mcode_term_tab *cand = &app->terms[i];
            bool cand_exited = !cand->session ||
                               (cand->is_remote ? cand->remote_exited : cui_vterm_has_exited(cand->session));
            if (!cand->is_custom_cmd && !cand_exited &&
                mcode_ui_term_tab_matches(cand, pid, cwd)) {
                live_shell = i;
                break;
            }
        }
        if (live_shell >= 0) {
            app->active_term = live_shell;
            app->terms[live_shell].last_active_seq = ++app->term_active_seq;
        } else if (tab && !tab->is_custom_cmd && term && tab_exited) {
            if (!mcode_ui_restart_active_terminal(app, pid, cwd)) {
                if (ui) app_chrome_notify(app->chrome, ui, "Failed to restart terminal.", CUI_TONE_DANGER);
                return;
            }
            restarted = true;
        } else {
            if (!mcode_ui_add_terminal_tab(app, cwd, pid)) {
                if (ui) app_chrome_notify(app->chrome, ui,
                                          "Close an existing terminal tab to run this command.",
                                          CUI_TONE_WARNING);
                return;
            }
        }
        tab = (app->active_term >= 0 && app->active_term < app->term_count)
            ? &app->terms[app->active_term] : NULL;
        term = tab ? tab->session : NULL;
    }
    if (!term) return;

    bool target_win = false;
    bool target_ps = false;
    if (tab && tab->is_remote) {
        const mcode_remote_worker *rw = app->remote
            ? mcode_remote_find_worker(app->remote, tab->remote.worker_id) : NULL;
        target_win = (rw && strcmp(rw->os, "windows") == 0);
        target_ps = target_win;
    } else {
#ifdef _WIN32
        target_win = true;
        target_ps = mcode_default_terminal_shell(NULL, 0);
#endif
    }

    mcode_str line;
    mcode_str_init(&line);
    if (cwd && cwd[0] && tab && strcmp(tab->cwd, cwd) != 0) {
        mcode_str_append_cstr(&line, target_ps ? "Set-Location -LiteralPath "
                                               : (target_win ? "cd /d " : "cd "));
        append_shell_quoted(&line, cwd, target_ps, target_win && !target_ps);
        mcode_str_append_cstr(&line, target_ps ? "; " : " && ");
        snprintf(tab->cwd, sizeof tab->cwd, "%s", cwd);
    }
    mcode_str_append_cstr(&line, cmd);
    mcode_str_append(&line, "\r", 1);

    cui_vterm_scroll_to_bottom(term);
    bool skip_ctrl_c = restarted || (app->term_next_num != prev_term_num) ||
                       (tab && tab->is_remote && !tab->remote_ready);
    if (tab && !skip_ctrl_c) {
        /* Send Ctrl+C first, then dispatch the command after a short settle so shells
         * (GNU Readline TCIFLUSH on Linux, ConPTY/PSReadLine on Windows) don't drop it. */
        free(tab->pending_cmd);
        tab->pending_cmd = (char *)malloc(line.len + 1);
        if (tab->pending_cmd) {
            memcpy(tab->pending_cmd, line.data, line.len + 1);
            tab->pending_cmd_at = mcode_now_mono() + 0.20;
            cui_vterm_write(term, "\x03", 1);
        } else {
            cui_vterm_write(term, "\x03", 1);
            cui_vterm_write(term, line.data, line.len);
        }
    } else {
        if (tab) {
            free(tab->pending_cmd);
            tab->pending_cmd = NULL;
            tab->pending_cmd_at = 0.0;
        }
        cui_vterm_write(term, line.data, line.len);
    }
    mcode_str_free(&line);
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_refresh_discovered_repos(mcode_app *app) {
    if (!app) return;
    app->discovered_repo_count = mcode_git_discover_repos(
        app->store.default_project_dir, app->discovered_repos, MCODE_MAX_DISCOVERED_REPOS);
}

static void remember_parent_dir(mcode_app *app, const char *project_path) {
    if (!app || !project_path || !project_path[0]) return;
    size_t len = strlen(project_path);
    while (len > 1 && (project_path[len - 1] == '/' || project_path[len - 1] == '\\')) --len;
    const char *sep = NULL;
    for (size_t i = len; i > 0; --i) {
        if (project_path[i - 1] == '/' || project_path[i - 1] == '\\') {
            sep = project_path + i - 1;
            break;
        }
    }
    if (sep && sep > project_path) {
        size_t plen = (size_t)(sep - project_path);
        if (plen < sizeof app->store.default_project_dir) {
            memcpy(app->store.default_project_dir, project_path, plen);
            app->store.default_project_dir[plen] = '\0';
        }
    }
}

void mcode_ui_set_project_dialog_parent(mcode_app *app, mcode_project_dialog_mode mode) {
    if (!app) return;
    if (mode == MCODE_PROJ_DIALOG_CREATE || !app->store.default_project_dir[0]) {
        mcode_git_default_projects_dir(app->new_proj_parent, sizeof app->new_proj_parent);
    } else {
        snprintf(app->new_proj_parent, sizeof app->new_proj_parent, "%s",
                 app->store.default_project_dir);
    }
}

void mcode_ui_open_project_dialog(mcode_app *app, mcode_project_dialog_mode mode) {
    if (!app) return;
    app->project_dialog_mode = (int)mode;
    app->project_dialog_err[0] = '\0';
    app->new_proj_name[0] = '\0';
    app->new_proj_init_git = false;
    app->clone_url[0] = '\0';
    app->clone_folder[0] = '\0';
    app->clone_folder_edited = false;
    app->discovered_filter[0] = '\0';
    app->github_filter[0] = '\0';
    app->github_cloning_repo[0] = '\0';

    mcode_ui_set_project_dialog_parent(app, mode);
    if (mode == MCODE_PROJ_DIALOG_OPEN) {
        mcode_ui_refresh_discovered_repos(app);
    } else if (mode == MCODE_PROJ_DIALOG_GITHUB && app->github_state == MCODE_GITHUB_IDLE &&
               !(app->chrome && app->chrome->env_screenshot_mode)) {
        mcode_ui_github_refresh(app);
    }
    app->project_dialog_want_focus =
        (mode == MCODE_PROJ_DIALOG_CREATE) ||
        (mode == MCODE_PROJ_DIALOG_GITHUB && app->github_state == MCODE_GITHUB_READY);
    app->project_dialog_open = true;
}

mcode_project *mcode_ui_add_project_and_open(mcode_app *app, cui_ctx *ui,
                                             const char *path, const char *name) {
    if (!app || !path || !path[0]) return NULL;
    bool existed = (mcode_store_find_project_by_path(&app->store, path) != NULL);
    mcode_project *p = mcode_store_add_project(&app->store, path, name);
    if (!p) return NULL;

    p->collapsed = false;
    snprintf(app->store.selected_project_id, sizeof app->store.selected_project_id, "%s", p->id);
    remember_parent_dir(app, p->path);

    /* Jump straight into an active thread for this project (or open a draft thread) */
    const char *existing_tid = NULL;
    for (int i = app->store.thread_count - 1; i >= 0; --i) {
        if (!app->store.threads[i].is_draft &&
            strcmp(app->store.threads[i].project_id, p->id) == 0 &&
            app->store.threads[i].state != MCODE_THREAD_SETTLED) {
            existing_tid = app->store.threads[i].id;
            break;
        }
    }
    if (existing_tid) {
        mcode_ui_select_thread(app, existing_tid);
    } else {
        mcode_ui_select_project(app, ui, p);
    }

    mcode_ui_mark_dirty(app);
    char msg[240];
    snprintf(msg, sizeof msg, "%s project: %s%s",
             existed ? "Opened" : "Added",
             p->name,
             p->is_git_repo ? "" : " (not a Git repo)");
    if (ui) app_chrome_notify(app->chrome, ui, msg, CUI_TONE_SUCCESS);
    return p;
}

void mcode_ui_remove_project(mcode_app *app, cui_ctx *ui, const char *project_id) {
    if (!app || !project_id || !project_id[0]) return;
    mcode_project *p = mcode_store_find_project(&app->store, project_id);
    if (!p) return;

    if (mcode_project_is_remote(p)) {
        char wid[MCODE_ID_MAX], rpid[MCODE_ID_MAX], rname[MCODE_NAME_MAX];
        snprintf(wid, sizeof wid, "%s", p->remote_worker_id);
        snprintf(rpid, sizeof rpid, "%s", p->remote_project_id);
        snprintf(rname, sizeof rname, "%s", p->name);
        if (mcode_remote_remove_project(app->remote, wid, rpid)) {
            char msg[240];
            snprintf(msg, sizeof msg, "Removed remote project %s.", rname);
            if (ui) app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
        } else if (ui) {
            char msg[192];
            format_remote_offline_msg(app->remote, wid, msg, sizeof msg);
            app_chrome_notify(app->chrome, ui, msg, CUI_TONE_DANGER);
        }
        return;
    }

    char name[MCODE_NAME_MAX];
    snprintf(name, sizeof name, "%s", p->name);

    /* Remove threads belonging to this project from Mcode state without touching files on disk */
    for (int i = app->store.thread_count - 1; i >= 0; --i) {
        mcode_thread *t = &app->store.threads[i];
        if (strcmp(t->project_id, project_id) != 0) continue;
        if (t->active_run) {
            mcode_agent_destroy(t->active_run);
            t->active_run = NULL;
        }
        if (t->title_run) {
            mcode_agent_title_destroy(t->title_run);
            t->title_run = NULL;
        }
        char tid[MCODE_ID_MAX];
        snprintf(tid, sizeof tid, "%s", t->id);
        mcode_store_remove_thread(&app->store, tid);
    }

    mcode_ui_close_project_terminals(app, project_id);
    bool removed_active_ws = (strcmp(app->active_ws_project_id, project_id) == 0);
    mcode_store_remove_project(&app->store, project_id);
    if (strcmp(app->actions_project_id, project_id) == 0) {
        app->actions_project_id[0] = '\0';
        app->actions_dialog_open = false;
    }
    if (strcmp(app->rename_project_id, project_id) == 0) {
        app->rename_project_id[0] = '\0';
        app->rename_project_open = false;
    }

    if (removed_active_ws) {
        discard_active_workspace_state(app);
    }
    discard_saved_workspaces_for_project(app, project_id);
    (void)sync_active_workspace(app, false, false, true);
    mcode_ui_refresh_workspace_git(app);
    mcode_ui_refresh_discovered_repos(app);
    mcode_ui_mark_dirty(app);

    char msg[240];
    snprintf(msg, sizeof msg, "Removed %s from Mcode (files on disk untouched).", name);
    if (ui) app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
}

void mcode_ui_init_project_git(mcode_app *app, cui_ctx *ui, mcode_project *proj) {
    if (!app || !proj) return;
    if (mcode_project_is_remote(proj)) {
        mcode_remote_ws_ref ws;
        memset(&ws, 0, sizeof ws);
        snprintf(ws.worker_id, sizeof ws.worker_id, "%s", proj->remote_worker_id);
        snprintf(ws.project_id, sizeof ws.project_id, "%s", proj->remote_project_id);
        if (!mcode_ui_remote_ws_is_ready(app, &ws) ||
            !mcode_remote_git_action(app->remote, &ws, "init", NULL, NULL, NULL,
                                     false, false, NULL, 0)) {
            if (ui) app_chrome_notify(app->chrome, ui, "Could not initialize Git on remote host.", CUI_TONE_DANGER);
        }
        return;
    }
    char proj_id[MCODE_ID_MAX];
    snprintf(proj_id, sizeof proj_id, "%s", proj->id);
    char err[256] = "";
    if (!mcode_git_init_repo(proj->path, err, sizeof err)) {
        if (ui) app_chrome_notify(app->chrome, ui, err[0] ? err : "git init failed.", CUI_TONE_DANGER);
        return;
    }
    mcode_git_inspect_repo(proj->path, &proj->is_git_repo,
                           proj->default_branch, sizeof proj->default_branch,
                           proj->remote_url, sizeof proj->remote_url);
    for (int i = 0; i < app->store.thread_count; ++i) {
        mcode_thread *t = &app->store.threads[i];
        if (strcmp(t->project_id, proj_id) == 0 && !t->branch[0] && proj->default_branch[0]) {
            snprintf(t->branch, sizeof t->branch, "%s", proj->default_branch);
        }
    }
    mcode_ui_promote_project(app, proj_id);
    mcode_ui_refresh_workspace_git(app);
    mcode_ui_mark_dirty(app);
    if (ui) app_chrome_notify(app->chrome, ui, "Initialized Git repository.", CUI_TONE_SUCCESS);
}

void mcode_ui_open_project_actions_for(mcode_app *app, cui_ctx *ui, const char *project_id) {
    if (!app) return;
    if (app->remote_config_dirty) {
        app->remote_config_dirty = false;
        mcode_ui_flush_dirty_remote_projects(app, ui);
    }
    if (app->store.project_count == 0) {
        if (ui) app_chrome_notify(app->chrome, ui, "Add a project first.", CUI_TONE_WARNING);
        return;
    }
    if (project_id && project_id[0]) {
        snprintf(app->actions_project_id, sizeof app->actions_project_id, "%s", project_id);
    } else {
        app->actions_project_id[0] = '\0';
    }
    app->qa_new_name[0] = '\0';
    app->qa_new_cmd[0] = '\0';
    app->actions_dialog_open = true;
}

void mcode_ui_open_rename_project(mcode_app *app, const mcode_project *proj) {
    if (!app || !proj) return;
    snprintf(app->rename_project_id, sizeof app->rename_project_id, "%s", proj->id);
    snprintf(app->rename_project_buf, sizeof app->rename_project_buf, "%s", proj->name);
    app->rename_project_open = true;
}

void mcode_ui_open_rename_thread(mcode_app *app, const mcode_thread *thread) {
    if (!app || !thread || !thread->id[0]) return;
    if (mcode_thread_is_comparison_child(thread)) {
        const mcode_thread *parent = mcode_store_find_thread(&app->store, thread->comparison_id);
        if (parent) thread = parent;
    }
    snprintf(app->rename_thread_id, sizeof app->rename_thread_id, "%s", thread->id);
    snprintf(app->rename_thread_buf, sizeof app->rename_thread_buf, "%s", thread->title);
    app->rename_thread_want_focus = true;
    app->rename_thread_open = true;
}

static void on_clone_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    (void)is_stderr;
    mcode_app *app = (mcode_app *)user;
    if (!app || !data || len == 0) return;

    /* Extract the latest non-empty progress segment (git prints \r-separated progress lines). */
    char latest[256] = "";
    size_t seg_start = 0;
    for (size_t i = 0; i <= len; ++i) {
        if (i == len || data[i] == '\r' || data[i] == '\n') {
            size_t a = seg_start;
            size_t b = i;
            while (a < b && isspace((unsigned char)data[a])) ++a;
            while (b > a && isspace((unsigned char)data[b - 1])) --b;
            if (b > a) {
                size_t n = b - a;
                if (n >= sizeof latest) n = sizeof latest - 1;
                memcpy(latest, data + a, n);
                latest[n] = '\0';
            }
            seg_start = i + 1;
        }
    }
    if (latest[0]) {
        mcode_mutex_lock(&app->clone_mu);
        snprintf(app->clone_status, sizeof app->clone_status, "%s", latest);
        snprintf(app->clone_last_error, sizeof app->clone_last_error, "%s", latest);
        mcode_mutex_unlock(&app->clone_mu);
    }
}

static void on_clone_exit(int exit_code, bool killed, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_mutex_lock(&app->clone_mu);
    app->clone_finished = true;
    app->clone_killed = killed;
    app->clone_exit_code = exit_code;
    mcode_mutex_unlock(&app->clone_mu);
}

static void trim_copy_arg(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src && isspace((unsigned char)*src)) ++src;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) --len;
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

bool mcode_ui_start_clone(mcode_app *app, cui_ctx *ui, const char *url,
                          const char *parent_dir, const char *folder_name) {
    (void)ui;
    if (!app || app->clone_proc) return false;
    app->project_dialog_err[0] = '\0';

    char clean_url[1024];
    char clean_parent[MCODE_PATH_MAX];
    char clean_folder[256];
    trim_copy_arg(url, clean_url, sizeof clean_url);
    trim_copy_arg(parent_dir, clean_parent, sizeof clean_parent);
    trim_copy_arg(folder_name, clean_folder, sizeof clean_folder);

    if (!clean_url[0]) {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err, "Enter a Git repository URL.");
        return false;
    }
    if (clean_url[0] == '-') {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                 "Invalid repository URL (cannot start with '-').");
        return false;
    }
    if (!clean_parent[0]) {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err, "Choose a destination folder.");
        return false;
    }
    if (!clean_folder[0] || strcmp(clean_folder, ".") == 0 ||
        strcmp(clean_folder, "..") == 0 || strchr(clean_folder, '/') || strchr(clean_folder, '\\')) {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err, "Enter a valid folder name.");
        return false;
    }

    /* Expand leading ~/ in parent_dir */
    char base[MCODE_PATH_MAX];
    if (clean_parent[0] == '~' &&
        (clean_parent[1] == '/' || clean_parent[1] == '\\' || clean_parent[1] == '\0')) {
        const char *home = mcode_home_dir();
        if (!home || !home[0]) {
            snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                     "Could not resolve home directory.");
            return false;
        }
        snprintf(base, sizeof base, "%s%s", home, clean_parent + 1);
    } else {
        snprintf(base, sizeof base, "%s", clean_parent);
    }
    size_t blen = strlen(base);
    while (blen > 1 && (base[blen - 1] == '/' || base[blen - 1] == '\\')) base[--blen] = '\0';

    char dest[MCODE_PATH_MAX];
    int n = snprintf(dest, sizeof dest, "%s/%s", base, clean_folder);
    if (n <= 0 || (size_t)n >= sizeof dest) {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err, "Destination path is too long.");
        return false;
    }

    struct stat st;
    if (stat(dest, &st) == 0) {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                 "Folder already exists: %s (use Open Folder instead).", clean_folder);
        return false;
    }

    mcode_mutex_lock(&app->clone_mu);
    snprintf(app->clone_dest, sizeof app->clone_dest, "%s", dest);
    snprintf(app->clone_status, sizeof app->clone_status, "Cloning %s...", clean_folder);
    app->clone_last_error[0] = '\0';
    app->clone_finished = false;
    app->clone_killed = false;
    app->clone_exit_code = 0;
    mcode_mutex_unlock(&app->clone_mu);

    mcode_git_auth_env aenv;
    char tok[APP_GITHUB_TOKEN_MAX] = "";
    bool has_tok = mcode_git_get_github_token(tok, sizeof tok);
    (void)mcode_git_auth_env_build(&aenv, tok, -1, true, false, false);
    memset(tok, 0, sizeof tok);

    const char *argv_auth[] = {
        "git", "-c", "credential.https://github.com.helper=",
        "clone", "--progress", "--", clean_url, dest, NULL
    };
    const char *argv_plain[] = { "git", "clone", "--progress", "--", clean_url, dest, NULL };
    app->clone_proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = has_tok ? argv_auth : argv_plain,
        .cwd = NULL,
        .env = aenv.count ? aenv.ptrs : NULL,
        .merge_stderr = true,
        .on_bytes = on_clone_bytes,
        .on_exit = on_clone_exit,
        .user = app,
    });
    mcode_git_auth_env_free(&aenv);
    if (!app->clone_proc) {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                 "Could not start git clone (is git installed?).");
        return false;
    }
    return true;
}

void mcode_ui_cancel_clone(mcode_app *app) {
    if (!app || !app->clone_proc) return;
    mcode_proc_stop(app->clone_proc);
}

enum {
    MCODE_MAX_GITHUB_REPOS = 100,
};

struct mcode_github_fetch {
    char token[APP_GITHUB_TOKEN_MAX];
    mcode_thread_handle thread;
    bool thread_started;
    mcode_mutex mu;
    bool cancel_requested;
    bool finished;
    bool ok;
    int http_status;
    mcode_github_user user;
    mcode_github_repo *repos;
    int repo_count;
    char error[256];
};

static bool github_fetch_should_abort(void *user) {
    mcode_github_fetch *f = (mcode_github_fetch *)user;
    if (!f) return true;
    mcode_mutex_lock(&f->mu);
    bool cancel = f->cancel_requested;
    mcode_mutex_unlock(&f->mu);
    return cancel;
}

static void *github_fetch_worker_main(void *arg) {
    mcode_github_fetch *f = (mcode_github_fetch *)arg;
    mcode_github_user u;
    memset(&u, 0, sizeof u);
    int status = 0;
    char err[256] = "";
    bool ok = false;
    mcode_github_repo *repos = NULL;
    int repo_count = 0;

    if (mcode_github_api_get_user(f->token, github_fetch_should_abort, f, &u, &status, err, sizeof err)) {
        repos = calloc(MCODE_MAX_GITHUB_REPOS, sizeof *repos);
        if (!repos) {
            snprintf(err, sizeof err, "Out of memory loading GitHub repositories.");
        } else {
            int n = mcode_github_api_list_repos(f->token, github_fetch_should_abort, f,
                                                repos, MCODE_MAX_GITHUB_REPOS,
                                                &status, err, sizeof err);
            if (n >= 0) {
                repo_count = n;
                ok = true;
            } else {
                free(repos);
                repos = NULL;
            }
        }
    }

    mcode_mutex_lock(&f->mu);
    f->ok = ok;
    f->http_status = status;
    f->user = u;
    f->repos = repos;
    f->repo_count = repo_count;
    snprintf(f->error, sizeof f->error, "%s", err);
    f->finished = true;
    mcode_mutex_unlock(&f->mu);
    return NULL;
}

static void github_fetch_cancel_and_destroy(mcode_app *app) {
    if (!app || !app->github_fetch) return;
    mcode_github_fetch *f = app->github_fetch;
    mcode_mutex_lock(&f->mu);
    f->cancel_requested = true;
    mcode_mutex_unlock(&f->mu);
    if (f->thread_started) {
        mcode_thread_join(f->thread);
        f->thread_started = false;
    }
    free(f->repos);
    mcode_mutex_destroy(&f->mu);
    memset(f->token, 0, sizeof f->token);
    free(f);
    app->github_fetch = NULL;
}

static void sync_github_token_from_settings(mcode_app *app) {
    if (!app || !app->chrome) return;
    if (app->chrome->settings_dirty) return;
    char clean[APP_GITHUB_TOKEN_MAX] = "";
    trim_copy_arg(app->chrome->settings.mcode.github_token, clean, sizeof clean);
    if (strcmp(app->github_token_applied, clean) == 0) {
        memset(clean, 0, sizeof clean);
        return;
    }
    snprintf(app->github_token_applied, sizeof app->github_token_applied, "%s", clean);
    mcode_git_set_github_token(clean);
    github_fetch_cancel_and_destroy(app);
    app->github_username[0] = '\0';
    app->github_repo_count = 0;
    app->github_err[0] = '\0';
    app->github_state = clean[0] ? MCODE_GITHUB_IDLE : MCODE_GITHUB_NO_TOKEN;
    memset(clean, 0, sizeof clean);

    if (app->github_state == MCODE_GITHUB_IDLE &&
        !(app->chrome && app->chrome->env_screenshot_mode) &&
        ((app->project_dialog_open && app->project_dialog_mode == MCODE_PROJ_DIALOG_GITHUB) ||
         (app->remote_proj_modal_open && app->remote_proj_mode == 3))) {
        mcode_ui_github_refresh(app);
    }
}

void mcode_ui_open_github_token_settings(mcode_app *app, cui_ctx *ui) {
    if (!app || !app->chrome) return;
    app->project_dialog_open = false;
    app->remote_proj_modal_open = false;
    app->chrome->settings_section = SETTINGS_SECTION_GENERAL;
    app->chrome->focus_github_token = true;
    app->chrome->settings_open = true;
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_github_refresh(mcode_app *app) {
    if (!app) return;
    github_fetch_cancel_and_destroy(app);

    char tok[APP_GITHUB_TOKEN_MAX] = "";
    if (app->chrome) {
        trim_copy_arg(app->chrome->settings.mcode.github_token, tok, sizeof tok);
    }
    if (!tok[0]) {
        (void)mcode_git_get_github_token(tok, sizeof tok);
    } else {
        snprintf(app->github_token_applied, sizeof app->github_token_applied, "%s", tok);
        mcode_git_set_github_token(tok);
    }

    if (!tok[0]) {
        app->github_username[0] = '\0';
        app->github_repo_count = 0;
        app->github_err[0] = '\0';
        app->github_state = MCODE_GITHUB_NO_TOKEN;
        return;
    }

    mcode_github_fetch *f = calloc(1, sizeof *f);
    if (!f) {
        memset(tok, 0, sizeof tok);
        app->github_state = MCODE_GITHUB_ERROR;
        snprintf(app->github_err, sizeof app->github_err, "Out of memory.");
        return;
    }
    snprintf(f->token, sizeof f->token, "%s", tok);
    memset(tok, 0, sizeof tok);
    mcode_mutex_init(&f->mu);

    app->github_state = MCODE_GITHUB_LOADING;
    app->github_err[0] = '\0';
    app->project_dialog_err[0] = '\0';

    if (!mcode_thread_create(&f->thread, github_fetch_worker_main, f)) {
        mcode_mutex_destroy(&f->mu);
        memset(f->token, 0, sizeof f->token);
        free(f);
        app->github_state = MCODE_GITHUB_ERROR;
        snprintf(app->github_err, sizeof app->github_err, "Could not start GitHub request.");
        return;
    }
    f->thread_started = true;
    app->github_fetch = f;
}

bool mcode_ui_start_github_clone(mcode_app *app, cui_ctx *ui,
                                 const mcode_github_repo *repo,
                                 const char *parent_dir) {
    if (!app || !repo || app->clone_proc) return false;
    app->project_dialog_err[0] = '\0';

    char clean_parent[MCODE_PATH_MAX];
    char clean_folder[MCODE_NAME_MAX];
    char clean_full[192];
    char clean_url[384];
    trim_copy_arg(parent_dir, clean_parent, sizeof clean_parent);
    trim_copy_arg(repo->name, clean_folder, sizeof clean_folder);
    trim_copy_arg(repo->full_name, clean_full, sizeof clean_full);
    trim_copy_arg(repo->clone_url, clean_url, sizeof clean_url);

    if (!clean_parent[0]) {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                 "Choose a destination folder.");
        return false;
    }
    if (!clean_folder[0] || strcmp(clean_folder, ".") == 0 ||
        strcmp(clean_folder, "..") == 0 || strchr(clean_folder, '/') || strchr(clean_folder, '\\')) {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                 "Invalid repository folder name.");
        return false;
    }
    if (!clean_full[0] || clean_full[0] == '-' || (clean_url[0] && clean_url[0] == '-')) {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                 "Invalid GitHub repository identifier.");
        return false;
    }
    if (!clean_url[0]) {
        char candidate[384];
        snprintf(candidate, sizeof candidate, "https://github.com/%s.git", clean_full);
        char slug[192] = "";
        if (!mcode_github_extract_owner_repo(candidate, slug, sizeof slug)) {
            snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                     "Invalid GitHub repository identifier.");
            return false;
        }
        snprintf(clean_url, sizeof clean_url, "%s", candidate);
    }

    char base[MCODE_PATH_MAX];
    if (clean_parent[0] == '~' &&
        (clean_parent[1] == '/' || clean_parent[1] == '\\' || clean_parent[1] == '\0')) {
        const char *home = mcode_home_dir();
        if (!home || !home[0]) {
            snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                     "Could not resolve home directory.");
            return false;
        }
        snprintf(base, sizeof base, "%s%s", home, clean_parent + 1);
    } else {
        snprintf(base, sizeof base, "%s", clean_parent);
    }
    size_t blen = strlen(base);
    while (blen > 1 && (base[blen - 1] == '/' || base[blen - 1] == '\\')) base[--blen] = '\0';

    char dest[MCODE_PATH_MAX];
    int n = snprintf(dest, sizeof dest, "%s/%s", base, clean_folder);
    if (n <= 0 || (size_t)n >= sizeof dest) {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                 "Destination path is too long.");
        return false;
    }

    struct stat st;
    if (stat(dest, &st) == 0) {
        /* If the destination already contains a clone of this exact GitHub repo, open it directly. */
        bool is_repo = false;
        char branch[MCODE_BRANCH_MAX] = "";
        char remote[512] = "";
        char existing_slug[192] = "";
        char target_slug[192] = "";
        for (size_t i = 0; clean_full[i] && i + 1 < sizeof target_slug; ++i) {
            target_slug[i] = (char)tolower((unsigned char)clean_full[i]);
            target_slug[i + 1] = '\0';
        }
        if (mcode_git_inspect_repo(dest, &is_repo, branch, sizeof branch, remote, sizeof remote) &&
            is_repo &&
            mcode_github_extract_owner_repo(remote, existing_slug, sizeof existing_slug) &&
            strcmp(existing_slug, target_slug) == 0) {
            mcode_ui_add_project_and_open(app, ui, dest, NULL);
            app->project_dialog_open = false;
            return true;
        }
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                 "Folder already exists: %s (choose another location or use Open Folder).",
                 clean_folder);
        return false;
    }

    mcode_mutex_lock(&app->clone_mu);
    snprintf(app->clone_dest, sizeof app->clone_dest, "%s", dest);
    snprintf(app->clone_status, sizeof app->clone_status, "Cloning %s...", clean_full);
    app->clone_last_error[0] = '\0';
    app->clone_finished = false;
    app->clone_killed = false;
    app->clone_exit_code = 0;
    mcode_mutex_unlock(&app->clone_mu);
    snprintf(app->github_cloning_repo, sizeof app->github_cloning_repo, "%s", clean_full);

    mcode_git_auth_env aenv;
    char tok[APP_GITHUB_TOKEN_MAX] = "";
    bool has_tok = mcode_git_get_github_token(tok, sizeof tok);
    (void)mcode_git_auth_env_build(&aenv, tok, -1, true, false, false);
    memset(tok, 0, sizeof tok);

    const char *argv_auth[] = {
        "git", "-c", "credential.https://github.com.helper=",
        "clone", "--progress", "--", clean_url, dest, NULL
    };
    const char *argv_plain[] = { "git", "clone", "--progress", "--", clean_url, dest, NULL };
    app->clone_proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = has_tok ? argv_auth : argv_plain,
        .cwd = NULL,
        .env = aenv.count ? aenv.ptrs : NULL,
        .merge_stderr = true,
        .on_bytes = on_clone_bytes,
        .on_exit = on_clone_exit,
        .user = app,
    });
    mcode_git_auth_env_free(&aenv);
    if (!app->clone_proc) {
        app->github_cloning_repo[0] = '\0';
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err,
                 "Could not start cloning %s.", clean_full);
        return false;
    }
    return true;
}

static bool model_supports_effort(const mcode_model_catalog *cat, app_agent_kind agent,
                                  const char *model_id, const char *effort) {
    if (!effort || !effort[0]) return false;
    const mcode_model_option *opt = mcode_model_find(cat, agent, model_id);
    if (!opt || opt->effort_count <= 0) return true;
    for (int i = 0; i < opt->effort_count; ++i) {
        if (strcmp(opt->efforts[i], effort) == 0) return true;
    }
    return false;
}

void mcode_ui_save_default_model(mcode_app *app, app_agent_kind agent,
                                 const char *model, const char *effort) {
    if (!app || !app->chrome) return;
    if (agent < 0 || agent >= APP_AGENT_COUNT) return;
    app_settings *s = &app->chrome->settings;
    bool dirty = false;
    if (s->mcode.default_agent != agent) {
        s->mcode.default_agent = agent;
        dirty = true;
    }
    if (model != NULL) {
        char *dst = (agent == APP_AGENT_CLAUDE) ? s->mcode.default_claude_model
                  : (agent == APP_AGENT_CODEX)  ? s->mcode.default_codex_model
                  : s->mcode.default_agy_model;
        if (strcmp(dst, model) != 0) {
            snprintf(dst, APP_MODEL_NAME_MAX, "%s", model);
            dirty = true;
        }
    }
    if (effort != NULL && (agent == APP_AGENT_CLAUDE || agent == APP_AGENT_CODEX)) {
        char *edst = (agent == APP_AGENT_CLAUDE) ? s->mcode.default_claude_effort
                                                 : s->mcode.default_codex_effort;
        if (strcmp(edst, effort) != 0) {
            snprintf(edst, APP_EFFORT_NAME_MAX, "%s", effort);
            dirty = true;
        }
    }
    if (dirty) {
        app_settings_save(s, app->chrome->cli.settings_path);
    }
}

void mcode_ui_save_default_perm_mode(mcode_app *app, mcode_permission_mode mode) {
    if (!app || !app->chrome) return;
    if (mode < 0 || mode >= APP_PERM_COUNT) return;
    app_settings *s = &app->chrome->settings;
    bool auto_ap = (mode == MCODE_PERM_FULL_ACCESS);
    if (s->mcode.default_permission_mode != mode ||
        s->mcode.auto_approve_permissions != auto_ap) {
        s->mcode.default_permission_mode = mode;
        s->mcode.auto_approve_permissions = auto_ap;
        app_settings_save(s, app->chrome->cli.settings_path);
    }
}

static mcode_thread *create_thread_internal(mcode_app *app, cui_ctx *ui, mcode_project *proj,
                                            const char *title, app_agent_kind agent,
                                            const char *model, mcode_permission_mode perm_mode,
                                            bool use_worktree, const char *wt_branch,
                                            bool show_chat) {
    if (!app || !proj) return NULL;
    bool is_remote = mcode_project_is_remote(proj);
    const app_settings *s = app_chrome_settings(app->chrome);
    const char *final_title = (title && title[0]) ? title : "New thread";
    const char *final_model = (model && model[0]) ? model : mcode_agent_default_model(s, agent);
    if (perm_mode < 0 || perm_mode >= APP_PERM_COUNT) perm_mode = MCODE_PERM_ACCEPT_EDITS;

    /* Discard any prior unsent draft before opening a fresh one. */
    discard_draft_threads(app, NULL);

    char workdir[MCODE_PATH_MAX];
    char branch[MCODE_BRANCH_MAX];
    snprintf(workdir, sizeof workdir, "%s", proj->path);
    snprintf(branch, sizeof branch, "%s", proj->default_branch);
    bool created_wt = false;

    if (!is_remote && use_worktree && proj->is_git_repo) {
        char wt_path[MCODE_PATH_MAX] = "";
        char wt_br[MCODE_BRANCH_MAX] = "";
        char err[256] = "";
        if (mcode_git_worktree_add(proj->path, NULL, wt_branch, NULL, wt_path, sizeof wt_path,
                                   wt_br, sizeof wt_br, err, sizeof err)) {
            snprintf(workdir, sizeof workdir, "%s", wt_path);
            snprintf(branch, sizeof branch, "%s", wt_br);
            created_wt = true;
        } else {
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  err[0] ? err : "Could not create Git worktree; using main workspace.",
                                  CUI_TONE_WARNING);
            }
        }
    }

    /* Keep new threads (local and remote) as unsent drafts until the first
     * message is sent so opening or clicking a project never saves empty
     * threads (except local worktree threads which own a created worktree). */
    mcode_thread *t = mcode_store_add_thread(&app->store, proj, final_title,
                                             agent, final_model,
                                             perm_mode == MCODE_PERM_FULL_ACCESS,
                                             workdir, branch);
    if (t) {
        t->perm_mode = perm_mode;
        t->auto_approve = (perm_mode == MCODE_PERM_FULL_ACCESS);
        const char *def_effort = mcode_agent_default_effort(s, agent);
        const char *eff_model = final_model[0] ? final_model
            : ((agent >= 0 && agent < APP_AGENT_COUNT) ? app->models.cli_default_model[agent] : "");
        if (model_supports_effort(&app->models, agent, eff_model, def_effort)) {
            snprintf(t->reasoning_effort, sizeof t->reasoning_effort, "%s", def_effort);
        }
        if (is_remote) {
            snprintf(t->workdir, sizeof t->workdir, "%s", proj->path);
            snprintf(t->remote_worker_id, sizeof t->remote_worker_id, "%s", proj->remote_worker_id);
            snprintf(t->remote_worker_name, sizeof t->remote_worker_name, "%s", proj->remote_worker_name);
            t->remote_thread_id[0] = '\0';
            t->remote_hydrated = true;
        }
        t->is_draft = !created_wt;
        t->is_worktree = created_wt;
        if (created_wt) {
            snprintf(t->worktree_base, sizeof t->worktree_base, "%s", proj->path);
            mcode_ui_mark_dirty(app);
        }
        mcode_ui_set_project_collapsed(app, proj, false);
        if (mcode_project_is_remote(proj)) {
            mcode_ui_set_remote_worker_collapsed(app, proj->remote_worker_id, false);
        }
        snprintf(app->store.selected_project_id, sizeof app->store.selected_project_id,
                 "%s", proj->id);
        (void)sync_active_workspace(app, show_chat, show_chat, !show_chat);
        mcode_ui_refresh_workspace_git(app);
        if (app->active_tab < 0) mcode_ui_focus_composer(app, ui);
    }
    return t;
}

mcode_thread *mcode_ui_create_thread_ex(mcode_app *app, cui_ctx *ui, mcode_project *proj,
                                        const char *title, app_agent_kind agent,
                                        const char *model, mcode_permission_mode perm_mode,
                                        bool use_worktree, const char *wt_branch) {
    return create_thread_internal(app, ui, proj, title, agent, model, perm_mode,
                                  use_worktree, wt_branch, true);
}

mcode_thread *mcode_ui_create_thread(mcode_app *app, cui_ctx *ui, mcode_project *proj,
                                     const char *title, app_agent_kind agent,
                                     const char *model, mcode_permission_mode perm_mode) {
    return create_thread_internal(app, ui, proj, title, agent, model, perm_mode,
                                  false, NULL, true);
}

static mcode_thread *quick_new_thread_ex(mcode_app *app, cui_ctx *ui, mcode_project *proj,
                                         bool show_chat) {
    if (!app || !proj) return NULL;
    mcode_thread *sel = mcode_store_selected_thread(&app->store);
    if (sel && sel->is_draft && strcmp(sel->project_id, proj->id) == 0) {
        mcode_ui_set_project_collapsed(app, proj, false);
        if (mcode_project_is_remote(proj)) {
            mcode_ui_set_remote_worker_collapsed(app, proj->remote_worker_id, false);
        }
        snprintf(app->store.selected_project_id, sizeof app->store.selected_project_id,
                 "%s", proj->id);
        (void)sync_active_workspace(app, show_chat, show_chat, !show_chat);
        if (app->active_tab < 0) mcode_ui_focus_composer(app, ui);
        return sel;
    }
    const app_settings *s = app_chrome_settings(app->chrome);
    mcode_permission_mode perm_mode = s ? app_settings_effective_perm_mode(s) : MCODE_PERM_ACCEPT_EDITS;
    app_agent_kind ag = s ? s->mcode.default_agent : APP_AGENT_CLAUDE;
    return create_thread_internal(app, ui, proj, "", ag, mcode_agent_default_model(s, ag),
                                  perm_mode, false, NULL, show_chat);
}

mcode_thread *mcode_ui_quick_new_thread(mcode_app *app, cui_ctx *ui, mcode_project *proj) {
    return quick_new_thread_ex(app, ui, proj, true);
}

mcode_thread *mcode_ui_select_project(mcode_app *app, cui_ctx *ui, mcode_project *proj) {
    return quick_new_thread_ex(app, ui, proj, false);
}

void mcode_ui_open_new_thread_dialog(mcode_app *app, const mcode_project *proj) {
    if (!app || app->store.project_count == 0) return;
    const app_settings *s = app_chrome_settings(app->chrome);
    app->new_thread_project_idx = 0;
    const char *want_id = proj ? proj->id : app->store.selected_project_id;
    if (want_id && want_id[0]) {
        for (int i = 0; i < app->store.project_count; ++i) {
            if (strcmp(app->store.projects[i].id, want_id) == 0) {
                app->new_thread_project_idx = i;
                break;
            }
        }
    }
    app_agent_kind ag = s ? s->mcode.default_agent : APP_AGENT_CLAUDE;
    app->new_thread_agent = (int)ag;
    app->new_thread_title[0] = '\0';
    snprintf(app->new_thread_model, sizeof app->new_thread_model, "%s",
             mcode_agent_default_model(s, ag));
    app->new_thread_custom_model = false;
    app->new_thread_perm_mode = s ? app_settings_effective_perm_mode(s) : MCODE_PERM_ACCEPT_EDITS;
    app->new_thread_use_worktree = false;
    app->new_thread_worktree_branch[0] = '\0';
    app->new_thread_open = true;
}

void mcode_ui_open_provider_test(mcode_app *app, const mcode_project *proj) {
    if (!proj || app->provider_test_setup) return;
    const app_settings *s = app_chrome_settings(app->chrome);
    app_agent_kind agent = s->mcode.default_agent;
    if ((unsigned)agent >= APP_AGENT_COUNT) agent = APP_AGENT_CLAUDE;
    if (!app->cli_status.available[agent]) {
        for (int i = 0; i < APP_AGENT_COUNT; ++i) {
            if (app->cli_status.available[i]) {
                agent = (app_agent_kind)i;
                break;
            }
        }
    }
    mcode_provider_test_run *run = &app->provider_test_runs[0];
    *run = (mcode_provider_test_run){ .id = ++app->provider_test_next_id, .agent = agent };
    const char *model = mcode_agent_default_model(s, agent);
    if (!model[0]) model = app->models.cli_default_model[agent];
    if (!model[0] && app->models.count[agent] > 0) model = app->models.items[agent][0].id;
    snprintf(run->model, sizeof run->model, "%s", model);
    snprintf(app->provider_test_project_id, sizeof app->provider_test_project_id, "%s", proj->id);
    app->provider_test_count = 1;
    app->provider_test_task[0] = '\0';
    app->provider_test_error[0] = '\0';
    app->provider_test_focus_task = true;
    app->provider_test_showed_error = false;
    app->provider_test_last_focus = 0;
    app->provider_test_open = true;
}

bool mcode_ui_str_is_blank(const char *s) {
    if (!s) return true;
    while (*s) {
        if (!isspace((unsigned char)*s)) return false;
        ++s;
    }
    return true;
}

static bool start_thread_turn(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                              const char *prompt,
                              const char *const *images, int image_count,
                              bool is_steer, const char *starting_commit) {
    bool blank_text = mcode_ui_str_is_blank(prompt);
    bool has_imgs = (images && image_count > 0);
    if (!app || !thread || (blank_text && !has_imgs)) return false;
    if (mcode_thread_is_running(thread)) return false;
    if (!prompt) prompt = "";

    if (mcode_thread_is_remote(thread)) {
        char rem_err[256] = "";
        char req_id[32] = "";
        if (thread->is_draft || !thread->remote_thread_id[0]) {
            mcode_project *proj = mcode_store_find_project(&app->store, thread->project_id);
            if (!proj || !mcode_project_is_remote(proj)) {
                if (ui) app_chrome_notify(app->chrome, ui, "Remote project is no longer available.", CUI_TONE_DANGER);
                return false;
            }
            if (!mcode_remote_create_thread_and_start(app->remote, proj, thread, prompt,
                                                      images, image_count, rem_err, sizeof rem_err)) {
                if (ui) app_chrome_notify(app->chrome, ui,
                                          rem_err[0] ? rem_err : "Remote relay is not connected.",
                                          CUI_TONE_DANGER);
                return false;
            }
            mcode_ui_set_project_collapsed(app, proj, false);
            mcode_ui_set_remote_worker_collapsed(app, proj->remote_worker_id, false);
        } else if (!mcode_remote_start_turn(app->remote, thread, prompt,
                                            images, image_count,
                                            req_id, sizeof req_id, rem_err, sizeof rem_err)) {
            if (ui) app_chrome_notify(app->chrome, ui,
                                      rem_err[0] ? rem_err : "Remote relay is not connected.",
                                      CUI_TONE_DANGER);
            return false;
        }
        mcode_remote_begin_optimistic_turn(thread, prompt, images, image_count, req_id);
        mcode_ui_promote_project(app, thread->project_id);
        if (ui) cui_request_redraw(ui);
        return true;
    }
    if (!mcode_store_ensure_turns_loaded(&app->store, thread)) {
        if (ui) app_chrome_notify(app->chrome, ui,
                                  "Could not load conversation history for this thread.",
                                  CUI_TONE_DANGER);
        return false;
    }

    bool should_auto_title = (!thread->comparison_id[0] && thread->turn_count == 0 &&
        (strcmp(thread->title, "New thread") == 0 || thread->title[0] == '\0'));
    bool was_draft = thread->is_draft;

    comparison_thread(app, thread)->state = MCODE_THREAD_ACTIVE;
    thread->has_unread = false;
    thread->stop_requested = false;
    thread->queue_paused = false;

    /* Capture non-destructive Git tree checkpoint before the turn mutates files
     * (runs off the UI thread before spawning the agent so Enter renders immediately). */
    char ckpt_tree[sizeof thread->turns[0].checkpoint_tree] = "";
    bool want_async_ckpt = false;
    if (starting_commit) {
        snprintf(ckpt_tree, sizeof ckpt_tree, "%s", starting_commit);
    } else if (thread->workdir[0]) {
        mcode_project *cp = mcode_store_find_project(&app->store, thread->project_id);
        if (!cp || cp->is_git_repo || thread->is_worktree) {
            want_async_ckpt = true;
        }
    }

    char err[256] = "";
    const app_settings *settings = app_chrome_settings(app->chrome);
    const mcode_project *proj_cfg = mcode_store_find_project(&app->store, thread->project_id);
    if (!mcode_agent_start_async(thread, settings, proj_cfg, &app->commands,
                                 prompt, images, image_count, want_async_ckpt,
                                 err, sizeof err)) {
        const char *message = err[0] ? err : "Could not start agent.";
        if (starting_commit) {
            mcode_turn *turn = thread->turn_count ? &thread->turns[0] : mcode_thread_add_turn(thread, prompt);
            if (turn) {
                turn->failed = true;
                snprintf(turn->checkpoint_tree, sizeof turn->checkpoint_tree, "%s", starting_commit);
                mcode_block *error = mcode_turn_add_block(turn, MCODE_BLOCK_ERROR);
                if (error) mcode_str_set(&error->text, message);
            }
        }
        if (ui) app_chrome_notify(app->chrome, ui, message, CUI_TONE_DANGER);
        return false;
    }

    if (thread->turn_count > 0 && ckpt_tree[0]) {
        snprintf(thread->turns[thread->turn_count - 1].checkpoint_tree,
                 sizeof thread->turns[thread->turn_count - 1].checkpoint_tree,
                 "%s", ckpt_tree);
    }

    if (is_steer && thread->turn_count > 0) {
        thread->turns[thread->turn_count - 1].steered = true;
    }
    if (was_draft) {
        thread->is_draft = false;
        thread->created_at = mcode_now_epoch();
        thread->updated_at = thread->created_at;
        mcode_project *proj = mcode_store_find_project(&app->store, thread->project_id);
        if (proj) proj->collapsed = false;
        nav_history_push(app, thread->id);
        if (!mcode_remote_ws_is_set(&app->git_remote) &&
            thread->workdir[0] &&
            strcmp(app->git_workdir, thread->workdir) == 0) {
            free(thread->diff_files);
            thread->diff_files = NULL;
            if (app->git_file_count > 0 && app->git_files) {
                thread->diff_files = malloc((size_t)app->git_file_count * sizeof *thread->diff_files);
                if (thread->diff_files) {
                    memcpy(thread->diff_files, app->git_files,
                           (size_t)app->git_file_count * sizeof *thread->diff_files);
                }
            }
            thread->diff_file_count = thread->diff_files ? app->git_file_count : 0;
            thread->total_added = app->git_total_added;
            thread->total_removed = app->git_total_removed;
            thread->selected_diff_file = (thread->diff_file_count > 0 &&
                                          app->git_selected_idx >= 0 &&
                                          app->git_selected_idx < thread->diff_file_count)
                ? app->git_selected_idx : (thread->diff_file_count > 0 ? 0 : -1);
        }
    }
    /* Set an immediate fallback title and ask the provider for a concise title in parallel. */
    if (should_auto_title) {
        const char *p = prompt;
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
        size_t n = 0;
        while (p[n] && p[n] != '\n' && p[n] != '\r' && n < 56) ++n;
        n = mcode_utf8_truncate_len(p, n);
        if (n > 0) {
            snprintf(thread->title, sizeof thread->title, "%.*s%s",
                     (int)n, p, (p[n] != '\0') ? "..." : "");
        } else if (has_imgs) {
            if (image_count == 1) {
                const char *lbl = mcode_image_display_label(images[0], NULL);
                snprintf(thread->title, sizeof thread->title, "%s", lbl && lbl[0] ? lbl : "Image");
            } else {
                snprintf(thread->title, sizeof thread->title, "%d images", image_count);
            }
        }
        snprintf(thread->title_auto_fallback, sizeof thread->title_auto_fallback,
                 "%s", thread->title);
        if (thread->title_run) {
            mcode_agent_title_destroy(thread->title_run);
            thread->title_run = NULL;
        }
        if (!blank_text) {
            thread->title_run = mcode_agent_start_title_ex(thread, settings, &app->models,
                                                           app->one_shot_pool, prompt);
        }
    }
    mcode_ui_promote_project(app, thread->project_id);
    mcode_ui_mark_dirty(app);
    if (ui) cui_request_redraw(ui);
    return true;
}

bool mcode_ui_send_prompt_ex(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                             const char *prompt, const char *const *images, int image_count) {
    return start_thread_turn(app, ui, thread, prompt, images, image_count, false, NULL);
}

struct mcode_provider_test_setup {
    mcode_thread_handle worker;
    mcode_mutex mutex;
    bool done;
    int count;
    char id[MCODE_ID_MAX];
    char project_dir[MCODE_PATH_MAX];
    char repo[MCODE_PATH_MAX];
    char commit[65];
    char error[256];
    mcode_git_worktree worktrees[MCODE_MAX_PROVIDER_TEST_RUNS];
};

static void remove_provider_test_worktrees(const mcode_provider_test_setup *setup) {
    for (int i = setup->count - 1; i >= 0; --i) {
        const mcode_git_worktree *wt = &setup->worktrees[i];
        if (!wt->path[0]) continue;
        if (!mcode_git_worktree_remove(setup->repo, wt->path, false, NULL, 0) ||
            !mcode_git_delete_branch(setup->repo, wt->branch, false, NULL, 0)) {
            app_log_warn("Could not fully remove test worktree at %s (%s)", wt->path, wt->branch);
        }
    }
    if (strcmp(setup->project_dir, setup->repo) != 0) {
        mcode_git_worktree worktrees[2];
        if (mcode_git_list_worktrees(setup->repo, worktrees, 2) == 1 && worktrees[0].is_bare) {
            const char *rel = setup->repo + strlen(setup->project_dir) + 1;
            mcode_file_delete(setup->project_dir, rel, NULL, 0);
        }
    }
}

static void *prepare_provider_test(void *arg) {
    mcode_provider_test_setup *setup = arg;
    if (mcode_git_prepare_test_repo(setup->project_dir, setup->id, setup->repo, sizeof setup->repo,
                                    setup->commit, sizeof setup->commit, setup->error, sizeof setup->error)) {
        for (int i = 0; i < setup->count; ++i) {
            mcode_git_worktree *wt = &setup->worktrees[i];
            char branch[MCODE_BRANCH_MAX];
            snprintf(branch, sizeof branch, "mcode/%s-%d", setup->id, i + 1);
            char error[192] = "";
            if (!mcode_git_worktree_add(setup->repo, setup->project_dir, branch, setup->commit,
                                        wt->path, sizeof wt->path, wt->branch, sizeof wt->branch,
                                        error, sizeof error)) {
                snprintf(setup->error, sizeof setup->error, "Could not prepare run %d. %s", i + 1, error);
                remove_provider_test_worktrees(setup);
                break;
            }
        }
    }
    mcode_mutex_lock(&setup->mutex);
    setup->done = true;
    mcode_mutex_unlock(&setup->mutex);
    return NULL;
}

void mcode_ui_start_provider_test(mcode_app *app, cui_ctx *ui, const mcode_project *proj) {
    if (app->provider_test_setup || !proj || app->provider_test_count < 2 ||
        mcode_ui_str_is_blank(app->provider_test_task)) return;
    app->provider_test_error[0] = '\0';
    mcode_cli_status clis;
    mcode_agent_detect_clis(app_chrome_settings(app->chrome), &clis);
    for (int i = 0; i < app->provider_test_count; ++i) {
        mcode_provider_test_run *run = &app->provider_test_runs[i];
        char model[APP_MODEL_NAME_MAX];
        trim_copy_arg(run->model, model, sizeof model);
        if (!model[0] || model[0] == '-') {
            snprintf(app->provider_test_error, sizeof app->provider_test_error,
                     "Choose a model for run %d.", i + 1);
            return;
        }
        if (!clis.available[run->agent]) {
            snprintf(app->provider_test_error, sizeof app->provider_test_error,
                     "%s CLI is unavailable. Check its path in Settings.", mcode_agent_label(run->agent));
            return;
        }
        snprintf(run->model, sizeof run->model, "%s", model);
    }

    mcode_provider_test_setup *setup = calloc(1, sizeof *setup);
    if (setup && mcode_mutex_init(&setup->mutex) == 0) {
        setup->count = app->provider_test_count;
        mcode_gen_id(setup->id, sizeof setup->id, "test");
        snprintf(setup->project_dir, sizeof setup->project_dir, "%s", proj->path);
        if (mcode_thread_create(&setup->worker, prepare_provider_test, setup)) {
            app->provider_test_setup = setup;
            cui_request_wakeup(ui, 0.05f);
            return;
        }
        mcode_mutex_destroy(&setup->mutex);
    }
    free(setup);
    snprintf(app->provider_test_error, sizeof app->provider_test_error, "Could not start worktree setup.");
}

static void launch_provider_test(mcode_app *app, cui_ctx *ui, mcode_provider_test_setup *setup) {
    mcode_project *proj = mcode_store_find_project(&app->store, app->provider_test_project_id);
    if (!proj || strcmp(proj->path, setup->project_dir) != 0) {
        snprintf(app->provider_test_error, sizeof app->provider_test_error, "The project folder changed during setup.");
        remove_provider_test_worktrees(setup);
        return;
    }
    const app_settings *s = app_chrome_settings(app->chrome);
    mcode_permission_mode perm = app_settings_effective_perm_mode(s);
    const mcode_thread *selected = mcode_store_selected_thread(&app->store);
    bool has_draft = selected && selected->is_draft &&
        (!mcode_ui_str_is_blank(mcode_str_cstr(&selected->composer_draft)) || selected->composer_images.count > 0);
    bool keep_workspace = has_draft || has_dirty_inspector_tabs(app);
    char previous_id[MCODE_ID_MAX];
    snprintf(previous_id, sizeof previous_id, "%s", app->store.selected_thread_id);
    int first = app->store.thread_count;
    for (int i = 0; i < setup->count; ++i) {
        const mcode_provider_test_run *run = &app->provider_test_runs[i];
        const mcode_git_worktree *wt = &setup->worktrees[i];
        char title[MCODE_NAME_MAX];
        if (i == 0) {
            const char *task = app->provider_test_task;
            while (isspace((unsigned char)*task)) ++task;
            size_t len = strcspn(task, "\r\n");
            size_t end = len < 56 ? len : 56;
            while (end > 0 && ((unsigned char)task[end] & 0xC0) == 0x80) --end;
            snprintf(title, sizeof title, "%.*s%s", (int)end, task, end < len ? "..." : "");
        } else {
            snprintf(title, sizeof title, "%s%s%s",
                     mcode_model_display_label(&app->models, (app_agent_kind)run->agent, run->model),
                     run->effort[0] ? " · " : "", mcode_effort_display_label(run->effort));
        }
        mcode_thread *t = mcode_store_add_thread(&app->store, proj, title, (app_agent_kind)run->agent,
                                                 run->model, perm == MCODE_PERM_FULL_ACCESS, wt->path, wt->branch);
        if (!t) {
            while (app->store.thread_count > first) {
                mcode_store_remove_thread(&app->store, app->store.threads[app->store.thread_count - 1].id);
            }
            snprintf(app->store.selected_thread_id, sizeof app->store.selected_thread_id, "%s", previous_id);
            snprintf(app->provider_test_error, sizeof app->provider_test_error, "Could not create test threads.");
            remove_provider_test_worktrees(setup);
            return;
        }
        snprintf(t->comparison_id, sizeof t->comparison_id, "%s", app->store.threads[first].id);
        t->perm_mode = perm;
        t->is_worktree = true;
        snprintf(t->worktree_base, sizeof t->worktree_base, "%s", setup->repo);
        snprintf(t->reasoning_effort, sizeof t->reasoning_effort, "%s", run->effort);
    }
    proj->collapsed = false;
    int started = 0;
    for (int i = 0; i < setup->count; ++i) {
        mcode_thread *t = &app->store.threads[first + i];
        if (start_thread_turn(app, ui, t, app->provider_test_task, NULL, 0, false, setup->commit)) {
            ++started;
        } else if (t->turn_count == 0) {
            mcode_thread_set_composer_draft(t, app->provider_test_task);
        }
    }
    if (keep_workspace) {
        snprintf(app->store.selected_thread_id, sizeof app->store.selected_thread_id, "%s", previous_id);
    } else {
        mcode_thread *t = &app->store.threads[first];
        snprintf(app->store.selected_thread_id, sizeof app->store.selected_thread_id, "%s", t->id);
        snprintf(app->store.selected_project_id, sizeof app->store.selected_project_id, "%s", t->project_id);
        nav_history_push(app, t->id);
        (void)sync_active_workspace(app, true, true, false);
        mcode_ui_refresh_workspace_git(app);
        mcode_ui_focus_composer(app, ui);
    }
    app->provider_test_open = false;
    mcode_ui_mark_dirty(app);
    char message[128];
    if (started == setup->count) {
        snprintf(message, sizeof message, "Started %d test runs.", started);
    } else {
        snprintf(message, sizeof message, "Started %d of %d test runs. Open the affected threads to retry.",
                 started, setup->count);
    }
    app_chrome_notify(app->chrome, ui, message, started == setup->count ? CUI_TONE_INFO : CUI_TONE_WARNING);
}

static void poll_provider_test(mcode_app *app, cui_ctx *ui) {
    mcode_provider_test_setup *setup = app->provider_test_setup;
    if (!setup || (app->unsaved_dialog_open && app->unsaved_action == MCODE_UNSAVED_QUIT)) return;
    mcode_mutex_lock(&setup->mutex);
    bool done = setup->done;
    mcode_mutex_unlock(&setup->mutex);
    if (!done) {
        cui_request_wakeup(ui, 0.05f);
        return;
    }
    mcode_thread_join(setup->worker);
    mcode_mutex_destroy(&setup->mutex);
    app->provider_test_setup = NULL;
    if (setup->error[0]) {
        snprintf(app->provider_test_error, sizeof app->provider_test_error, "%s", setup->error);
    } else {
        launch_provider_test(app, ui, setup);
    }
    free(setup);
    cui_request_redraw(ui);
}

static bool thread_uses_remote_queue_rpc(const mcode_app *app, const mcode_thread *thread) {
    return app && app->remote && thread && mcode_thread_is_remote(thread) &&
           !thread->is_draft && thread->remote_thread_id[0] &&
           mcode_remote_worker_supports_queue(app->remote, thread->remote_worker_id);
}

static void restore_composer_if_empty(mcode_thread *thread, const char *prompt,
                                      const char *const *images, int image_count) {
    if (!thread) return;
    if (!mcode_str_cstr(&thread->composer_draft)[0] && thread->composer_images.count == 0) {
        if (prompt && prompt[0]) {
            mcode_thread_set_composer_draft(thread, prompt);
        }
        if (images && image_count > 0) {
            mcode_image_list_append_from(&thread->composer_images, images, image_count);
        }
    }
}

void mcode_ui_queue_message_ex(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                               const char *prompt, const char *const *images, int image_count) {
    bool blank_text = mcode_ui_str_is_blank(prompt);
    bool has_imgs = (images && image_count > 0);
    if (!app || !thread || (blank_text && !has_imgs)) return;
    if (!prompt) prompt = "";
    bool running = mcode_thread_is_running(thread);
    if (!running && !thread->queue_paused && mcode_thread_queued_count(thread) == 0) {
        if (!mcode_ui_send_prompt_ex(app, ui, thread, prompt, images, image_count)) {
            restore_composer_if_empty(thread, prompt, images, image_count);
        }
        return;
    }
    if (mcode_thread_is_remote(thread) && !thread->is_draft && thread->remote_thread_id[0]) {
        const mcode_remote_worker *qw = app->remote
            ? mcode_remote_find_worker(app->remote, thread->remote_worker_id) : NULL;
        if (qw && !qw->online) {
            char msg[192];
            format_remote_offline_msg(app->remote, thread->remote_worker_id, msg, sizeof msg);
            if (ui) app_chrome_notify(app->chrome, ui, msg, CUI_TONE_DANGER);
            restore_composer_if_empty(thread, prompt, images, image_count);
            return;
        }
    }
    if (thread_uses_remote_queue_rpc(app, thread)) {
        char msg_id[MCODE_ID_MAX];
        mcode_gen_id(msg_id, sizeof msg_id, "qmsg");
        char req_id[32] = "";
        char rem_err[256] = "";
        if (!mcode_remote_queue_push(app->remote, thread, msg_id, prompt,
                                     images, image_count,
                                     req_id, sizeof req_id, rem_err, sizeof rem_err)) {
            if (ui) app_chrome_notify(app->chrome, ui,
                                      rem_err[0] ? rem_err : "Remote relay is not connected.",
                                      CUI_TONE_DANGER);
            restore_composer_if_empty(thread, prompt, images, image_count);
            return;
        }
        mcode_queued_msg *qm = mcode_thread_queue_push_ex(thread, prompt, images, image_count);
        if (qm) snprintf(qm->id, sizeof qm->id, "%s", msg_id);
        if (running) thread->queue_paused = false;
        thread->remote_queued_count = thread->queued_count;
        snprintf(thread->remote_pending_queue_req, sizeof thread->remote_pending_queue_req,
                 "%s", req_id);
        thread->updated_at = mcode_now_epoch();
        if (ui) cui_request_redraw(ui);
        return;
    }
    if (mcode_thread_queue_push_ex(thread, prompt, images, image_count)) {
        if (running) thread->queue_paused = false;
        thread->updated_at = mcode_now_epoch();
        if (mcode_thread_is_remote(thread)) {
            thread->remote_queued_count = thread->queued_count;
        } else {
            mcode_ui_mark_dirty(app);
        }
        if (ui) cui_request_redraw(ui);
    }
}

static bool steer_message_internal(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                                   const char *prompt, const char *const *images, int image_count,
                                   bool restore_composer_on_err) {
    bool blank_text = mcode_ui_str_is_blank(prompt);
    bool has_imgs = (images && image_count > 0);
    if (!app || !thread || (blank_text && !has_imgs)) return false;
    if (!prompt) prompt = "";
    if (!mcode_thread_is_running(thread)) {
        bool ok = mcode_ui_send_prompt_ex(app, ui, thread, prompt, images, image_count);
        if (!ok && restore_composer_on_err) {
            restore_composer_if_empty(thread, prompt, images, image_count);
        }
        return ok;
    }
    if (mcode_thread_is_remote(thread)) {
        if (thread->is_draft || !thread->remote_thread_id[0]) {
            if (!blank_text) {
                if (thread->steer_pending && thread->pending_steer.len > 0) {
                    mcode_str_append_cstr(&thread->pending_steer, "\n\n");
                    mcode_str_append_cstr(&thread->pending_steer, prompt);
                } else {
                    mcode_str_set(&thread->pending_steer, prompt);
                }
            }
            if (has_imgs) {
                if (!thread->steer_pending) mcode_image_list_clear(&thread->pending_steer_images);
                mcode_image_list_append_from(&thread->pending_steer_images, images, image_count);
            }
            thread->steer_pending = true;
            thread->queue_paused = false;
            snprintf(thread->status_text, sizeof thread->status_text, "Steering...");
            if (ui) cui_request_redraw(ui);
            return true;
        }
        if (thread->pending_question.active && thread->pending_question.is_async) {
            memset(&thread->pending_question, 0, sizeof thread->pending_question);
        }
        char rem_err[256] = "";
        char req_id[32] = "";
        if (!mcode_remote_steer_turn(app->remote, thread, prompt,
                                     images, image_count,
                                     req_id, sizeof req_id, rem_err, sizeof rem_err)) {
            if (ui) app_chrome_notify(app->chrome, ui,
                                      rem_err[0] ? rem_err : "Remote relay is not connected.",
                                      CUI_TONE_DANGER);
            if (restore_composer_on_err) {
                restore_composer_if_empty(thread, prompt, images, image_count);
            }
            return false;
        }
        mcode_remote_begin_optimistic_steer(thread, prompt, images, image_count, req_id);
        if (ui) cui_request_redraw(ui);
        return true;
    }
    if (thread->pending_question.active && thread->pending_question.is_async) {
        memset(&thread->pending_question, 0, sizeof thread->pending_question);
    }

    mcode_steer_result res = mcode_agent_steer(thread->active_run, thread, &app->commands,
                                               prompt, images, image_count);
    if (res == MCODE_STEER_INJECTED) {
        if (thread->turn_count > 0) {
            mcode_turn *cur_turn = &thread->turns[thread->turn_count - 1];
            mcode_turn_finish_reasoning(cur_turn);
            mcode_block *b = mcode_turn_add_block(cur_turn, MCODE_BLOCK_STEER);
            if (b) {
                mcode_str_set(&b->text, prompt);
                if (has_imgs) mcode_image_list_append_from(&b->images, images, image_count);
                thread->turns_dirty = true;
            }
        }
        snprintf(thread->status_text, sizeof thread->status_text, "Steering...");
        thread->queue_paused = false;
        thread->stop_requested = false;
        thread->scroll_to_bottom_frames = 3;
        thread->updated_at = mcode_now_epoch();
        mcode_ui_mark_dirty(app);
    } else if (res == MCODE_STEER_INTERRUPTING) {
        if (!blank_text) {
            if (thread->steer_pending && thread->pending_steer.len > 0) {
                mcode_str_append_cstr(&thread->pending_steer, "\n\n");
                mcode_str_append_cstr(&thread->pending_steer, prompt);
            } else {
                mcode_str_set(&thread->pending_steer, prompt);
            }
        }
        if (has_imgs) {
            if (!thread->steer_pending) mcode_image_list_clear(&thread->pending_steer_images);
            mcode_image_list_append_from(&thread->pending_steer_images, images, image_count);
        }
        thread->steer_pending = true;
        snprintf(thread->status_text, sizeof thread->status_text, "Steering — redirecting...");
        thread->queue_paused = false;
        thread->stop_requested = false;
        thread->scroll_to_bottom_frames = 2;
        thread->updated_at = mcode_now_epoch();
        mcode_ui_mark_dirty(app);
    } else {
        mcode_thread_queue_push_front_ex(thread, prompt, images, image_count);
        thread->queue_paused = false;
        mcode_ui_mark_dirty(app);
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "Could not steer active run; queued message next.",
                              CUI_TONE_WARNING);
        }
    }
    if (ui) cui_request_redraw(ui);
    return true;
}

bool mcode_ui_steer_message_ex(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                               const char *prompt, const char *const *images, int image_count) {
    return steer_message_internal(app, ui, thread, prompt, images, image_count, true);
}

void mcode_ui_steer_queued_item(mcode_app *app, cui_ctx *ui, mcode_thread *thread, int index) {
    if (!app || !thread || index < 0 || index >= thread->queued_count) return;
    char msg_id[MCODE_ID_MAX];
    snprintf(msg_id, sizeof msg_id, "%s", thread->queued_msgs[index].id);
    char *copy = strdup(mcode_str_cstr(&thread->queued_msgs[index].text));
    if (!copy) return;
    mcode_image_list imgs;
    mcode_image_list_init(&imgs);
    mcode_image_list_copy(&imgs, &thread->queued_msgs[index].images);

    if (thread_uses_remote_queue_rpc(app, thread)) {
        char req_id[32] = "";
        char rem_err[256] = "";
        if (!mcode_remote_queue_action(app->remote, thread, "steer", msg_id, 0, false,
                                       req_id, sizeof req_id, rem_err, sizeof rem_err)) {
            if (ui) app_chrome_notify(app->chrome, ui,
                                      rem_err[0] ? rem_err : "Remote relay is not connected.",
                                      CUI_TONE_DANGER);
            mcode_image_list_free(&imgs);
            free(copy);
            return;
        }
        mcode_thread_queue_remove(thread, index);
        thread->remote_queued_count = thread->queued_count;
        snprintf(thread->remote_pending_queue_req, sizeof thread->remote_pending_queue_req,
                 "%s", req_id);
        if (mcode_thread_is_running(thread)) {
            mcode_remote_begin_optimistic_steer(thread, copy,
                                                (const char *const *)imgs.items, imgs.count, req_id);
        } else {
            mcode_remote_begin_optimistic_turn(thread, copy,
                                               (const char *const *)imgs.items, imgs.count, req_id);
        }
        if (ui) cui_request_redraw(ui);
        mcode_image_list_free(&imgs);
        free(copy);
        return;
    }

    mcode_thread_queue_remove(thread, index);
    if (mcode_thread_is_remote(thread)) {
        thread->remote_queued_count = thread->queued_count;
    } else {
        mcode_ui_mark_dirty(app);
    }
    bool ok = false;
    if (mcode_thread_is_running(thread)) {
        ok = steer_message_internal(app, ui, thread, copy,
                                    (const char *const *)imgs.items, imgs.count, false);
    } else {
        ok = mcode_ui_send_prompt_ex(app, ui, thread, copy,
                                     (const char *const *)imgs.items, imgs.count);
    }
    if (!ok) {
        mcode_queued_msg *restored = mcode_thread_queue_push_front_ex(
            thread, copy, (const char *const *)imgs.items, imgs.count);
        if (restored && msg_id[0]) snprintf(restored->id, sizeof restored->id, "%s", msg_id);
        if (mcode_thread_is_remote(thread)) thread->remote_queued_count = thread->queued_count;
        else mcode_ui_mark_dirty(app);
    }
    if (ui) cui_request_redraw(ui);
    mcode_image_list_free(&imgs);
    free(copy);
}

void mcode_ui_send_next_queued(mcode_app *app, cui_ctx *ui, mcode_thread *thread) {
    if (!app || !thread || mcode_thread_is_running(thread) ||
        mcode_thread_queued_count(thread) <= 0) return;

    if (thread_uses_remote_queue_rpc(app, thread)) {
        char req_id[32] = "";
        char rem_err[256] = "";
        if (!mcode_remote_queue_action(app->remote, thread, "send_next", NULL, 0, false,
                                       req_id, sizeof req_id, rem_err, sizeof rem_err)) {
            if (ui) app_chrome_notify(app->chrome, ui,
                                      rem_err[0] ? rem_err : "Remote relay is not connected.",
                                      CUI_TONE_DANGER);
            return;
        }
        snprintf(thread->remote_pending_queue_req, sizeof thread->remote_pending_queue_req,
                 "%s", req_id);
        if (thread->queued_count > 0) {
            mcode_str next;
            mcode_image_list next_imgs;
            mcode_str_init(&next);
            mcode_image_list_init(&next_imgs);
            if (mcode_thread_queue_pop_front_ex(thread, &next, &next_imgs)) {
                thread->remote_queued_count = thread->queued_count;
                mcode_remote_begin_optimistic_turn(thread, mcode_str_cstr(&next),
                                                   (const char *const *)next_imgs.items,
                                                   next_imgs.count, req_id);
            }
            mcode_str_free(&next);
            mcode_image_list_free(&next_imgs);
        } else {
            if (thread->remote_queued_count > 0) thread->remote_queued_count--;
            thread->remote_running = true;
            thread->queue_paused = false;
            snprintf(thread->remote_pending_turn_req, sizeof thread->remote_pending_turn_req,
                     "%s", req_id);
            thread->remote_pending_base_turns = mcode_thread_turn_count(thread);
        }
        if (ui) cui_request_redraw(ui);
        return;
    }

    if (thread->queued_count <= 0) return;
    mcode_str next;
    mcode_image_list next_imgs;
    mcode_str_init(&next);
    mcode_image_list_init(&next_imgs);
    if (mcode_thread_queue_pop_front_ex(thread, &next, &next_imgs) &&
        (!mcode_ui_str_is_blank(mcode_str_cstr(&next)) || next_imgs.count > 0)) {
        if (!start_thread_turn(app, ui, thread, mcode_str_cstr(&next),
                               (const char *const *)next_imgs.items, next_imgs.count, false, NULL)) {
            /* Put it back at the front if the CLI failed to launch */
            mcode_thread_queue_push_front_ex(thread, mcode_str_cstr(&next),
                                             (const char *const *)next_imgs.items, next_imgs.count);
            thread->queue_paused = true;
        }
    }
    mcode_str_free(&next);
    mcode_image_list_free(&next_imgs);
    if (mcode_thread_is_remote(thread)) {
        thread->remote_queued_count = thread->queued_count;
        if (ui) cui_request_redraw(ui);
    } else {
        mcode_ui_mark_dirty(app);
    }
}

void mcode_ui_clear_queue(mcode_app *app, cui_ctx *ui, mcode_thread *thread) {
    if (!app || !thread || mcode_thread_queued_count(thread) <= 0) return;
    if (thread_uses_remote_queue_rpc(app, thread)) {
        char req_id[32] = "";
        char rem_err[256] = "";
        if (!mcode_remote_queue_action(app->remote, thread, "clear", NULL, 0, false,
                                       req_id, sizeof req_id, rem_err, sizeof rem_err)) {
            if (ui) app_chrome_notify(app->chrome, ui,
                                      rem_err[0] ? rem_err : "Remote relay is not connected.",
                                      CUI_TONE_DANGER);
            return;
        }
        snprintf(thread->remote_pending_queue_req, sizeof thread->remote_pending_queue_req,
                 "%s", req_id);
    }
    mcode_thread_queue_clear(thread);
    thread->queue_paused = false;
    thread->remote_queued_count = 0;
    if (!mcode_thread_is_remote(thread)) mcode_ui_mark_dirty(app);
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_remove_queued_item(mcode_app *app, cui_ctx *ui, mcode_thread *thread, int index) {
    if (!app || !thread || index < 0 || index >= thread->queued_count) return;
    if (thread_uses_remote_queue_rpc(app, thread)) {
        char req_id[32] = "";
        char rem_err[256] = "";
        if (!mcode_remote_queue_action(app->remote, thread, "remove",
                                       thread->queued_msgs[index].id, 0, false,
                                       req_id, sizeof req_id, rem_err, sizeof rem_err)) {
            if (ui) app_chrome_notify(app->chrome, ui,
                                      rem_err[0] ? rem_err : "Remote relay is not connected.",
                                      CUI_TONE_DANGER);
            return;
        }
        snprintf(thread->remote_pending_queue_req, sizeof thread->remote_pending_queue_req,
                 "%s", req_id);
    }
    mcode_thread_queue_remove(thread, index);
    if (thread->queued_count == 0) thread->queue_paused = false;
    if (mcode_thread_is_remote(thread)) thread->remote_queued_count = thread->queued_count;
    else mcode_ui_mark_dirty(app);
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_move_queued_item(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                               int from_idx, int to_idx) {
    if (!app || !thread || from_idx < 0 || from_idx >= thread->queued_count ||
        to_idx < 0 || to_idx >= thread->queued_count || from_idx == to_idx) return;
    if (thread_uses_remote_queue_rpc(app, thread)) {
        char req_id[32] = "";
        char rem_err[256] = "";
        if (!mcode_remote_queue_action(app->remote, thread, "move",
                                       thread->queued_msgs[from_idx].id, to_idx - from_idx, false,
                                       req_id, sizeof req_id, rem_err, sizeof rem_err)) {
            if (ui) app_chrome_notify(app->chrome, ui,
                                      rem_err[0] ? rem_err : "Remote relay is not connected.",
                                      CUI_TONE_DANGER);
            return;
        }
        snprintf(thread->remote_pending_queue_req, sizeof thread->remote_pending_queue_req,
                 "%s", req_id);
    }
    mcode_thread_queue_move(thread, from_idx, to_idx);
    if (!mcode_thread_is_remote(thread)) mcode_ui_mark_dirty(app);
    if (ui) cui_request_redraw(ui);
}

bool mcode_ui_edit_queued_item(mcode_app *app, cui_ctx *ui, mcode_thread *thread, int index) {
    if (!app || !thread || index < 0 || index >= thread->queued_count) return false;
    char msg_id[MCODE_ID_MAX];
    snprintf(msg_id, sizeof msg_id, "%s", thread->queued_msgs[index].id);
    char *pulled = strdup(mcode_str_cstr(&thread->queued_msgs[index].text));
    if (!pulled) return false;
    mcode_image_list pulled_imgs;
    mcode_image_list_init(&pulled_imgs);
    mcode_image_list_copy(&pulled_imgs, &thread->queued_msgs[index].images);

    const char *cur_draft = mcode_str_cstr(&thread->composer_draft);
    bool has_draft = !mcode_ui_str_is_blank(cur_draft) ||
                     thread->composer_images.count > 0;
    if (thread_uses_remote_queue_rpc(app, thread)) {
        char req_id[32] = "";
        char rem_err[256] = "";
        bool ok = has_draft
            ? mcode_remote_queue_replace(app->remote, thread, msg_id,
                                         cur_draft,
                                         (const char *const *)thread->composer_images.items,
                                         thread->composer_images.count,
                                         req_id, sizeof req_id, rem_err, sizeof rem_err)
            : mcode_remote_queue_action(app->remote, thread, "remove", msg_id, 0, false,
                                        req_id, sizeof req_id, rem_err, sizeof rem_err);
        if (!ok) {
            if (ui) app_chrome_notify(app->chrome, ui,
                                      rem_err[0] ? rem_err : "Remote relay is not connected.",
                                      CUI_TONE_DANGER);
            mcode_image_list_free(&pulled_imgs);
            free(pulled);
            return false;
        }
        snprintf(thread->remote_pending_queue_req, sizeof thread->remote_pending_queue_req,
                 "%s", req_id);
    }

    if (has_draft) {
        /* Swap current draft and images into this queue slot so nothing is lost. */
        mcode_str_set(&thread->queued_msgs[index].text, cur_draft);
        mcode_image_list_copy(&thread->queued_msgs[index].images, &thread->composer_images);
    } else {
        mcode_thread_queue_remove(thread, index);
        if (thread->queued_count == 0) thread->queue_paused = false;
    }
    mcode_thread_set_composer_draft(thread, pulled);
    mcode_image_list_copy(&thread->composer_images, &pulled_imgs);
    free(pulled);
    mcode_image_list_free(&pulled_imgs);
    if (mcode_thread_is_remote(thread)) thread->remote_queued_count = thread->queued_count;
    else mcode_ui_mark_dirty(app);
    if (ui) cui_request_redraw(ui);
    return true;
}

void mcode_ui_cancel_pending_steer(mcode_app *app, cui_ctx *ui, mcode_thread *thread) {
    if (!app || !thread || !thread->steer_pending) return;
    bool requeue = (mcode_str_cstr(&thread->composer_draft)[0] != '\0' || thread->composer_images.count > 0);
    if (thread_uses_remote_queue_rpc(app, thread)) {
        char req_id[32] = "";
        char rem_err[256] = "";
        if (!mcode_remote_queue_action(app->remote, thread, "cancel_steer", NULL, 0, requeue,
                                       req_id, sizeof req_id, rem_err, sizeof rem_err)) {
            if (ui) app_chrome_notify(app->chrome, ui,
                                      rem_err[0] ? rem_err : "Remote relay is not connected.",
                                      CUI_TONE_DANGER);
            return;
        }
        snprintf(thread->remote_pending_queue_req, sizeof thread->remote_pending_queue_req,
                 "%s", req_id);
    }
    if (thread->pending_steer.len > 0 || thread->pending_steer_images.count > 0) {
        if (!requeue) {
            mcode_thread_set_composer_draft(thread, mcode_str_cstr(&thread->pending_steer));
            mcode_image_list_copy(&thread->composer_images, &thread->pending_steer_images);
        } else {
            mcode_thread_queue_push_front_ex(thread, mcode_str_cstr(&thread->pending_steer),
                                             (const char *const *)thread->pending_steer_images.items,
                                             thread->pending_steer_images.count);
        }
    }
    thread->steer_pending = false;
    mcode_str_clear(&thread->pending_steer);
    mcode_image_list_clear(&thread->pending_steer_images);
    if (mcode_thread_is_remote(thread)) thread->remote_queued_count = thread->queued_count;
    else mcode_ui_mark_dirty(app);
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_stop_thread(mcode_app *app, cui_ctx *ui, mcode_thread *thread) {
    if (!thread || !mcode_thread_is_running(thread)) return;
    if (mcode_thread_is_remote(thread)) {
        if (thread->is_draft || !thread->remote_thread_id[0]) {
            if (thread->queued_count > 0) thread->queue_paused = true;
            return;
        }
        if (!mcode_remote_stop_turn(app->remote, thread)) {
            char msg[192];
            format_remote_offline_msg(app->remote, thread->remote_worker_id, msg, sizeof msg);
            if (ui) app_chrome_notify(app->chrome, ui, msg, CUI_TONE_DANGER);
            return;
        }
        thread->stop_requested = true;
        if (thread->steer_pending) {
            if (thread->pending_steer.len > 0 || thread->pending_steer_images.count > 0) {
                mcode_thread_queue_push_front_ex(
                    thread, mcode_str_cstr(&thread->pending_steer),
                    (const char *const *)thread->pending_steer_images.items,
                    thread->pending_steer_images.count);
            }
            thread->steer_pending = false;
            mcode_str_clear(&thread->pending_steer);
            mcode_image_list_clear(&thread->pending_steer_images);
        }
        if (thread->queued_count > 0) {
            thread->queue_paused = true;
            thread->remote_queued_count = thread->queued_count;
        }
        snprintf(thread->status_text, sizeof thread->status_text, "Stopping...");
        if (ui) app_chrome_notify(app->chrome, ui, "Stopping remote agent turn...", CUI_TONE_INFO);
        return;
    }
    thread->stop_requested = true;
    if (thread->steer_pending) {
        if (thread->pending_steer.len > 0 || thread->pending_steer_images.count > 0) {
            mcode_thread_queue_push_front_ex(thread, mcode_str_cstr(&thread->pending_steer),
                                             (const char *const *)thread->pending_steer_images.items,
                                             thread->pending_steer_images.count);
        }
        thread->steer_pending = false;
        mcode_str_clear(&thread->pending_steer);
        mcode_image_list_clear(&thread->pending_steer_images);
    }
    if (thread->queued_count > 0) {
        thread->queue_paused = true;
        mcode_ui_mark_dirty(app);
    }
    mcode_agent_stop(thread->active_run);
    snprintf(thread->status_text, sizeof thread->status_text, "Stopping...");
    if (ui) app_chrome_notify(app->chrome, ui, "Stopping agent turn...", CUI_TONE_INFO);
}

static bool delete_thread(mcode_store *store, mcode_thread *t) {
    if (t->active_run) {
        mcode_agent_destroy(t->active_run);
        t->active_run = NULL;
    }
    if (t->title_run) {
        mcode_agent_title_destroy(t->title_run);
        t->title_run = NULL;
    }
    bool wt_removed = false;
    if (!t->comparison_id[0] && t->is_worktree && t->worktree_base[0] && t->workdir[0] &&
        strcmp(t->worktree_base, t->workdir) != 0) {
        char werr[256] = "";
        wt_removed = mcode_git_worktree_remove(t->worktree_base, t->workdir, false, werr, sizeof werr);
    }
    mcode_store_remove_thread(store, t->id);
    return wt_removed;
}

void mcode_ui_delete_thread(mcode_app *app, cui_ctx *ui, const char *thread_id) {
    if (!app || !thread_id) return;
    mcode_thread *t = mcode_store_find_thread(&app->store, thread_id);
    if (!t) return;
    if (mcode_thread_is_remote(t)) {
        if (t->is_draft || !t->remote_thread_id[0]) {
            mcode_store_remove_thread(&app->store, t->id);
            return;
        }
        char wid[MCODE_ID_MAX], rtid[MCODE_ID_MAX];
        snprintf(wid, sizeof wid, "%s", t->remote_worker_id);
        snprintf(rtid, sizeof rtid, "%s", t->remote_thread_id);
        if (mcode_remote_delete_thread(app->remote, wid, rtid)) {
            if (ui) app_chrome_notify(app->chrome, ui, "Remote thread deleted.", CUI_TONE_INFO);
        } else if (ui) {
            char msg[192];
            format_remote_offline_msg(app->remote, wid, msg, sizeof msg);
            app_chrome_notify(app->chrome, ui, msg, CUI_TONE_DANGER);
        }
        return;
    }
    char comparison_id[MCODE_ID_MAX];
    snprintf(comparison_id, sizeof comparison_id, "%s", t->comparison_id);
    bool was_worktree = t->is_worktree;
    char deleted_wt_dir[MCODE_PATH_MAX] = "";
    if (was_worktree && t->workdir[0]) {
        snprintf(deleted_wt_dir, sizeof deleted_wt_dir, "%s", t->workdir);
    }
    const mcode_thread *selected = mcode_store_selected_thread(&app->store);
    bool was_selected = (t == selected);
    bool wt_removed = false;
    if (comparison_id[0]) {
        was_selected = selected && strcmp(selected->comparison_id, comparison_id) == 0;
        if (!mcode_store_load_comparison_runs(&app->store, comparison_id)) {
            if (ui) app_chrome_notify(app->chrome, ui, "Could not load test runs.", CUI_TONE_DANGER);
            return;
        }
        for (int i = app->store.thread_count - 1; i >= 0; --i) {
            mcode_thread *run = &app->store.threads[i];
            if (strcmp(run->comparison_id, comparison_id) == 0) {
                if (run->is_worktree && run->workdir[0]) {
                    discard_workspace_by_workdir(app, run->workdir, "", "");
                }
                delete_thread(&app->store, run);
            }
        }
    } else {
        if (was_worktree && deleted_wt_dir[0]) {
            discard_workspace_by_workdir(app, deleted_wt_dir, "", "");
        }
        wt_removed = delete_thread(&app->store, t);
    }
    if (was_selected) {
        (void)sync_active_workspace(app, false, false, false);
        mcode_ui_refresh_workspace_git(app);
    } else {
        mcode_thread *next = mcode_store_selected_thread(&app->store);
        if (next) mcode_ui_refresh_thread_diff(next);
    }
    mcode_ui_mark_dirty(app);
    if (ui) {
        app_chrome_notify(app->chrome, ui,
                          comparison_id[0] ? "Test removed from Mcode." :
                          wt_removed ? "Thread and clean worktree deleted." : "Thread deleted.",
                          CUI_TONE_INFO);
    }
}

static bool mcode_on_close_request(void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return true;
    bool has_dirty = has_any_dirty_inspector_tabs(app);
    bool has_running = false;
    for (int i = 0; i < app->store.thread_count; ++i) {
        if (app->store.threads[i].active_run) {
            has_running = true;
            break;
        }
    }
    if (!has_dirty && !has_running) return true;
    app->unsaved_action = MCODE_UNSAVED_QUIT;
    app->unsaved_tab_id = 0;
    app->unsaved_dialog_open = true;
    return false;
}

static bool mcode_draw_settings_text_gen_picker(cui_ctx *ui, app_settings *settings, void *user) {
    return mcode_ui_draw_text_gen_picker((mcode_app *)user, ui, settings);
}

typedef struct mcode_skill_scan {
    mcode_thread_handle worker;
    mcode_mutex mutex;
    bool done, stale;
    int source, count;
    char root[MCODE_PATH_MAX], home[MCODE_PATH_MAX];
    mcode_provider_cmd items[MCODE_MAX_PROVIDER_COMMANDS];
} mcode_skill_scan;

static void *scan_local_skills(void *arg) {
    mcode_skill_scan *scan = arg;
    scan->count = mcode_agent_list_local_skills(scan->source, scan->root, scan->home,
                                                scan->items, MCODE_MAX_PROVIDER_COMMANDS);
    mcode_mutex_lock(&scan->mutex);
    scan->done = true;
    mcode_mutex_unlock(&scan->mutex);
    return NULL;
}

static mcode_skill_scan *start_skill_scan(int source, const char *root) {
    mcode_skill_scan *scan = calloc(1, sizeof *scan);
    if (!scan) return NULL;
    scan->source = source;
    snprintf(scan->root, sizeof scan->root, "%s", root);
    const char *home = mcode_home_dir();
    if (home && strlen(home) < sizeof scan->home) strcpy(scan->home, home);
    if (mcode_mutex_init(&scan->mutex) == 0) {
        if (mcode_thread_create(&scan->worker, scan_local_skills, scan)) return scan;
        mcode_mutex_destroy(&scan->mutex);
    }
    free(scan);
    return NULL;
}

static bool skill_scan_done(mcode_skill_scan *scan) {
    mcode_mutex_lock(&scan->mutex);
    bool done = scan->done;
    mcode_mutex_unlock(&scan->mutex);
    return done;
}

static void free_skill_scan(mcode_app *app) {
    mcode_skill_scan *scan = app->skill_scan;
    if (!scan) return;
    mcode_thread_join(scan->worker);
    mcode_mutex_destroy(&scan->mutex);
    free(scan);
    app->skill_scan = NULL;
}

static bool draw_skill_list(cui_ctx *ui, mcode_app *app, const char *root) {
    static const char *const tabs[MCODE_SKILLS_COUNT] = { "Shared", "Codex", "Claude", "Gemini" };
    cui_column(ui, .width = CUI_FILL, .max_width = 360) {
        if (cui_tabs(ui, "skill-source", tabs, MCODE_SKILLS_COUNT, &app->skill_tab,
                     .variant = CUI_TABS_PILL, .full_width = cui_viewport_size(ui).x >= 600, .font_size = 13)) {
            cui_scroll_to(ui, "skill-list", 0);
        }
    }

    if (cui_search(ui, "skill-filter", app->skill_filter, sizeof app->skill_filter,
                   .placeholder = "Filter skills…", .width = CUI_FILL) & CUI_CHANGED) {
        cui_scroll_to(ui, "skill-list", 0);
    }
    const mcode_provider_cmd *items = NULL;
    int count = 0;
    bool loading = false;
    bool live = app->skill_tab == MCODE_SKILLS_CODEX && app->cli_status.available[APP_AGENT_CODEX];
    if (live) {
        mcode_command_catalog *cat = &app->commands;
        if (app->chrome->settings_open && !app->chrome->env_screenshot_mode)
            mcode_command_catalog_ensure(cat, &app->cli_status, APP_AGENT_CODEX, root);
        loading = cat->loading[APP_AGENT_CODEX];
        if (!loading && !cat->loaded[APP_AGENT_CODEX]) {
            cui_secondary(ui, "Couldn’t load Codex skills.");
            return false;
        }
        items = cat->items[APP_AGENT_CODEX];
        count = cat->count[APP_AGENT_CODEX];
    } else {
        mcode_skill_scan *scan = app->skill_scan;
        loading = scan && !skill_scan_done(scan);
        if (scan && !loading &&
            (scan->stale || scan->source != app->skill_tab || strcmp(scan->root, root))) {
            free_skill_scan(app);
            scan = NULL;
        }
        if (!scan) {
            if (!app->chrome->settings_open) return false;
            app->skill_scan = start_skill_scan(app->skill_tab, root);
            if (!app->skill_scan) {
                cui_secondary(ui, "Couldn’t load skills.");
                return false;
            }
            loading = true;
        } else if (!loading) {
            items = scan->items;
            count = scan->count;
        }
    }
    if (loading) {
        cui_spinner(ui, 16);
        cui_request_wakeup(ui, 0.05f);
        return false;
    }
    bool target_visible = false;
    cui_column(ui, .id = "skill-list", .width = CUI_FILL, .height = CUI_FILL,
               .scroll_y = true, .pad_right = 14, .gap = 12) {
        bool found = false;
        for (int i = 0; i < count; ++i) {
            const mcode_provider_cmd *skill = &items[i];
            if (!skill->skill_path[0]) continue;
            if (live && mcode_agent_is_local_skill(MCODE_SKILLS_SHARED, root, skill->skill_path)) continue;
            if (!mcode_ui_contains_icase(skill->cmd, app->skill_filter) &&
                !mcode_ui_contains_icase(skill->desc, app->skill_filter)) continue;
            if (found) cui_separator(ui);
            found = true;
            cui_column(ui, .id = skill->cmd, .width = CUI_FILL, .gap = 4) {
                cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER) {
                    cui_text(ui, app->skill_tab == MCODE_SKILLS_GEMINI || app->skill_tab == MCODE_SKILLS_SHARED
                                 ? skill->cmd + 1 : skill->cmd, .font = CUI_FONT_MEDIUM, .width = CUI_FILL);
                    if (mcode_agent_is_local_skill(app->skill_tab, root, skill->skill_path)) {
                        cui_push_id(ui, skill->skill_path);
                        if (cui_icon_button(ui, CUI_ICON_TRASH_2, .size = CUI_SIZE_SM)) {
                            strcpy(app->skill_delete_path, skill->skill_path);
                            app->skill_delete_open = true;
                        }
                        cui_tooltip(ui, "Delete skill");
                        cui_pop_id(ui);
                        if (!strcmp(app->skill_delete_path, skill->skill_path)) target_visible = true;
                    }
                }
                if (skill->desc[0]) cui_secondary(ui, skill->desc);
                cui_text(ui, skill->skill_path, .size = 12, .color = CUI_COLOR_TEXT_MUTED,
                         .nowrap = true, .width = CUI_FILL);
            }
        }
        if (!found) cui_secondary(ui, app->skill_filter[0] ? "No skills match your filter."
                                      : live ? "No enabled Codex-specific skills found." : "No skills found.");
    }
    return target_visible;
}

static void mcode_draw_settings_skills(cui_ctx *ui, void *user) {
    mcode_app *app = user;
    const char *root;
    resolve_active_project_root(app, &root, NULL);
    if (!root) root = "";
    if (!draw_skill_list(ui, app, root) || !app->chrome->settings_open) app->skill_delete_open = false;
    cui_dialog(ui, "Delete skill?", &app->skill_delete_open, .width = 460) {
        cui_secondary(ui, "This permanently deletes the skill folder and all its files for every provider that uses it.");
        char folder[MCODE_PATH_MAX];
        int folder_len = (int)strlen(app->skill_delete_path) - (int)strlen("/SKILL.md");
        snprintf(folder, sizeof folder, "%.*s", folder_len, app->skill_delete_path);
        cui_column(ui, .width = CUI_FILL, .max_height = 100, .scroll_y = true) {
            cui_text(ui, folder, .width = CUI_FILL, .size = 13);
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "Cancel")) app->skill_delete_open = false;
            if (cui_button(ui, "Delete skill", .variant = CUI_BUTTON_DANGER, .icon = CUI_ICON_TRASH_2)
                && app->skill_delete_open) {
                char err[256];
                if (mcode_agent_delete_skill(app->skill_tab, root, app->skill_delete_path, err, sizeof err)) {
                    mcode_command_catalog_forget_skill(&app->commands, app->skill_tab, app->skill_delete_path);
                    app_chrome_notify(app->chrome, ui, "Skill deleted.", CUI_TONE_SUCCESS);
                } else {
                    app_chrome_notify(app->chrome, ui, err, CUI_TONE_DANGER);
                }
                if (app->skill_scan) app->skill_scan->stale = true;
                app->skill_delete_open = false;
                cui_request_redraw(ui);
            }
        }
    }
}

static void mcode_draw_settings_cli_install_action(cui_ctx *ui, app_agent_kind agent, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app || agent < 0 || agent >= APP_AGENT_COUNT) return;
    if (app->cli_status.available[agent]) return;
    mcode_ui_draw_cli_install_button(app, ui, agent, false, CUI_SIZE_MD, CUI_BUTTON_OUTLINE);
}

void mcode_app_init(mcode_app *app, app_chrome *chrome) {
    if (!app) return;
    memset(app, 0, sizeof *app);
    app->chrome = chrome;
    if (chrome) {
        app_chrome_set_close_guard(chrome, mcode_on_close_request, app);
        app_chrome_set_settings_views(chrome, mcode_draw_settings_text_gen_picker,
                                      mcode_draw_settings_skills, app);
        app_chrome_set_remote_view(chrome, mcode_ui_draw_remote_settings, app);
        app_chrome_set_cli_install_action(chrome, mcode_draw_settings_cli_install_action, app);
    }
    mcode_store_init(&app->store);
    mcode_file_tree_init(&app->file_tree);
    app->git_selected_idx = -1;
    app->active_tab = -1;
    app->active_term = -1;
    app->project_search_selected = -1;
    app->staged_expanded = true;
    if (chrome) app->last_focus_generation = chrome->focus_generation;
    app->last_focus_refresh_at = mcode_now_mono();
    app->last_fs_refresh_at = app->last_focus_refresh_at;
    mcode_mutex_init(&app->clone_mu);
    mcode_mutex_init(&app->fs_watch_mu);
    if (chrome) {
        trim_copy_arg(chrome->settings.mcode.github_token,
                      app->github_token_applied, sizeof app->github_token_applied);
        mcode_git_set_github_token(app->github_token_applied);
        if (!app->github_token_applied[0]) {
            app->github_state = MCODE_GITHUB_NO_TOKEN;
        }
    }

    char dir[MCODE_PATH_MAX] = "";
    if (chrome && app_settings_dir(dir, sizeof dir, chrome->cli.settings_path, true)) {
        snprintf(app->state_path, sizeof app->state_path, "%s/mcode.db", dir);
        if (mcode_store_load(&app->store, app->state_path)) {
            mcode_thread *sel = mcode_store_selected_thread(&app->store);
            if (sel) {
                nav_history_push(app, sel->id);
            }
            mcode_ui_refresh_workspace_git(app);
        }
        if (!(chrome && chrome->env_screenshot_mode)) {
            mcode_ui_images_prune_cache(app);
        }
    }

    app->last_state_save_mono = mcode_now_mono();
    mcode_agent_detect_clis(chrome ? app_chrome_settings(chrome) : NULL, &app->cli_status);
    app->cli_checked_at = mcode_now_mono();
    app->detected_editor = mcode_editor_detect();
    mcode_cli_updates_init(&app->cli_updates);
    mcode_model_catalog_init(&app->models);
    if (!(chrome && chrome->env_screenshot_mode)) {
        mcode_model_catalog_refresh(&app->models, &app->cli_status);
    }
    mcode_command_catalog_init(&app->commands);
    app->skill_tab = MCODE_SKILLS_CODEX;
    mcode_usage_tracker_init(&app->usage);
    app->usage_tab = 0;
    app->usage_scope = 2; /* All */
    if (!(chrome && chrome->env_screenshot_mode)) {
        app->one_shot_pool = mcode_one_shot_pool_create();
        mcode_usage_tracker_refresh(&app->usage, &app->cli_status);
        app->usage_checked_at = mcode_now_mono();
        mcode_cli_updates_check_all(&app->cli_updates, &app->cli_status, false);
        app->cli_updates_checked_at = mcode_now_mono();
    }
    if (app->store.project_count == 0) {
        mcode_ui_refresh_discovered_repos(app);
    }
    app->remote = mcode_remote_create();
    if (chrome && !(chrome->env_screenshot_mode)) {
        const app_settings *rs = app_chrome_settings(chrome);
        if (rs) {
            mcode_remote_configure(app->remote, rs->mcode.remote_enabled,
                                   rs->mcode.remote_relay_url, rs->mcode.remote_relay_key);
        }
    }
}

void mcode_app_shutdown(mcode_app *app) {
    if (!app) return;
    if (app->fs_watch) {
        app_fs_watch_stop(app->fs_watch);
        app->fs_watch = NULL;
        app->fs_watch_root[0] = '\0';
    }
    app_platform_set_keep_awake(false, NULL);
    if (app->chrome) {
        app_chrome_set_close_guard(app->chrome, NULL, NULL);
        app_chrome_set_settings_views(app->chrome, NULL, NULL, NULL);
        app_chrome_set_remote_view(app->chrome, NULL, NULL);
        app_chrome_set_cli_install_action(app->chrome, NULL, NULL);
    }
    if (app->remote) {
        app->remote_config_dirty = false;
        mcode_ui_flush_dirty_remote_projects(app, NULL);
        /* Capture live worker collapse state before tearing down the remote client. */
        int wcount = mcode_remote_worker_count(app->remote);
        for (int i = 0; i < wcount; ++i) {
            const mcode_remote_worker *w = mcode_remote_worker_at(app->remote, i);
            if (w && w->id[0]) {
                (void)mcode_store_set_remote_worker_collapsed(&app->store, w->id, w->collapsed);
            }
        }
        /* Close remote PTYs while the relay connection is still alive so workers do not leak idle shells. */
        for (int i = 0; i < app->term_count; ++i) {
            mcode_term_tab *tab = &app->terms[i];
            if (tab->is_remote && tab->remote_term_id[0]) {
                (void)mcode_remote_term_close(app->remote, tab->remote.worker_id, tab->remote_term_id);
                tab->remote_term_id[0] = '\0';
            }
        }
        mcode_remote_destroy(app->remote);
        app->remote = NULL;
    }

    /* Flush the native window close immediately so the window vanishes on screen
     * before background subprocess teardown runs. */
    app_platform_flush_window_close();

    /* Signal all background subprocesses in parallel first so they exit concurrently
     * instead of paying sequential per-process wait timeouts. */
    double shutdown_start = mcode_now_mono();
    mcode_usage_tracker_begin_shutdown(&app->usage);
    mcode_model_catalog_begin_shutdown(&app->models);
    mcode_command_catalog_begin_shutdown(&app->commands);
    mcode_cli_updates_begin_shutdown(&app->cli_updates);
    mcode_ui_android_begin_shutdown(app);
    mcode_ui_ios_begin_shutdown(app);
    mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_NONE);
    mcode_ui_images_shutdown(app);
    mcode_ui_file_icons_reset();
    if (app->clone_proc) {
        mcode_proc_stop(app->clone_proc);
    }
    if (app->github_fetch) {
        mcode_mutex_lock(&app->github_fetch->mu);
        app->github_fetch->cancel_requested = true;
        mcode_mutex_unlock(&app->github_fetch->mu);
    }
    if (app->git_op) {
        mcode_git_op_stop(app->git_op);
    }
    if (app->commit_gen_run) {
        mcode_agent_commit_msg_kill(app->commit_gen_run);
    }
    if (app->pr_gen_run) {
        mcode_agent_pr_desc_kill(app->pr_gen_run);
    }
    mcode_one_shot_pool_begin_shutdown(app->one_shot_pool);
    for (int i = 0; i < app->store.thread_count; ++i) {
        mcode_thread *t = &app->store.threads[i];
        if (t->title_run) {
            mcode_agent_title_kill(t->title_run);
        }
        if (t->active_run) {
            bool ignored = false;
            (void)mcode_agent_poll(t->active_run, t, NULL, NULL, &ignored);
            mcode_agent_stop(t->active_run);
        }
    }

    if (app->provider_test_setup) {
        mcode_provider_test_setup *setup = app->provider_test_setup;
        mcode_thread_join(setup->worker);
        if (!setup->error[0]) remove_provider_test_worktrees(setup);
        mcode_mutex_destroy(&setup->mutex);
        free(setup);
        app->provider_test_setup = NULL;
    }

    /* Persist workspace state and close all PTYs while signaled processes exit. */
    for (int i = 0; i < app->store.thread_count; ++i) {
        mcode_thread *t = &app->store.threads[i];
        if (t->active_run) {
            bool ignored = false;
            (void)mcode_agent_poll(t->active_run, t, NULL, NULL, &ignored);
        }
    }
    if (app->state_path[0]) {
        mcode_store_save(&app->store, app->state_path);
    }
    mcode_ui_destroy_all_terminals(app);

    /* Reap disposable read-only probes (already SIGKILLed above). */
    if (app->commit_gen_run) {
        mcode_agent_commit_msg_destroy(app->commit_gen_run);
        app->commit_gen_run = NULL;
        app->commit_gen_target = MCODE_COMMIT_GEN_NONE;
        app->commit_gen_post_action = MCODE_POST_COMMIT_NONE;
        app->commit_gen_workdir[0] = '\0';
    }
    if (app->pr_gen_run) {
        mcode_agent_pr_desc_destroy(app->pr_gen_run);
        app->pr_gen_run = NULL;
        app->pr_gen_workdir[0] = '\0';
    }
    mcode_usage_tracker_free(&app->usage);
    mcode_model_catalog_free(&app->models);
    mcode_command_catalog_free(&app->commands);
    free_skill_scan(app);
    mcode_cli_updates_free(&app->cli_updates);
    mcode_ui_android_shutdown(app);
    mcode_ui_ios_shutdown(app);

    /* Reap active agent turns, git ops, and clones sharing a single short grace budget. */
    enum { SHUTDOWN_GRACE_MS = 80 };
    if (app->clone_proc) {
        int elapsed = (int)((mcode_now_mono() - shutdown_start) * 1000.0);
        int rem = SHUTDOWN_GRACE_MS - elapsed;
        mcode_proc_destroy_timeout(app->clone_proc, rem > 0 ? rem : 0);
        app->clone_proc = NULL;
    }
    github_fetch_cancel_and_destroy(app);
    if (app->git_op) {
        int elapsed = (int)((mcode_now_mono() - shutdown_start) * 1000.0);
        int rem = SHUTDOWN_GRACE_MS - elapsed;
        mcode_git_op_destroy_timeout(app->git_op, rem > 0 ? rem : 0);
        app->git_op = NULL;
        app->git_op_was_commit_followup = false;
        app->git_op_from_refresh = false;
        app->git_op_commit_from_dialog = false;
        app->git_op_commit_followup = MCODE_POST_COMMIT_NONE;
        app->git_op_commit_project_id[0] = '\0';
    }
    for (int i = 0; i < app->store.thread_count; ++i) {
        if (app->store.threads[i].title_run) {
            mcode_agent_title_destroy(app->store.threads[i].title_run);
            app->store.threads[i].title_run = NULL;
        }
        if (app->store.threads[i].active_run) {
            int elapsed = (int)((mcode_now_mono() - shutdown_start) * 1000.0);
            int rem = SHUTDOWN_GRACE_MS - elapsed;
            mcode_agent_destroy_timeout(app->store.threads[i].active_run, rem > 0 ? rem : 0);
            app->store.threads[i].active_run = NULL;
        }
    }
    if (app->one_shot_pool) {
        mcode_one_shot_pool_destroy(app->one_shot_pool);
        app->one_shot_pool = NULL;
    }
    mcode_store_free(&app->store);
    free(app->thread_search_hits);
    app->thread_search_hits = NULL;
    app->thread_search_hit_count = 0;
    app->thread_search_hit_cap = 0;
    mcode_file_tree_free(&app->file_tree);
    mcode_ui_close_inspector(app);
    clear_saved_workspaces(app);
    mcode_ui_invalidate_project_file_cache(app);
    free(app->git_files);
    app->git_files = NULL;
    app->git_file_count = 0;
    mcode_mutex_destroy(&app->clone_mu);
    free(app->github_repos);
    app->github_repos = NULL;
    app->github_repo_count = 0;
    app->github_repo_cap = 0;
    memset(app->github_token_applied, 0, sizeof app->github_token_applied);
    mcode_git_set_github_token("");
    mcode_mutex_destroy(&app->fs_watch_mu);
}

void mcode_ui_cancel_commit_msg_gen(mcode_app *app) {
    if (!app) return;
    if (app->commit_gen_run) {
        mcode_agent_commit_msg_stop(app->commit_gen_run);
        mcode_agent_commit_msg_destroy(app->commit_gen_run);
        app->commit_gen_run = NULL;
    }
    app->commit_gen_remote_pending = false;
    app->commit_gen_remote_req[0] = '\0';
    app->commit_gen_target = MCODE_COMMIT_GEN_NONE;
    app->commit_gen_post_action = MCODE_POST_COMMIT_NONE;
    app->commit_gen_workdir[0] = '\0';
    app->commit_gen_focus_target = MCODE_COMMIT_GEN_NONE;
}

bool mcode_ui_is_generating_commit_msg(const mcode_app *app, mcode_commit_gen_target target) {
    if (!app || (!app->commit_gen_run && !app->commit_gen_remote_pending)) return false;
    if (target == MCODE_COMMIT_GEN_NONE) return true;
    return app->commit_gen_target == target;
}

static bool start_commit_msg_with_context(mcode_app *app, cui_ctx *ui, const char *workdir,
                                          bool is_remote, mcode_commit_gen_target target,
                                          mcode_post_commit_action post_action,
                                          const char *ctx) {
    if (!app || !ctx || !ctx[0]) return false;
    const app_settings *settings = app_chrome_settings(app->chrome);
    const mcode_thread *sel = mcode_store_selected_thread(&app->store);

    bool refreshed_clis = false;
    app_agent_kind configured_tg = APP_AGENT_CLAUDE;
    if (settings && app_text_gen_to_agent(settings->mcode.text_gen_agent, &configured_tg) &&
        !app->cli_status.available[configured_tg]) {
        mcode_agent_detect_clis(settings, &app->cli_status);
        app->cli_checked_at = mcode_now_mono();
        refreshed_clis = true;
    }

    app_agent_kind chosen = APP_AGENT_CLAUDE;
    char model[APP_MODEL_NAME_MAX] = "";
    char effort[APP_EFFORT_NAME_MAX] = "";
    bool explicit_model = false;
    bool resolved = mcode_agent_resolve_text_gen(settings, &app->cli_status, sel, true,
                                                 &chosen, model, sizeof model,
                                                 effort, sizeof effort, &explicit_model);
    if (!resolved && !refreshed_clis) {
        mcode_agent_detect_clis(settings, &app->cli_status);
        app->cli_checked_at = mcode_now_mono();
        resolved = mcode_agent_resolve_text_gen(settings, &app->cli_status, sel, true,
                                                &chosen, model, sizeof model,
                                                effort, sizeof effort, &explicit_model);
    }

    if (!resolved) {
        app->commit_gen_target = MCODE_COMMIT_GEN_NONE;
        app->commit_gen_post_action = MCODE_POST_COMMIT_NONE;
        app->commit_gen_workdir[0] = '\0';
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "No AI CLI found (Claude, Codex, or Antigravity) to generate a commit message.",
                              CUI_TONE_WARNING);
        }
        return false;
    }
    if (settings && app_text_gen_to_agent(settings->mcode.text_gen_agent, &configured_tg) &&
        configured_tg != chosen) {
        app_log_warn("Configured text-generation CLI %s unavailable; falling back to %s for commit message",
                     mcode_agent_label(configured_tg), mcode_agent_label(chosen));
    }

    const char *exec_wd = is_remote ? mcode_home_dir() : workdir;
    mcode_commit_msg_run *run = mcode_agent_start_commit_msg_ex(chosen, model, effort, explicit_model,
                                                                sel, exec_wd, settings, &app->models,
                                                                app->one_shot_pool, ctx);
    if (!run) {
        app->commit_gen_target = MCODE_COMMIT_GEN_NONE;
        app->commit_gen_post_action = MCODE_POST_COMMIT_NONE;
        app->commit_gen_workdir[0] = '\0';
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "Could not start commit message generation.",
                              CUI_TONE_DANGER);
        }
        return false;
    }

    app->commit_gen_run = run;
    app->commit_gen_target = target;
    app->commit_gen_post_action = post_action;
    snprintf(app->commit_gen_workdir, sizeof app->commit_gen_workdir, "%s", workdir ? workdir : "");
    app->commit_gen_focus_target = MCODE_COMMIT_GEN_NONE;
    if (ui) cui_request_redraw(ui);
    return true;
}

bool mcode_ui_start_commit_msg_gen_ex(mcode_app *app, cui_ctx *ui, const char *workdir,
                                      bool staged_only, mcode_commit_gen_target target,
                                      mcode_post_commit_action post_action) {
    if (!app || !workdir || !workdir[0]) return false;
    if (app->commit_gen_run || app->commit_gen_remote_pending) {
        mcode_ui_cancel_commit_msg_gen(app);
    }

    if (mcode_remote_ws_is_set(&app->git_remote) && strcmp(app->git_workdir, workdir) == 0) {
        if (!mcode_ui_remote_ws_is_ready(app, &app->git_remote) ||
            !mcode_remote_git_commit_ctx(app->remote, &app->git_remote, staged_only,
                                         app->commit_gen_remote_req,
                                         sizeof app->commit_gen_remote_req)) {
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  "Could not fetch remote diff context.", CUI_TONE_DANGER);
            }
            return false;
        }
        app->commit_gen_remote_pending = true;
        app->commit_gen_target = target;
        app->commit_gen_post_action = post_action;
        snprintf(app->commit_gen_workdir, sizeof app->commit_gen_workdir, "%s", workdir);
        app->commit_gen_focus_target = MCODE_COMMIT_GEN_NONE;
        if (ui) cui_request_redraw(ui);
        return true;
    }

    char *ctx = NULL;
    if (!mcode_git_collect_commit_context(workdir, staged_only, 8192, &ctx) || !ctx) {
        free(ctx);
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              staged_only ? "No staged changes to summarize."
                                          : "No changes to summarize.",
                              CUI_TONE_INFO);
        }
        return false;
    }

    bool started = start_commit_msg_with_context(app, ui, workdir, false, target, post_action, ctx);
    free(ctx);
    return started;
}

void mcode_ui_start_commit_msg_gen(mcode_app *app, cui_ctx *ui, const char *workdir,
                                   bool staged_only, mcode_commit_gen_target target) {
    (void)mcode_ui_start_commit_msg_gen_ex(app, ui, workdir, staged_only, target,
                                           MCODE_POST_COMMIT_NONE);
}

void mcode_ui_cancel_pr_desc_gen(mcode_app *app) {
    if (!app) return;
    if (app->pr_gen_run) {
        mcode_agent_pr_desc_stop(app->pr_gen_run);
        mcode_agent_pr_desc_destroy(app->pr_gen_run);
        app->pr_gen_run = NULL;
    }
    app->pr_gen_workdir[0] = '\0';
}

bool mcode_ui_is_generating_pr_desc(const mcode_app *app) {
    return app && app->pr_gen_run != NULL;
}

void mcode_ui_start_pr_desc_gen(mcode_app *app, cui_ctx *ui, const char *workdir) {
    if (!app || !workdir || !workdir[0]) return;
    if (app->pr_gen_run) mcode_ui_cancel_pr_desc_gen(app);

    /* shortcut: PR description generation reads local git history/diff; add a worker RPC if remote PR gen is needed. */
    char *ctx = NULL;
    if (!mcode_git_collect_pr_context(workdir, 10240, &ctx) || !ctx) {
        free(ctx);
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "No branch commits or local changes to summarize.",
                              CUI_TONE_INFO);
        }
        return;
    }

    const app_settings *settings = app_chrome_settings(app->chrome);
    const mcode_thread *sel = mcode_store_selected_thread(&app->store);

    bool refreshed_clis = false;
    app_agent_kind configured_tg = APP_AGENT_CLAUDE;
    if (settings && app_text_gen_to_agent(settings->mcode.text_gen_agent, &configured_tg) &&
        !app->cli_status.available[configured_tg]) {
        mcode_agent_detect_clis(settings, &app->cli_status);
        app->cli_checked_at = mcode_now_mono();
        refreshed_clis = true;
    }

    app_agent_kind chosen = APP_AGENT_CLAUDE;
    char model[APP_MODEL_NAME_MAX] = "";
    char effort[APP_EFFORT_NAME_MAX] = "";
    bool explicit_model = false;
    bool resolved = mcode_agent_resolve_text_gen(settings, &app->cli_status, sel, true,
                                                 &chosen, model, sizeof model,
                                                 effort, sizeof effort, &explicit_model);
    if (!resolved && !refreshed_clis) {
        mcode_agent_detect_clis(settings, &app->cli_status);
        app->cli_checked_at = mcode_now_mono();
        resolved = mcode_agent_resolve_text_gen(settings, &app->cli_status, sel, true,
                                                &chosen, model, sizeof model,
                                                effort, sizeof effort, &explicit_model);
    }

    if (!resolved) {
        free(ctx);
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "No AI CLI found (Claude, Codex, or Antigravity) to generate a PR description.",
                              CUI_TONE_WARNING);
        }
        return;
    }

    mcode_pr_desc_run *run = mcode_agent_start_pr_desc_ex(chosen, model, effort, explicit_model,
                                                          sel, workdir, settings, &app->models,
                                                          app->one_shot_pool, ctx);
    free(ctx);
    if (!run) {
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "Could not start PR description generation.",
                              CUI_TONE_DANGER);
        }
        return;
    }

    app->pr_gen_run = run;
    snprintf(app->pr_gen_workdir, sizeof app->pr_gen_workdir, "%s", workdir);
    if (ui) cui_request_redraw(ui);
}

static void poll_background_work(mcode_app *app, cui_ctx *ui, int *out_running_count) {
    int running = 0;
    int title_running = 0;
    bool any_finished = false;
    for (int i = 0; i < app->store.thread_count; ++i) {
        mcode_thread *t = &app->store.threads[i];
        if (t->title_run) {
            char generated[MCODE_NAME_MAX] = "";
            bool ok = false;
            if (mcode_agent_poll_title(t->title_run, generated, sizeof generated, &ok)) {
                mcode_agent_title_destroy(t->title_run);
                t->title_run = NULL;
                if (ok && generated[0] &&
                    t->title_auto_fallback[0] &&
                    strcmp(t->title, t->title_auto_fallback) == 0) {
                    snprintf(t->title, sizeof t->title, "%s", generated);
                    t->updated_at = mcode_now_epoch();
                    mcode_ui_mark_dirty(app);
                    any_finished = true;
                }
                t->title_auto_fallback[0] = '\0';
            } else {
                ++title_running;
            }
        }
        if (!t->active_run) continue;
        bool had_approval = t->pending_approval.active;
        bool had_question = t->pending_question.active;
        bool finished = false;
        bool polled = mcode_agent_poll(t->active_run, t, &app->usage, &app->commands, &finished);
        if (polled && !finished) {
            app->stream_dirty = true;
        }
        const app_settings *nset = app->chrome ? app_chrome_settings(app->chrome) : NULL;
        bool bg_notify = (nset && nset->mcode.notify_when_unfocused &&
                          app->chrome && !app->chrome->env_screenshot_mode &&
                          !app_window_is_focused(app->chrome->native_window,
                                                 app->chrome->window_backend));
        if (!finished &&
            ((!had_approval && t->pending_approval.active) ||
             (!had_question && t->pending_question.active))) {
            if (t->scroll_at_bottom || !t->has_scroll_y) {
                t->scroll_to_bottom_frames = 3;
            }
        }
        if (bg_notify && !finished) {
            if (!had_approval && t->pending_approval.active) {
                app_notify_os("Mcode — Approval Needed", t->title, nset->mcode.notify_sound);
            } else if (!had_question && t->pending_question.active) {
                app_notify_os("Mcode — Question From Agent", t->title, nset->mcode.notify_sound);
            }
        }
        if (finished) {
            mcode_agent_destroy(t->active_run);
            t->active_run = NULL;
            bool was_stopped = t->stop_requested;
            t->stop_requested = false;
            bool last_failed = (t->turn_count > 0 && t->turns[t->turn_count - 1].failed);

            if (strcmp(app->store.selected_thread_id, t->id) == 0) {
                mcode_ui_refresh_workspace_git(app);
            } else {
                mcode_ui_refresh_thread_diff(t);
                if (t->workdir[0]) mcode_ui_sync_open_file_tabs(app, t->workdir);
            }
            if (!(app->chrome && app->chrome->env_screenshot_mode)) {
                mcode_usage_tracker_refresh_agent(&app->usage, &app->cli_status, t->agent);
                app->usage_checked_at = mcode_now_mono();
            }

            /* Dispatch pending steer redirect immediately (ahead of queued messages). */
            if (!was_stopped && t->steer_pending &&
                (!mcode_ui_str_is_blank(mcode_str_cstr(&t->pending_steer)) ||
                 t->pending_steer_images.count > 0)) {
                char *steer_prompt = strdup(mcode_str_cstr(&t->pending_steer));
                mcode_image_list steer_imgs;
                mcode_image_list_init(&steer_imgs);
                mcode_image_list_copy(&steer_imgs, &t->pending_steer_images);
                t->steer_pending = false;
                mcode_str_clear(&t->pending_steer);
                mcode_image_list_clear(&t->pending_steer_images);
                if (steer_prompt) {
                    if (!start_thread_turn(app, ui, t, steer_prompt,
                                           (const char *const *)steer_imgs.items,
                                           steer_imgs.count, true, NULL)) {
                        mcode_thread_queue_push_front_ex(t, steer_prompt,
                                                         (const char *const *)steer_imgs.items,
                                                         steer_imgs.count);
                        t->queue_paused = true;
                    }
                    free(steer_prompt);
                }
                mcode_image_list_free(&steer_imgs);
            } else if (!was_stopped && !last_failed && !t->queue_paused && t->queued_count > 0) {
                /* Auto-drain the next queued follow-up message on clean completion. */
                mcode_str next_msg;
                mcode_image_list next_imgs;
                mcode_str_init(&next_msg);
                mcode_image_list_init(&next_imgs);
                if (mcode_thread_queue_pop_front_ex(t, &next_msg, &next_imgs) &&
                    (!mcode_ui_str_is_blank(mcode_str_cstr(&next_msg)) || next_imgs.count > 0)) {
                    if (!start_thread_turn(app, ui, t, mcode_str_cstr(&next_msg),
                                           (const char *const *)next_imgs.items,
                                           next_imgs.count, false, NULL)) {
                        mcode_thread_queue_push_front_ex(t, mcode_str_cstr(&next_msg),
                                                         (const char *const *)next_imgs.items,
                                                         next_imgs.count);
                        t->queue_paused = true;
                    }
                }
                mcode_str_free(&next_msg);
                mcode_image_list_free(&next_imgs);
            } else if ((was_stopped || last_failed) && t->queued_count > 0) {
                /* Pause remaining queue on Stop or error so user can review before continuing. */
                t->queue_paused = true;
            }

            mcode_ui_mark_dirty(app);
            any_finished = true;
            if (t->active_run) {
                ++running;
            } else {
                if (!was_stopped && !last_failed &&
                    strcmp(app->store.selected_thread_id, t->id) != 0) {
                    t->has_unread = true;
                }
                char msg[220];
                const char *prefix = was_stopped ? "Stopped"
                                   : last_failed ? "Failed"
                                                 : "Finished";
                cui_tone tone = was_stopped ? CUI_TONE_INFO
                              : last_failed ? CUI_TONE_DANGER
                                            : CUI_TONE_SUCCESS;
                snprintf(msg, sizeof msg, "%s: %s", prefix, t->title);
                app_chrome_notify(app->chrome, ui, msg, tone);
                if (bg_notify && !was_stopped) {
                    app_notify_os(last_failed ? "Mcode — Turn Failed" : "Mcode — Turn Finished",
                                  t->title, nset->mcode.notify_sound);
                }
            }
        } else {
            ++running;
        }
    }

    /* Poll async commit message generation */
    bool commit_gen_running = false;
    if (app->commit_gen_run) {
        char generated[512] = "";
        bool ok = false;
        if (mcode_agent_poll_commit_msg(app->commit_gen_run, generated, sizeof generated, &ok)) {
            mcode_commit_gen_target target = app->commit_gen_target;
            mcode_post_commit_action post_action = app->commit_gen_post_action;
            char gen_wd[MCODE_PATH_MAX];
            snprintf(gen_wd, sizeof gen_wd, "%s", app->commit_gen_workdir);

            mcode_agent_commit_msg_destroy(app->commit_gen_run);
            app->commit_gen_run = NULL;
            app->commit_gen_target = MCODE_COMMIT_GEN_NONE;
            app->commit_gen_post_action = MCODE_POST_COMMIT_NONE;
            app->commit_gen_workdir[0] = '\0';
            any_finished = true;

            if (ok && generated[0]) {
                if (target == MCODE_COMMIT_GEN_SIDEBAR &&
                    strcmp(app->git_workdir, gen_wd) == 0) {
                    snprintf(app->sidebar_commit_msg, sizeof app->sidebar_commit_msg,
                             "%s", generated);
                    if (post_action != MCODE_POST_COMMIT_NONE) {
                        mcode_ui_perform_sidebar_commit(app, ui, gen_wd, post_action);
                    } else {
                        app->commit_gen_focus_target = MCODE_COMMIT_GEN_SIDEBAR;
                    }
                } else if (target == MCODE_COMMIT_GEN_DIALOG && app->git_dialog_open) {
                    mcode_thread *sel = mcode_store_selected_thread(&app->store);
                    if (sel && strcmp(sel->workdir, gen_wd) == 0) {
                        snprintf(app->commit_msg, sizeof app->commit_msg, "%s", generated);
                        app->commit_gen_focus_target = MCODE_COMMIT_GEN_DIALOG;
                    }
                }
            } else if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  "Could not generate commit message.",
                                  CUI_TONE_WARNING);
            }
        } else {
            commit_gen_running = true;
        }
    }

    /* Poll async PR title & description generation */
    bool pr_gen_running = false;
    if (app->pr_gen_run) {
        char gen_title[sizeof app->pr_title] = "";
        char gen_body[sizeof app->pr_body] = "";
        bool ok = false;
        if (mcode_agent_poll_pr_desc(app->pr_gen_run, gen_title, sizeof gen_title,
                                     gen_body, sizeof gen_body, &ok)) {
            char gen_wd[MCODE_PATH_MAX];
            snprintf(gen_wd, sizeof gen_wd, "%s", app->pr_gen_workdir);
            mcode_agent_pr_desc_destroy(app->pr_gen_run);
            app->pr_gen_run = NULL;
            app->pr_gen_workdir[0] = '\0';
            any_finished = true;

            if (ok && gen_title[0]) {
                mcode_thread *sel = mcode_store_selected_thread(&app->store);
                if (app->git_dialog_open && app->git_dialog_is_pr &&
                    sel && strcmp(sel->workdir, gen_wd) == 0) {
                    snprintf(app->pr_title, sizeof app->pr_title, "%s", gen_title);
                    if (gen_body[0]) {
                        snprintf(app->pr_body, sizeof app->pr_body, "%s", gen_body);
                    }
                }
            } else if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  "Could not generate PR title & description.",
                                  CUI_TONE_WARNING);
            }
        } else {
            pr_gen_running = true;
        }
    }

    /* Drain integrated terminal PTY streams */
    bool term_visible_running = false;
    bool term_dirty = mcode_ui_poll_terminals(app, &term_visible_running);

    /* Poll async git operation (commit / sync / publish / push / pull / fetch) */
    bool git_op_running = false;
    bool local_commit_running = false;
    if (app->git_op) {
        bool ok = false;
        char msg[256] = "";
        if (mcode_git_op_poll(app->git_op, &ok, msg, sizeof msg)) {
            mcode_git_op_kind kind = mcode_git_op_kind_of(app->git_op);
            char op_wd[MCODE_PATH_MAX];
            snprintf(op_wd, sizeof op_wd, "%s", mcode_git_op_workdir(app->git_op));
            bool was_commit_followup = app->git_op_was_commit_followup;
            bool was_refresh = app->git_op_from_refresh;
            bool commit_from_dialog = app->git_op_commit_from_dialog;
            mcode_post_commit_action commit_followup = app->git_op_commit_followup;
            char commit_pid[MCODE_ID_MAX];
            snprintf(commit_pid, sizeof commit_pid, "%s", app->git_op_commit_project_id);

            mcode_git_op_destroy(app->git_op);
            app->git_op = NULL;
            app->git_op_was_commit_followup = false;
            app->git_op_from_refresh = false;
            app->git_op_commit_from_dialog = false;
            app->git_op_commit_followup = MCODE_POST_COMMIT_NONE;
            app->git_op_commit_project_id[0] = '\0';
            any_finished = true;

            if (kind == MCODE_GIT_OP_COMMIT) {
                bool same_wd = (!op_wd[0] || strcmp(app->git_workdir, op_wd) == 0);
                mcode_thread *sel_t = mcode_store_selected_thread(&app->store);
                bool matches_sel_thread = false;
                if (sel_t && sel_t->workdir[0] && op_wd[0]) {
                    char sel_wd[MCODE_PATH_MAX] = "";
                    mcode_normalize_path(sel_wd, sizeof sel_wd, sel_t->workdir);
                    matches_sel_thread = (strcmp(sel_wd, op_wd) == 0);
                }
                if (ok) {
                    if (commit_from_dialog) {
                        app->commit_msg[0] = '\0';
                        app->git_dialog_open = false;
                    } else {
                        if (app->commit_gen_run && app->commit_gen_target == MCODE_COMMIT_GEN_SIDEBAR) {
                            mcode_ui_cancel_commit_msg_gen(app);
                        }
                        app->sidebar_commit_msg[0] = '\0';
                    }
                    if (commit_pid[0]) {
                        mcode_ui_promote_project(app, commit_pid);
                    } else if (op_wd[0]) {
                        mcode_project *p = mcode_store_find_project_by_path(&app->store, op_wd);
                        if (p) {
                            char pid[MCODE_ID_MAX];
                            snprintf(pid, sizeof pid, "%s", p->id);
                            mcode_ui_promote_project(app, pid);
                        }
                    }
                    if (same_wd || matches_sel_thread) {
                        mcode_ui_refresh_workspace_git(app);
                    }
                    if (commit_followup == MCODE_POST_COMMIT_PUSH ||
                        commit_followup == MCODE_POST_COMMIT_SYNC) {
                        bool need_publish = (app->git_sync.valid && strcmp(app->git_workdir, op_wd) == 0 &&
                                             !app->git_sync.has_upstream && !app->git_sync.is_unborn &&
                                             !app->git_sync.is_detached && app->git_sync.has_remote);
                        mcode_git_op_kind next_kind = need_publish
                            ? MCODE_GIT_OP_PUBLISH
                            : (commit_followup == MCODE_POST_COMMIT_SYNC ? MCODE_GIT_OP_SYNC : MCODE_GIT_OP_PUSH);
                        if (mcode_ui_start_git_op(app, ui, next_kind, op_wd, true)) {
                            git_op_running = true;
                        } else if (ui) {
                            app_chrome_notify(app->chrome, ui, "Changes committed.", CUI_TONE_SUCCESS);
                        }
                    } else if (ui) {
                        app_chrome_notify(app->chrome, ui, "Changes committed.", CUI_TONE_SUCCESS);
                    }
                } else {
                    if (same_wd || matches_sel_thread) {
                        mcode_ui_refresh_workspace_git(app);
                    }
                    if (ui) {
                        app_chrome_notify(app->chrome, ui,
                                          msg[0] ? msg : "Commit failed.",
                                          CUI_TONE_DANGER);
                    }
                }
            } else {
                if (ok && op_wd[0] && !was_refresh) {
                    mcode_project *p = mcode_store_find_project_by_path(&app->store, op_wd);
                    if (p) {
                        char pid[MCODE_ID_MAX];
                        snprintf(pid, sizeof pid, "%s", p->id);
                        mcode_ui_promote_project(app, pid);
                    }
                }
                bool same_wd = (!op_wd[0] || strcmp(app->git_workdir, op_wd) == 0);
                if (same_wd) {
                    mcode_ui_refresh_workspace_git(app);
                }
                if (ui) {
                    if (was_refresh) {
                        if (same_wd) {
                            if (ok && app->git_sync.valid && app->git_sync.has_upstream &&
                                app->git_sync.behind > 0 && msg[0]) {
                                app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
                            } else if (!ok) {
                                char err_buf[300];
                                if (msg[0]) {
                                    snprintf(err_buf, sizeof err_buf, "Remote check failed: %s", msg);
                                } else {
                                    snprintf(err_buf, sizeof err_buf, "Remote check failed.");
                                }
                                app_chrome_notify(app->chrome, ui, err_buf, CUI_TONE_WARNING);
                            }
                        }
                    } else {
                        char toast_buf[256] = "";
                        const char *toast = msg;
                        if (was_commit_followup) {
                            if (msg[0]) {
                                snprintf(toast_buf, sizeof toast_buf, "Committed \xe2\x80\x94 %s", msg);
                                toast = toast_buf;
                            } else if (ok) {
                                if (kind == MCODE_GIT_OP_SYNC) toast = "Committed and synced.";
                                else if (kind == MCODE_GIT_OP_PUBLISH) toast = "Committed and published branch.";
                                else toast = "Committed and pushed.";
                            } else {
                                toast = "Committed \xe2\x80\x94 Git operation failed.";
                            }
                        } else if (!toast[0]) {
                            toast = ok ? "Git operation completed." : "Git operation failed.";
                        }
                        app_chrome_notify(app->chrome, ui, toast,
                                          ok ? CUI_TONE_SUCCESS : CUI_TONE_DANGER);
                    }
                }
            }
        } else {
            git_op_running = true;
            if (mcode_git_op_kind_of(app->git_op) == MCODE_GIT_OP_COMMIT) {
                local_commit_running = true;
            }
        }
    }

    /* Poll async git clone */
    bool clone_active = (app->clone_proc != NULL);
    if (clone_active) {
        mcode_mutex_lock(&app->clone_mu);
        bool cfin = app->clone_finished;
        bool ckilled = app->clone_killed;
        int ccode = app->clone_exit_code;
        char cdest[MCODE_PATH_MAX];
        char cerr[256];
        snprintf(cdest, sizeof cdest, "%s", app->clone_dest);
        snprintf(cerr, sizeof cerr, "%s", app->clone_last_error);
        app->clone_finished = false;
        mcode_mutex_unlock(&app->clone_mu);

        if (cfin) {
            mcode_proc_destroy(app->clone_proc);
            app->clone_proc = NULL;
            app->github_cloning_repo[0] = '\0';
            clone_active = false;
            any_finished = true;
            if (!ckilled && ccode == 0) {
                app->project_dialog_err[0] = '\0';
                mcode_ui_add_project_and_open(app, ui, cdest, NULL);
                app->project_dialog_open = false;
            } else if (!ckilled) {
                snprintf(app->project_dialog_err, sizeof app->project_dialog_err, "%s",
                         cerr[0] ? cerr : "git clone failed.");
            }
        }
    }

    /* Keep active GitHub token synced with settings changes */
    sync_github_token_from_settings(app);

    /* Poll async GitHub REST API fetch (user + repositories) */
    bool github_active = (app->github_fetch != NULL);
    if (github_active) {
        mcode_github_fetch *f = app->github_fetch;
        mcode_mutex_lock(&f->mu);
        bool gfin = f->finished;
        mcode_mutex_unlock(&f->mu);
        if (gfin) {
            if (f->thread_started) {
                mcode_thread_join(f->thread);
                f->thread_started = false;
            }
            bool ok = f->ok;
            bool cancelled = f->cancel_requested;
            mcode_github_user u = f->user;
            mcode_github_repo *repos = f->repos;
            int repo_count = f->repo_count;
            char err[256];
            snprintf(err, sizeof err, "%s", f->error);
            f->repos = NULL;
            mcode_mutex_destroy(&f->mu);
            memset(f->token, 0, sizeof f->token);
            free(f);
            app->github_fetch = NULL;
            github_active = false;
            any_finished = true;

            if (ok && !cancelled) {
                free(app->github_repos);
                app->github_repos = repos;
                app->github_repo_cap = repos ? MCODE_MAX_GITHUB_REPOS : 0;
                app->github_repo_count = repos ? repo_count : 0;
                snprintf(app->github_username, sizeof app->github_username, "%s", u.login);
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
                app->github_state = MCODE_GITHUB_READY;
                app->github_err[0] = '\0';
                if (app->project_dialog_open &&
                    app->project_dialog_mode == MCODE_PROJ_DIALOG_GITHUB) {
                    app->project_dialog_want_focus = true;
                }
                if (app->remote_proj_modal_open && app->remote_proj_mode == 3) {
                    app->remote_proj_want_focus = true;
                }
            } else {
                free(repos);
                if (!cancelled) {
                    app->github_state = MCODE_GITHUB_ERROR;
                    snprintf(app->github_err, sizeof app->github_err, "%s",
                             err[0] ? err : "Could not load GitHub repositories.");
                }
            }
        }
    }

    bool catalog_updated = mcode_model_catalog_poll(&app->models);
    bool cmds_updated = mcode_command_catalog_poll(&app->commands, &app->cli_status);
    bool usage_updated = mcode_usage_tracker_poll(&app->usage, &app->cli_status);
    mcode_one_shot_pool_tick(app->one_shot_pool);
    if (!(app->chrome && app->chrome->env_screenshot_mode)) {
        mcode_thread *sel_cmd = mcode_store_selected_thread(&app->store);
        if (sel_cmd && sel_cmd->agent >= 0 && sel_cmd->agent < APP_AGENT_COUNT) {
            const mcode_project *sp = mcode_store_find_project(&app->store, sel_cmd->project_id);
            const char *wd = sel_cmd->workdir[0] ? sel_cmd->workdir : (sp ? sp->path : "");
            mcode_command_catalog_ensure(&app->commands, &app->cli_status, sel_cmd->agent, wd);
        }
    }
    bool cli_updates_changed = mcode_cli_updates_poll(&app->cli_updates, &app->cli_status);
    bool images_loading = false;
    bool images_updated = mcode_ui_images_poll(app, &images_loading);
    if (images_updated) {
        mcode_thread *sel_img = mcode_store_selected_thread(&app->store);
        if (sel_img && sel_img->scroll_at_bottom && !sel_img->scroll_restore_pending) {
            sel_img->scroll_to_bottom_frames = 2;
        }
    }

    mcode_cli_update_result cli_upd_res;
    while (mcode_cli_updates_take_result(&app->cli_updates, &cli_upd_res)) {
        cli_updates_changed = true;
        if (cli_upd_res.ok) {
            mcode_agent_detect_clis(app_chrome_settings(app->chrome), &app->cli_status);
            app->cli_checked_at = mcode_now_mono();
            mcode_model_catalog_refresh(&app->models, &app->cli_status);
            mcode_command_catalog_invalidate(&app->commands, APP_AGENT_COUNT);
            mcode_usage_tracker_refresh_agent(&app->usage, &app->cli_status, cli_upd_res.agent);
            if (cli_upd_res.fresh_install) {
                mcode_cli_updates_check_agent(&app->cli_updates, &app->cli_status,
                                              cli_upd_res.agent, false);
            }
        }
        if (ui && cli_upd_res.message[0]) {
            app_chrome_notify(app->chrome, ui, cli_upd_res.message,
                              cli_upd_res.ok ? CUI_TONE_SUCCESS : CUI_TONE_WARNING);
        }
    }

    if (app->cli_updates_manual_check_pending && !mcode_cli_updates_is_busy(&app->cli_updates)) {
        app->cli_updates_manual_check_pending = false;
        mcode_cli_updates_snapshot csnap;
        mcode_cli_updates_snapshot_get(&app->cli_updates, &csnap);
        int avail = 0;
        int checked_ok = 0;
        int checked_err = 0;
        for (int i = 0; i < APP_AGENT_COUNT; ++i) {
            if (!app->cli_status.available[i]) continue;
            if (csnap.items[i].installed && csnap.items[i].update_available) avail++;
            if (csnap.items[i].state == MCODE_CLI_UPD_ERROR) checked_err++;
            else if (csnap.items[i].state == MCODE_CLI_UPD_UP_TO_DATE ||
                     csnap.items[i].state == MCODE_CLI_UPD_AVAILABLE) checked_ok++;
        }
        if (ui) {
            if (avail > 0) {
                char msg[96];
                snprintf(msg, sizeof msg, "%d provider CLI update%s available.",
                         avail, avail == 1 ? "" : "s");
                app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
                app->cli_updates_open_requested = true;
            } else if (checked_err > 0 && checked_ok == 0) {
                app_chrome_notify(app->chrome, ui,
                                  "Could not check provider CLI updates.",
                                  CUI_TONE_WARNING);
            } else if (checked_err > 0) {
                app_chrome_notify(app->chrome, ui,
                                  "Some provider CLI update checks failed; others are up to date.",
                                  CUI_TONE_WARNING);
            } else {
                app_chrome_notify(app->chrome, ui,
                                  "All installed provider CLIs are up to date.",
                                  CUI_TONE_SUCCESS);
            }
        }
        cli_updates_changed = true;
    }

    mcode_reset_credit_outcome reset_outcome = MCODE_RESET_OUTCOME_NONE;
    char reset_err[160] = "";
    if (mcode_usage_tracker_take_codex_reset_result(&app->usage, &reset_outcome,
                                                    reset_err, sizeof reset_err)) {
        usage_updated = true;
        if (ui) {
            switch (reset_outcome) {
            case MCODE_RESET_OUTCOME_RESET:
                app_chrome_notify(app->chrome, ui,
                                  "Codex rate limits reset.", CUI_TONE_SUCCESS);
                break;
            case MCODE_RESET_OUTCOME_NOTHING_TO_RESET:
                app_chrome_notify(app->chrome, ui,
                                  "Codex rate limits are already at 100% — no reset credit used.",
                                  CUI_TONE_INFO);
                break;
            case MCODE_RESET_OUTCOME_NO_CREDIT:
                app_chrome_notify(app->chrome, ui,
                                  "No Codex reset credits available.", CUI_TONE_WARNING);
                break;
            case MCODE_RESET_OUTCOME_ALREADY_REDEEMED:
                app_chrome_notify(app->chrome, ui,
                                  "That Codex reset credit was already redeemed.", CUI_TONE_WARNING);
                break;
            case MCODE_RESET_OUTCOME_ERROR:
            default:
                app_chrome_notify(app->chrome, ui,
                                  reset_err[0] ? reset_err : "Failed to redeem Codex reset credit.",
                                  CUI_TONE_DANGER);
                break;
            }
        }
    }

    if (term_dirty || images_updated) {
        cui_request_redraw(ui);
    } else if (running > 0 || clone_active || github_active || commit_gen_running ||
               pr_gen_running || git_op_running ||
               term_visible_running || images_loading) {
        cui_request_wakeup(ui, 0.033f);
    } else if (title_running > 0 || app->models.loading_agy || app->models.loading_claude ||
               mcode_command_catalog_is_loading(&app->commands) ||
               mcode_usage_tracker_is_loading(&app->usage) ||
               mcode_cli_updates_is_busy(&app->cli_updates)) {
        cui_request_wakeup(ui, 0.1f);
    } else if (any_finished || catalog_updated || cmds_updated || usage_updated || cli_updates_changed) {
        cui_request_redraw(ui);
    }

    double now = mcode_now_mono();

    /* Live OS filesystem watcher: keep workspace git changes, file tree & open tabs fresh */
    sync_workspace_fs_watch(app);
    if (app->fs_watch) {
        mcode_mutex_lock(&app->fs_watch_mu);
        uint64_t dirty_seq = app->fs_watch_dirty_seq;
        double last_ev = app->fs_watch_last_event_mono;
        mcode_mutex_unlock(&app->fs_watch_mu);

        if (dirty_seq != app->fs_watch_handled_seq && !local_commit_running) {
            double since_ev = now - last_ev;
            double since_ref = now - app->last_fs_refresh_at;
            if (since_ev >= 0.25 && since_ref >= 0.6) {
                app->fs_watch_handled_seq = dirty_seq;
                app->last_fs_refresh_at = now;
                mcode_ui_refresh_workspace_git(app);
                mcode_ui_sync_open_file_tabs(app, NULL);
                cui_request_redraw(ui);
            } else {
                double rem_ev = 0.25 - since_ev;
                double rem_ref = 0.6 - since_ref;
                double rem = rem_ev > rem_ref ? rem_ev : rem_ref;
                if (rem < 0.05) rem = 0.05;
                if (rem > 0.6) rem = 0.6;
                cui_request_wakeup(ui, (float)rem);
            }
        } else if (!app->fs_watch_can_wake) {
            cui_request_wakeup(ui, 0.75f);
        }
    }

    /* Refresh active project's Git changes & files when the window regains focus */
    if (app->chrome && app->chrome->focus_generation != app->last_focus_generation) {
        app->last_focus_generation = app->chrome->focus_generation;
        if (!app->chrome->env_screenshot_mode && (now - app->last_focus_refresh_at) >= 0.4) {
            app->last_focus_refresh_at = now;
            if (app->store.project_count > 0 || mcode_store_selected_thread(&app->store)) {
                mcode_ui_refresh_workspace_git(app);
                mcode_ui_sync_open_file_tabs(app, NULL);
            }
            if ((now - app->usage_checked_at) >= 60.0) {
                mcode_usage_tracker_refresh(&app->usage, &app->cli_status);
                app->usage_checked_at = now;
            }
            /* Re-verify local CLI versions on focus if updates were pending (e.g. upgraded in external shell). */
            if (mcode_cli_updates_available_count(&app->cli_updates) > 0 &&
                (now - app->cli_updates_local_recheck_at) >= 15.0) {
                mcode_cli_updates_check_all(&app->cli_updates, &app->cli_status, true);
                app->cli_updates_local_recheck_at = now;
            }
        }
    }

    /* Refresh CLI availability periodically when settings dialog closes or every 30s */
    if (now - app->cli_checked_at > 30.0) {
        mcode_cli_status prev_clis = app->cli_status;
        mcode_agent_detect_clis(app_chrome_settings(app->chrome), &app->cli_status);
        app->cli_install_plans_ready = false;
        app->detected_editor = mcode_editor_detect();
        app->cli_checked_at = now;
        if (!(app->chrome && app->chrome->env_screenshot_mode) &&
            ((app->cli_status.available[APP_AGENT_AGY] &&
              (!prev_clis.available[APP_AGENT_AGY] || !app->models.loaded_agy)) ||
             (app->cli_status.available[APP_AGENT_CLAUDE] &&
              (!prev_clis.available[APP_AGENT_CLAUDE] || !app->models.loaded_claude)))) {
            mcode_model_catalog_refresh(&app->models, &app->cli_status);
            mcode_command_catalog_invalidate(&app->commands, APP_AGENT_COUNT);
        }
        if (!(app->chrome && app->chrome->env_screenshot_mode)) {
            for (int i = 0; i < APP_AGENT_COUNT; ++i) {
                bool avail = app->cli_status.available[i];
                bool had = prev_clis.available[i];
                bool path_changed = (strcmp(app->cli_status.resolved_path[i],
                                            prev_clis.resolved_path[i]) != 0);
                if (avail && !had) {
                    mcode_usage_tracker_refresh_agent(&app->usage, &app->cli_status,
                                                      (app_agent_kind)i);
                }
                if (avail != had || path_changed) {
                    mcode_cli_updates_check_agent(&app->cli_updates, &app->cli_status,
                                                  (app_agent_kind)i, false);
                    mcode_command_catalog_invalidate(&app->commands, (app_agent_kind)i);
                }
            }
        }
    }

    /* Refresh provider usage quotas periodically (every 5 minutes) */
    if (!(app->chrome && app->chrome->env_screenshot_mode) &&
        (now - app->usage_checked_at) >= 300.0) {
        mcode_usage_tracker_refresh(&app->usage, &app->cli_status);
        app->usage_checked_at = now;
    }

    /* Re-check provider CLI updates periodically (every 4 hours) */
    if (!(app->chrome && app->chrome->env_screenshot_mode) &&
        (now - app->cli_updates_checked_at) >= 14400.0) {
        mcode_cli_updates_check_all(&app->cli_updates, &app->cli_status, false);
        app->cli_updates_checked_at = now;
    }

    /* Debounced atomic save of workspace state + periodic streaming checkpoints */
    bool want_dirty_save = app->state_dirty && (now - app->state_dirty_since) >= 0.45;
    bool want_stream_save = app->stream_dirty && (now - app->last_state_save_mono) >= 2.0;
    if ((want_dirty_save || want_stream_save) && app->state_path[0] &&
        now >= app->state_save_retry_after) {
        if (mcode_store_save(&app->store, app->state_path)) {
            app->state_dirty = false;
            app->stream_dirty = false;
            app->last_state_save_mono = now;
            app->state_save_fail_count = 0;
            app->state_save_retry_after = 0.0;
        } else {
            app->state_dirty = true;
            app->state_save_fail_count++;
            double backoff = app->state_save_fail_count == 1 ? 2.0
                           : app->state_save_fail_count == 2 ? 5.0 : 15.0;
            app->state_save_retry_after = now + backoff;
            if (app->state_save_fail_count == 1 && ui) {
                app_chrome_notify(app->chrome, ui,
                                  "Could not save workspace state — check app.log",
                                  CUI_TONE_DANGER);
            }
        }
    }
    if (app->remote_config_dirty && (now - app->remote_config_dirty_since) >= 0.45) {
        app->remote_config_dirty = false;
        mcode_ui_flush_dirty_remote_projects(app, ui);
    }

    if (out_running_count) *out_running_count = running;
}

static void draw_status_attention_pill(mcode_app *app, cui_ctx *ui);

void mcode_ui_mobile_run_clear(mcode_app *app, mcode_run_target_kind target) {
    if (!app) return;
    if (target != MCODE_RUN_TARGET_NONE && app->mobile_run.target != target) return;
    free(app->mobile_run.error_log);
    memset(&app->mobile_run, 0, sizeof app->mobile_run);
}

void mcode_ui_mobile_run_set_running(mcode_app *app, mcode_run_target_kind target, const char *stage) {
    if (!app) return;
    mcode_mobile_run_status *mr = &app->mobile_run;
    free(mr->error_log);
    mr->error_log = NULL;
    mr->state = MCODE_RUN_STATUS_RUNNING;
    mr->target = target;
    snprintf(mr->text, sizeof mr->text, "%s",
             (stage && stage[0])
                 ? stage
                 : (target == MCODE_RUN_TARGET_IOS ? "Running iOS app..." : "Running Android app..."));
    mr->detail[0] = '\0';
    mr->action_path[0] = '\0';
    mr->finished_at = 0.0;
    mr->copied_at = 0.0;
}

void mcode_ui_mobile_run_set_success(mcode_app *app, cui_ctx *ui, mcode_run_target_kind target,
                                     const char *text, const char *detail, const char *reveal_path) {
    if (!app) return;
    mcode_mobile_run_status *mr = &app->mobile_run;
    free(mr->error_log);
    mr->error_log = NULL;
    mr->state = MCODE_RUN_STATUS_SUCCESS;
    mr->target = target;
    snprintf(mr->text, sizeof mr->text, "%s", (text && text[0]) ? text : "Launched successfully");
    snprintf(mr->detail, sizeof mr->detail, "%s", detail ? detail : "");
    snprintf(mr->action_path, sizeof mr->action_path, "%s", reveal_path ? reveal_path : "");
    mr->finished_at = (reveal_path && reveal_path[0]) ? 0.0 : (ui ? cui_time(ui) : 0.0);
    mr->copied_at = 0.0;
    if (ui && (!reveal_path || !reveal_path[0])) cui_request_wakeup(ui, 2.01f);
}

void mcode_ui_mobile_run_set_error(mcode_app *app, mcode_run_target_kind target,
                                   const char *label, const char *summary, const char *full_log) {
    if (!app) return;
    mcode_mobile_run_status *mr = &app->mobile_run;
    free(mr->error_log);
    mr->error_log = NULL;
    mr->state = MCODE_RUN_STATUS_ERROR;
    mr->target = target;
    snprintf(mr->text, sizeof mr->text, "%s",
             (label && label[0])
                 ? label
                 : (target == MCODE_RUN_TARGET_IOS ? "iOS run failed" : "Android run failed"));
    snprintf(mr->detail, sizeof mr->detail, "%s", summary ? summary : "");
    mr->action_path[0] = '\0';
    const char *src = (full_log && full_log[0]) ? full_log : (mr->detail[0] ? mr->detail : mr->text);
    size_t slen = strlen(src);
    mr->error_log = (char *)malloc(slen + 1);
    if (mr->error_log) memcpy(mr->error_log, src, slen + 1);
    mr->finished_at = 0.0;
    mr->copied_at = 0.0;
}

void mcode_ui_draw_status_mobile_run(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui) return;
    mcode_mobile_run_status *mr = &app->mobile_run;

    if (mr->state != MCODE_RUN_STATUS_ERROR && cui_popover_is_open(ui, "mcode-mobile-run-pop")) {
        cui_popover_close(ui, "mcode-mobile-run-pop");
    }
    if (mr->state == MCODE_RUN_STATUS_IDLE) return;

    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    float text_sz = cui_theme_get(ui)->text_sm;
    cui_color fg_col = cui_color_of(ui, CUI_COLOR_FOREGROUND);

    if (mr->state == MCODE_RUN_STATUS_SUCCESS) {
        cui_color ok_col = cui_color_of(ui, CUI_COLOR_SUCCESS);
        if (mr->action_path[0]) {
            cui_vec2 mp = cui_mouse_pos(ui);
            cui_rect rev_r = cui_get_rect(ui, cui_make_id(ui, "sb-mobile-run-reveal"));
            bool rev_hov = rev_r.w > 0.0f &&
                           mp.x >= rev_r.x && mp.x <= rev_r.x + rev_r.w &&
                           mp.y >= rev_r.y && mp.y <= rev_r.y + rev_r.h;
            bool rev_prs = rev_hov && cui_mouse_down(ui, CUI_MOUSE_LEFT);

            cui_rect close_r = cui_get_rect(ui, cui_make_id(ui, "sb-mobile-run-close"));
            bool close_hov = close_r.w > 0.0f &&
                             mp.x >= close_r.x && mp.x <= close_r.x + close_r.w &&
                             mp.y >= close_r.y && mp.y <= close_r.y + close_r.h;
            bool close_prs = close_hov && cui_mouse_down(ui, CUI_MOUSE_LEFT);

            cui_color wrap_bg = cui_alpha(ok_col, dark ? 0.14f : 0.10f);
            cui_color rev_bg = rev_prs ? cui_alpha(ok_col, dark ? 0.28f : 0.20f)
                             : rev_hov ? cui_alpha(ok_col, dark ? 0.18f : 0.13f)
                                       : CUI_RGBA(0x00000001u);
            cui_color close_bg = close_prs ? cui_alpha(ok_col, dark ? 0.28f : 0.20f)
                               : close_hov ? cui_alpha(ok_col, dark ? 0.18f : 0.13f)
                                           : CUI_RGBA(0x00000001u);
            bool reveal_now = false;
            bool dismiss_now = false;
            cui_row(ui, .id = "sb-mobile-run-wrap", .align = CUI_ALIGN_CENTER,
                    .height = CUI_PX(22), .pad = 0, .gap = 0, .radius = 4.0f, .bg = wrap_bg) {
                cui_card_begin(ui, &(cui_card_opts){
                    .id = "sb-mobile-run",
                    .dir = CUI_ROW,
                    .align = CUI_ALIGN_CENTER,
                    .height = CUI_PX(22),
                    .max_width = 220.0f,
                    .pad_x = 7,
                    .pad_y = 1,
                    .gap = 5,
                    .border = -1.0f,
                    .radius = 4.0f,
                    .bg = CUI_RGBA(0x00000001u),
                });
                cui_icon(ui, CUI_ICON_CHECK, 11.5f, ok_col);
                cui_text(ui, mr->text[0] ? mr->text : "Built release AAB",
                         .font = CUI_FONT_MEDIUM, .size = text_sz, .color = fg_col, .nowrap = true);
                cui_card_end(ui);

                cui_box(ui, .width = CUI_PX(1), .height = CUI_PX(11),
                        .bg = cui_alpha(ok_col, dark ? 0.30f : 0.24f)) {}

                bool rev_clk = cui_card_begin(ui, &(cui_card_opts){
                    .id = "sb-mobile-run-reveal",
                    .dir = CUI_ROW,
                    .align = CUI_ALIGN_CENTER,
                    .height = CUI_PX(22),
                    .pad_x = 6,
                    .pad_y = 1,
                    .gap = 4,
                    .hoverable = true,
                    .border = -1.0f,
                    .radius = 4.0f,
                    .bg = rev_bg,
                });
                cui_text(ui, app_reveal_in_file_manager_label(),
                         .font = CUI_FONT_MEDIUM, .size = text_sz,
                         .color = rev_hov ? fg_col : ok_col, .nowrap = true);
                cui_card_end(ui);
                cui_tooltip(ui, mr->action_path);
                if (rev_clk) reveal_now = true;

                bool close_clk = cui_card_begin(ui, &(cui_card_opts){
                    .id = "sb-mobile-run-close",
                    .dir = CUI_ROW,
                    .align = CUI_ALIGN_CENTER,
                    .width = CUI_PX(20),
                    .height = CUI_PX(22),
                    .pad_x = 5,
                    .pad_y = 1,
                    .gap = 0,
                    .hoverable = true,
                    .border = -1.0f,
                    .radius = 4.0f,
                    .bg = close_bg,
                });
                cui_icon(ui, CUI_ICON_X, 10.5f,
                         close_hov ? fg_col : cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY));
                cui_card_end(ui);
                cui_tooltip(ui, "Dismiss");
                if (close_clk) dismiss_now = true;
            }
            if (reveal_now) {
                (void)mcode_ui_android_reveal_file(mr->action_path);
                dismiss_now = true;
            }
            if (dismiss_now) {
                mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_NONE);
                cui_request_redraw(ui);
            }
            return;
        }

        if (mr->finished_at <= 0.0) mr->finished_at = cui_time(ui);
        double elapsed = cui_time(ui) - mr->finished_at;
        if (elapsed >= 2.0) {
            mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_NONE);
            return;
        }
        cui_request_wakeup(ui, (float)(2.0 - elapsed) + 0.01f);

        cui_card_begin(ui, &(cui_card_opts){
            .id = "sb-mobile-run",
            .dir = CUI_ROW,
            .align = CUI_ALIGN_CENTER,
            .height = CUI_PX(22),
            .pad_x = 7,
            .pad_y = 1,
            .gap = 5,
            .border = -1.0f,
            .radius = 4.0f,
            .bg = cui_alpha(ok_col, dark ? 0.14f : 0.10f),
        });
        cui_icon(ui, CUI_ICON_CHECK, 11.5f, ok_col);
        cui_text(ui, mr->text[0] ? mr->text : "Launched successfully",
                 .font = CUI_FONT_MEDIUM, .size = text_sz, .color = fg_col, .nowrap = true);
        cui_card_end(ui);
        return;
    }

    if (mr->state == MCODE_RUN_STATUS_RUNNING) {
        cui_card_begin(ui, &(cui_card_opts){
            .id = "sb-mobile-run",
            .dir = CUI_ROW,
            .align = CUI_ALIGN_CENTER,
            .height = CUI_PX(22),
            .max_width = 280.0f,
            .pad_x = 7,
            .pad_y = 1,
            .gap = 5,
            .border = -1.0f,
            .radius = 4.0f,
            .bg = cui_alpha(fg_col, dark ? 0.06f : 0.045f),
        });
        cui_spinner(ui, 10.0f);
        cui_text(ui, mr->text, .font = CUI_FONT_MEDIUM, .size = text_sz,
                 .color = cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY), .nowrap = true);
        cui_card_end(ui);
        return;
    }

    /* MCODE_RUN_STATUS_ERROR: persistent pill with popover + copy all errors + X dismiss */
    bool open = cui_popover_is_open(ui, "mcode-mobile-run-pop");
    cui_color err_col = cui_color_of(ui, CUI_COLOR_DANGER);
    cui_vec2 mp = cui_mouse_pos(ui);

    cui_rect main_r = cui_get_rect(ui, cui_make_id(ui, "sb-mobile-run"));
    bool main_hov = main_r.w > 0.0f &&
                    mp.x >= main_r.x && mp.x <= main_r.x + main_r.w &&
                    mp.y >= main_r.y && mp.y <= main_r.y + main_r.h;
    bool main_prs = main_hov && cui_mouse_down(ui, CUI_MOUSE_LEFT);

    cui_rect close_r = cui_get_rect(ui, cui_make_id(ui, "sb-mobile-run-close"));
    bool close_hov = close_r.w > 0.0f &&
                     mp.x >= close_r.x && mp.x <= close_r.x + close_r.w &&
                     mp.y >= close_r.y && mp.y <= close_r.y + close_r.h;
    bool close_prs = close_hov && cui_mouse_down(ui, CUI_MOUSE_LEFT);

    cui_color wrap_bg = cui_alpha(err_col, dark ? 0.14f : 0.10f);
    cui_color main_bg = main_prs ? cui_alpha(err_col, dark ? 0.24f : 0.18f)
                      : (open || main_hov) ? cui_alpha(err_col, dark ? 0.15f : 0.10f)
                                           : CUI_RGBA(0x00000001u);
    cui_color close_bg = close_prs ? cui_alpha(err_col, dark ? 0.28f : 0.20f)
                       : close_hov ? cui_alpha(err_col, dark ? 0.18f : 0.12f)
                                   : CUI_RGBA(0x00000001u);

    bool dismiss_now = false;
    cui_row(ui, .id = "sb-mobile-run-wrap", .align = CUI_ALIGN_CENTER,
            .height = CUI_PX(22), .pad = 0, .gap = 0, .radius = 4.0f, .bg = wrap_bg) {
        bool clicked = cui_card_begin(ui, &(cui_card_opts){
            .id = "sb-mobile-run",
            .dir = CUI_ROW,
            .align = CUI_ALIGN_CENTER,
            .height = CUI_PX(22),
            .max_width = 240.0f,
            .pad_x = 7,
            .pad_y = 1,
            .gap = 5,
            .hoverable = true,
            .border = -1.0f,
            .radius = 4.0f,
            .bg = main_bg,
        });
        cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 11.5f, err_col);
        cui_text(ui, mr->text, .font = CUI_FONT_MEDIUM, .size = text_sz,
                 .color = fg_col, .nowrap = true);
        cui_card_end(ui);

        if (!open) {
            cui_tooltip(ui, mr->detail[0] ? mr->detail : "Click to view errors");
        }
        if (clicked) {
            cui_popover_toggle(ui, "mcode-mobile-run-pop");
        }

        cui_popover(ui, "mcode-mobile-run-pop", .placement = CUI_PLACE_TOP_END,
                    .width = 460, .pad = 12, .gap = 8) {
            const char *title = (strncmp(mr->text, "AAB", 3) == 0)
                ? "Release AAB Build Errors"
                : (mr->target == MCODE_RUN_TARGET_IOS ? "iOS Run Errors" : "Android Run Errors");
            const char *full_err = (mr->error_log && mr->error_log[0])
                ? mr->error_log
                : (mr->detail[0] ? mr->detail : mr->text);
            bool copied = (mr->copied_at > 0.0 && (cui_time(ui) - mr->copied_at) < 1.6);
            if (copied) {
                cui_request_wakeup(ui, (float)(1.6 - (cui_time(ui) - mr->copied_at)) + 0.01f);
            }
            cui_column(ui, .width = CUI_FILL, .gap = 8) {
                cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 14.0f, CUI_COLOR_DANGER);
                    cui_text(ui, title, .font = CUI_FONT_MEDIUM, .size = 13.0f,
                             .color = CUI_COLOR_FOREGROUND, .nowrap = true);
                    cui_spacer(ui);
                    cui_box(ui, .id = "sb-run-err-copy") {
                        if (cui_icon_button(ui, copied ? CUI_ICON_CHECK : CUI_ICON_COPY,
                                            .size = CUI_SIZE_SM,
                                            .variant = CUI_BUTTON_GHOST,
                                            .color = copied ? CUI_COLOR_SUCCESS : CUI_COLOR_TEXT_SECONDARY,
                                            .tooltip = copied ? "Copied" : "Copy all errors")) {
                            cui_clipboard_set(ui, full_err);
                            mr->copied_at = cui_time(ui);
                            cui_request_wakeup(ui, 1.61f);
                        }
                    }
                }
                cui_column(ui, .id = "sb-run-err-scroll", .width = CUI_FILL,
                           .max_height = 280.0f, .scroll_y = true,
                           .pad = 10, .radius = 8.0f,
                           .bg = CUI_COLOR_SURFACE_MUTED,
                           .border = 1.0f, .border_color = CUI_COLOR_BORDER) {
                    cui_text(ui, full_err, .font = CUI_FONT_MONO, .size = 11.5f,
                             .color = CUI_COLOR_FOREGROUND, .width = CUI_FILL,
                             .selectable = true);
                }
            }
        }

        bool close_clk = cui_card_begin(ui, &(cui_card_opts){
            .id = "sb-mobile-run-close",
            .dir = CUI_ROW,
            .align = CUI_ALIGN_CENTER,
            .width = CUI_PX(20),
            .height = CUI_PX(22),
            .pad_x = 5,
            .pad_y = 1,
            .gap = 0,
            .hoverable = true,
            .border = -1.0f,
            .radius = 4.0f,
            .bg = close_bg,
        });
        cui_icon(ui, CUI_ICON_X, 10.5f,
                 close_hov ? fg_col : cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY));
        cui_card_end(ui);
        cui_tooltip(ui, "Dismiss error");
        if (close_clk) dismiss_now = true;
    }

    if (dismiss_now) {
        cui_popover_close(ui, "mcode-mobile-run-pop");
        mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_NONE);
    }
}

static void draw_status_bar(mcode_app *app, cui_ctx *ui, mcode_thread *thread) {
    cui_box(ui, .width = CUI_FILL, .bg = mcode_ui_chrome_bg(ui)) {
        cui_status_bar(ui, "mcode-status") {
            mcode_ui_draw_status_usage(app, ui, thread);
            draw_status_attention_pill(app, ui);

            cui_status_bar_spacer(ui);

            mcode_ui_draw_status_mobile_run(app, ui);
            mcode_ui_draw_status_cli_updates(app, ui);
        }
    }
}

enum {
    TOPBAR_ICON_SIDEBAR_OPEN = 0,
    TOPBAR_ICON_SIDEBAR_CLOSED,
    TOPBAR_ICON_ACTIONS,
    TOPBAR_ICON_BOTTOM_PANEL,
    TOPBAR_ICON_RIGHT_PANEL,
};

typedef struct {
    int kind;
    bool active;
    bool hovered;
    bool pressed;
} topbar_icon_paint;

static void paint_topbar_icon_btn(cui_ctx *ui, cui_rect r, void *user) {
    const topbar_icon_paint *p = (const topbar_icon_paint *)user;
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);

    if (p->active) {
        cui_color fill = cui_alpha(fg, dark ? (p->hovered ? 0.13f : 0.09f)
                                            : (p->hovered ? 0.10f : 0.07f));
        cui_color bdr = cui_alpha(fg, dark ? 0.12f : 0.10f);
        cui_draw_rect_border(ui, r, CUI_CORNERS(7.0f), fill, bdr, 1.0f);
    } else if (p->pressed || p->hovered) {
        cui_color fill = cui_alpha(fg, p->pressed ? 0.10f : 0.06f);
        cui_draw_rect(ui, r, CUI_CORNERS(7.0f), fill);
    }

    cui_color stroke = p->active
        ? fg
        : (p->hovered ? cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY)
                      : cui_color_of(ui, CUI_COLOR_TEXT_MUTED));
    cui_color clear = { 0, 0, 0, 0 };
    float t = 1.35f;

    if (p->kind == TOPBAR_ICON_ACTIONS) {
        float w = 14.0f, h = 14.0f;
        float x = floorf(r.x + (r.w - w) * 0.5f) + 0.5f;
        float y = floorf(r.y + (r.h - h) * 0.5f) + 0.5f;
        cui_draw_rect_border(ui, (cui_rect){ x, y, w, h }, CUI_CORNERS(3.2f), clear, stroke, t);
        cui_draw_line(ui, (cui_vec2){ x + 3.4f, y + 4.2f }, (cui_vec2){ x + w - 3.4f, y + 4.2f }, t, stroke);
        cui_draw_line(ui, (cui_vec2){ x + 3.4f, y + 7.0f }, (cui_vec2){ x + w - 3.4f, y + 7.0f }, t, stroke);
        cui_draw_line(ui, (cui_vec2){ x + 3.4f, y + 9.8f }, (cui_vec2){ x + w - 3.4f, y + 9.8f }, t, stroke);
        return;
    }

    float w = 15.0f, h = 13.0f;
    float x = floorf(r.x + (r.w - w) * 0.5f) + 0.5f;
    float y = floorf(r.y + (r.h - h) * 0.5f) + 0.5f;
    cui_draw_rect_border(ui, (cui_rect){ x, y, w, h }, CUI_CORNERS(3.0f), clear, stroke, t);

    if (p->kind == TOPBAR_ICON_SIDEBAR_OPEN || p->kind == TOPBAR_ICON_SIDEBAR_CLOSED) {
        float sx = x + 4.8f;
        cui_draw_line(ui, (cui_vec2){ sx, y + 1.0f }, (cui_vec2){ sx, y + h - 1.0f }, t, stroke);
        float cy = y + h * 0.5f;
        if (p->kind == TOPBAR_ICON_SIDEBAR_OPEN) {
            cui_vec2 chev[3] = {
                { x + 10.8f, cy - 2.4f },
                { x + 8.3f,  cy },
                { x + 10.8f, cy + 2.4f },
            };
            cui_draw_polyline(ui, chev, 3, 1.25f, stroke, false);
        } else {
            cui_vec2 chev[3] = {
                { x + 8.6f,  cy - 2.4f },
                { x + 11.1f, cy },
                { x + 8.6f,  cy + 2.4f },
            };
            cui_draw_polyline(ui, chev, 3, 1.25f, stroke, false);
        }
    } else if (p->kind == TOPBAR_ICON_BOTTOM_PANEL) {
        float sy = y + h - 4.2f;
        cui_draw_line(ui, (cui_vec2){ x + 1.0f, sy }, (cui_vec2){ x + w - 1.0f, sy }, t, stroke);
    } else if (p->kind == TOPBAR_ICON_RIGHT_PANEL) {
        float sx = x + w - 4.8f;
        cui_draw_line(ui, (cui_vec2){ sx, y + 1.0f }, (cui_vec2){ sx, y + h - 1.0f }, t, stroke);
    }
}

static bool draw_topbar_icon_btn(cui_ctx *ui, const char *id, int kind, bool active,
                                 const char *tooltip, const char *shortcut) {
    cui_id cid = cui_make_id(ui, id);
    cui_rect prev = cui_get_rect(ui, cid);
    cui_vec2 mp = cui_mouse_pos(ui);
    bool hov = prev.w > 0.0f &&
               mp.x >= prev.x && mp.x <= prev.x + prev.w &&
               mp.y >= prev.y && mp.y <= prev.y + prev.h;
    bool prs = hov && cui_mouse_down(ui, CUI_MOUSE_LEFT);
    topbar_icon_paint spec = { kind, active, hov, prs };
    cui_canvas_result cr = cui_canvas(ui, id, CUI_PX(28), CUI_PX(28),
                                      paint_topbar_icon_btn, &spec, sizeof spec);
    if (tooltip && tooltip[0]) {
        if (shortcut && shortcut[0]) {
            char tip[160];
            snprintf(tip, sizeof tip, "%s  (%s)", tooltip, shortcut);
            cui_tooltip(ui, tip);
        } else {
            cui_tooltip(ui, tooltip);
        }
    }
    return cr.clicked;
}

static void handle_topbar_drag_zone(mcode_app *app, cui_ctx *ui, const char *id,
                                    cui_size width) {
    cui_canvas_result cr = cui_canvas(ui, id, width, CUI_FILL, NULL, NULL, 0);
    if (cr.hovered && cui_mouse_clicked(ui, CUI_MOUSE_LEFT)) {
        void *native = cui_app_ui(NULL) ? cui_app_native_window(NULL) : NULL;
        const char *backend = cui_app_ui(NULL) ? cui_app_backend(NULL) : NULL;
        double now = cui_time(ui);
        if (app->titlebar_last_click_at > 0.0 && (now - app->titlebar_last_click_at) < 0.32) {
            app->titlebar_last_click_at = 0.0;
            app_window_titlebar_double_click(native, backend);
        } else {
            app->titlebar_last_click_at = now;
            app_window_start_drag(native, backend);
            cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        }
    }
}

static cui_color project_badge_color(const char *name) {
    static const uint32_t k_palette[] = {
        0x0099b8ffu, /* cyan / teal */
        0x2f7cf6ffu, /* blue */
        0x7c5cf6ffu, /* violet */
        0x159e6dffu, /* emerald */
        0xd98218ffu, /* amber */
        0xd9467bffu, /* rose */
        0x4f66f0ffu, /* indigo */
    };
    uint32_t h = 2166136261u;
    if (name) {
        for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
            h ^= (uint32_t)(*p);
            h *= 16777619u;
        }
    }
    return CUI_RGBA(k_palette[h % (sizeof k_palette / sizeof k_palette[0])]);
}

void mcode_ui_draw_project_badge(cui_ctx *ui, const char *name, float size) {
    char letter[2] = "P";
    if (name) {
        for (const char *p = name; *p; ++p) {
            if (isalnum((unsigned char)*p)) {
                letter[0] = (char)toupper((unsigned char)*p);
                break;
            }
        }
    }
    cui_box(ui, .width = CUI_PX(size), .height = CUI_PX(size), .radius = size * 0.5f,
            .bg = project_badge_color(name),
            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        cui_text(ui, letter, .font = CUI_FONT_MEDIUM, .size = size * 0.56f,
                 .color = CUI_RGBA(0xffffffffu), .nowrap = true);
    }
}

#ifdef __APPLE__
#define MCODE_MOD_STR "Cmd"
#else
#define MCODE_MOD_STR "Ctrl"
#endif

static void draw_topbar_left_controls(mcode_app *app, cui_ctx *ui, bool fill_width) {
    void *native = cui_app_ui(NULL) ? cui_app_native_window(NULL) : NULL;
    const char *backend = cui_app_ui(NULL) ? cui_app_backend(NULL) : NULL;
    float left_inset = app_window_titlebar_left_inset(native, backend);
    float pad_left = left_inset > 10.0f ? left_inset : 10.0f;

    int prev_idx = nav_history_find_prev(app);
    int next_idx = nav_history_find_next(app);

    cui_row(ui, .width = fill_width ? CUI_FILL : CUI_FIT, .height = CUI_PX(40),
            .pad_left = pad_left, .pad_right = 8, .gap = 4,
            .align = CUI_ALIGN_CENTER) {
        if (draw_topbar_icon_btn(ui, "tb-sidebar",
                                 app->store.show_sidebar ? TOPBAR_ICON_SIDEBAR_OPEN
                                                         : TOPBAR_ICON_SIDEBAR_CLOSED,
                                 false,
                                 app->store.show_sidebar ? "Hide Sidebar" : "Show Sidebar",
                                 MCODE_MOD_STR " B")) {
            mcode_app_action_toggle_sidebar(ui, app);
        }

        cui_row(ui, .pad_left = 4, .pad_right = 4, .gap = 0, .align = CUI_ALIGN_CENTER) {
            cui_text(ui, "M", .font = CUI_FONT_MEDIUM, .size = 13.5f,
                     .color = CUI_COLOR_FOREGROUND, .nowrap = true);
            cui_text(ui, "code", .font = CUI_FONT_BODY, .size = 13.5f,
                     .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        }

        if (fill_width) {
            handle_topbar_drag_zone(app, ui, "tb-drag-left", CUI_FILL);
        } else {
            cui_gap(ui, 4);
        }

        cui_row(ui, .gap = 0, .align = CUI_ALIGN_CENTER) {
            if (cui_icon_button(ui, CUI_ICON_ARROW_LEFT, .size = CUI_SIZE_SM,
                                .variant = CUI_BUTTON_GHOST,
                                .width = CUI_PX(26),
                                .disabled = (prev_idx < 0),
                                .color = (prev_idx >= 0) ? CUI_COLOR_TEXT_SECONDARY
                                                         : CUI_COLOR_TEXT_MUTED,
                                .tooltip = "Previous Thread")) {
                nav_history_jump(app, ui, prev_idx);
            }
            if (cui_icon_button(ui, CUI_ICON_ARROW_RIGHT, .size = CUI_SIZE_SM,
                                .variant = CUI_BUTTON_GHOST,
                                .width = CUI_PX(26),
                                .disabled = (next_idx < 0),
                                .color = (next_idx >= 0) ? CUI_COLOR_TEXT_SECONDARY
                                                         : CUI_COLOR_TEXT_MUTED,
                                .tooltip = "Next Thread")) {
                nav_history_jump(app, ui, next_idx);
            }
        }
    }
}

static bool draw_actions_pop_item(cui_ctx *ui, const char *id, const char *icon,
                                  const char *label, const char *shortcut, bool disabled) {
    cui_id cid = cui_make_id(ui, id);
    cui_rect r = cui_get_rect(ui, cid);
    cui_vec2 mp = cui_mouse_pos(ui);
    bool hov = !disabled && r.w > 0.0f && mp.x >= r.x && mp.x <= r.x + r.w &&
               mp.y >= r.y && mp.y <= r.y + r.h;
    cui_color bg = hov
        ? cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.08f)
        : CUI_RGBA(0x00000001u);
    cui_color fg = disabled ? CUI_COLOR_TEXT_MUTED : CUI_COLOR_FOREGROUND;
    cui_color ic = disabled ? CUI_COLOR_TEXT_MUTED : CUI_COLOR_TEXT_SECONDARY;

    bool clicked = cui_card_begin(ui, &(cui_card_opts){
        .id = id,
        .dir = CUI_ROW,
        .align = CUI_ALIGN_CENTER,
        .width = CUI_FILL,
        .pad_x = 9,
        .pad_y = 6,
        .gap = 8,
        .hoverable = !disabled,
        .border = -1.0f,
        .radius = 6,
        .bg = bg,
    });
    if (icon && icon[0]) {
        cui_icon(ui, icon, 14, ic);
    }
    cui_text(ui, label, .size = 12.5f, .color = fg, .width = CUI_FILL, .nowrap = true);
    if (shortcut && shortcut[0]) {
        cui_text(ui, shortcut, .size = 11.0f, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
    }
    cui_card_end(ui);
    return !disabled && clicked;
}

static void draw_topbar_android_run_btn(mcode_app *app, cui_ctx *ui) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    bool busy = mcode_ui_android_is_starting_run(app);
    bool hover_blocked = mcode_ui_any_modal_open(app) || app->file_ctx_open;
    cui_id cid = cui_make_id(ui, "tb-android-run");
    cui_rect r = cui_get_rect(ui, cid);
    cui_vec2 mp = cui_mouse_pos(ui);
    bool hov = !hover_blocked && r.w > 0.0f &&
               mp.x >= r.x && mp.x <= r.x + r.w &&
               mp.y >= r.y && mp.y <= r.y + r.h;
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    cui_color ok = cui_color_of(ui, CUI_COLOR_SUCCESS);
    cui_color bg = busy
        ? cui_alpha(ok, dark ? 0.16f : 0.12f)
        : (hov ? cui_alpha(ok, dark ? 0.20f : 0.14f)
               : cui_alpha(ok, dark ? 0.12f : 0.08f));
    cui_color bdr = cui_alpha(ok, hov ? (dark ? 0.45f : 0.38f) : (dark ? 0.28f : 0.24f));

    bool clk = cui_card_begin(ui, &(cui_card_opts){
        .id = "tb-android-run",
        .dir = CUI_ROW,
        .align = CUI_ALIGN_CENTER,
        .height = CUI_PX(26),
        .pad_x = 8,
        .pad_y = 0,
        .gap = 5,
        .hoverable = true,
        .radius = 6.0f,
        .border = 1.0f,
        .border_color = bdr,
        .bg = bg,
    });
    if (busy) {
        cui_spinner(ui, 11.5f);
    } else {
        cui_icon(ui, CUI_ICON_PLAY, 11.5f, ok);
    }
    cui_text(ui, "Run", .font = CUI_FONT_MEDIUM, .size = 12.0f,
             .color = fg, .nowrap = true);
    cui_card_end(ui);
    if (!hover_blocked) {
        bool emu_visible = app->store.show_diff_panel && app->emulator_open && app->emulator_active;
        cui_tooltip(ui, busy ? (emu_visible ? "Cancel Android Run" : "Show Android Run Progress")
                             : "Run Debug App on Android Emulator");
    }
    if (clk && !hover_blocked) {
        mcode_ui_run_android_debug(app, ui);
    }
}

static void draw_topbar_right_controls(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                                       bool fill_width) {
    mcode_project *proj = thread ? mcode_store_find_project(&app->store, thread->project_id) : NULL;
    if (!proj && app->store.selected_project_id[0]) {
        proj = mcode_store_find_project(&app->store, app->store.selected_project_id);
    }

    cui_row(ui, .width = fill_width ? CUI_FILL : CUI_FIT, .height = CUI_PX(40),
            .pad_left = fill_width ? 8 : 0,
            .pad_right = fill_width ? 10 : 0,
            .gap = 4, .align = CUI_ALIGN_CENTER) {
        if (fill_width) {
            handle_topbar_drag_zone(app, ui, "tb-drag-right", CUI_FILL);
        }

        if (mcode_ui_active_android_project_kind(app) != MCODE_ANDROID_PROJ_NONE) {
            draw_topbar_android_run_btn(app, ui);
        }
#ifdef __APPLE__
        if (mcode_ui_active_ios_project_kind(app) != MCODE_IOS_PROJ_NONE) {
            bool ios_dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
            bool ios_busy = mcode_ui_ios_is_starting_run(app);
            bool ios_hover_blocked = mcode_ui_any_modal_open(app) || app->file_ctx_open;
            cui_id icid = cui_make_id(ui, "tb-ios-run");
            cui_rect ir = cui_get_rect(ui, icid);
            cui_vec2 imp = cui_mouse_pos(ui);
            bool ihov = !ios_hover_blocked && ir.w > 0.0f &&
                        imp.x >= ir.x && imp.x <= ir.x + ir.w &&
                        imp.y >= ir.y && imp.y <= ir.y + ir.h;
            cui_color acc = cui_color_of(ui, CUI_COLOR_INFO);
            cui_color ibg = ios_busy
                ? cui_alpha(acc, ios_dark ? 0.16f : 0.12f)
                : (ihov ? cui_alpha(acc, ios_dark ? 0.20f : 0.14f)
                        : cui_alpha(acc, ios_dark ? 0.12f : 0.08f));
            cui_color ibdr = cui_alpha(acc, ihov ? (ios_dark ? 0.45f : 0.38f)
                                                 : (ios_dark ? 0.28f : 0.24f));
            bool iclk = cui_card_begin(ui, &(cui_card_opts){
                .id = "tb-ios-run",
                .dir = CUI_ROW, .align = CUI_ALIGN_CENTER,
                .height = CUI_PX(26), .pad_x = 8, .pad_y = 0, .gap = 5,
                .hoverable = true, .radius = 6.0f,
                .border = 1.0f, .border_color = ibdr, .bg = ibg,
            });
            if (ios_busy) {
                cui_spinner(ui, 11.5f);
            } else {
                cui_icon(ui, CUI_ICON_PLAY, 11.5f, acc);
            }
            cui_text(ui, "iOS", .font = CUI_FONT_MEDIUM, .size = 12.0f,
                     .color = CUI_COLOR_FOREGROUND, .nowrap = true);
            cui_card_end(ui);
            if (!ios_hover_blocked) {
                bool ios_vis = app->store.show_diff_panel && app->ios_open && app->ios_active;
                bool ios_launching = mcode_ui_ios_is_launching(app);
                cui_tooltip(ui, ios_launching
                                ? "Running App on iOS Simulator..."
                                : (ios_busy
                                   ? (ios_vis ? "Cancel iOS Run" : "Show iOS Simulator")
                                   : "Run App on iOS Simulator (Shift+Click to rebuild)"));
            }
            if (iclk && !ios_hover_blocked) {
                if ((cui_key_mods(ui) & CUI_MOD_SHIFT) != 0) mcode_ui_rebuild_ios_app(app, ui);
                else mcode_ui_run_ios_app(app, ui);
            }
        }
#endif

        bool actions_open = cui_popover_is_open(ui, "topbar-actions-pop");
        if (draw_topbar_icon_btn(ui, "tb-actions", TOPBAR_ICON_ACTIONS, actions_open,
                                 thread ? "Thread & Git Actions" : "Workspace Actions", NULL)) {
            cui_popover_toggle(ui, "topbar-actions-pop");
        }

        bool close_actions = false;
        cui_popover(ui, "topbar-actions-pop", .placement = CUI_PLACE_BOTTOM_END,
                    .width = 252, .pad = 6, .gap = 2) {
            cui_column(ui, .width = CUI_FILL, .gap = 2) {
                if (thread) {
                    if (thread->branch[0] || thread->diff_file_count > 0) {
                        cui_row(ui, .width = CUI_FILL, .pad_x = 9, .pad_y = 6, .gap = 6,
                                .align = CUI_ALIGN_CENTER, .wrap = true) {
                            if (thread->branch[0]) {
                                cui_badge(ui, thread->branch, .icon = CUI_ICON_GIT_BRANCH,
                                          .tone = CUI_TONE_NEUTRAL,
                                          .size = CUI_SIZE_SM);
                            }
                            if (thread->diff_file_count > 0) {
                                char dstat[48];
                                snprintf(dstat, sizeof dstat, "+%d -%d",
                                         thread->total_added, thread->total_removed);
                                cui_text(ui, dstat, .font = CUI_FONT_MONO, .size = 11.0f,
                                         .color = CUI_COLOR_TEXT_MUTED, .tabular = true);
                            }
                        }
                        cui_separator(ui);
                    }

                    if ((proj && proj->is_git_repo) || thread->is_worktree) {
                        if (draw_actions_pop_item(ui, "act-commit", CUI_ICON_CHECK,
                                                  "Commit Changes...", MCODE_MOD_STR " Shift C", false)) {
                            mcode_app_action_commit(ui, app);
                            close_actions = true;
                        }
                        bool git_op_busy = mcode_ui_is_git_op_running(app, thread->workdir);
                        if (app->git_sync.valid && strcmp(app->git_workdir, thread->workdir) == 0) {
                            if (!app->git_sync.has_upstream && !app->git_sync.is_unborn &&
                                !app->git_sync.is_detached && app->git_sync.has_remote) {
                                if (draw_actions_pop_item(ui, "act-publish", CUI_ICON_UPLOAD,
                                                          "Publish Branch", NULL, git_op_busy)) {
                                    mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_PUBLISH,
                                                          thread->workdir, false);
                                    close_actions = true;
                                }
                            } else if (app->git_sync.has_upstream &&
                                       (app->git_sync.ahead > 0 || app->git_sync.behind > 0)) {
                                char sync_lbl[64];
                                if (app->git_sync.behind > 0 && app->git_sync.ahead > 0) {
                                    snprintf(sync_lbl, sizeof sync_lbl,
                                             "Sync Changes %d\xe2\x86\x93 %d\xe2\x86\x91",
                                             app->git_sync.behind, app->git_sync.ahead);
                                } else if (app->git_sync.behind > 0) {
                                    snprintf(sync_lbl, sizeof sync_lbl,
                                             "Sync Changes %d\xe2\x86\x93", app->git_sync.behind);
                                } else {
                                    snprintf(sync_lbl, sizeof sync_lbl,
                                             "Sync Changes %d\xe2\x86\x91", app->git_sync.ahead);
                                }
                                if (draw_actions_pop_item(ui, "act-sync", CUI_ICON_REFRESH_CW,
                                                          sync_lbl, NULL, git_op_busy)) {
                                    mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_SYNC,
                                                          thread->workdir, false);
                                    close_actions = true;
                                }
                            }
                        }
                        if (draw_actions_pop_item(ui, "act-pr", CUI_ICON_ARROW_UP_RIGHT,
                                                  "Push & Create PR...", MCODE_MOD_STR " Shift P", git_op_busy)) {
                            mcode_app_action_create_pr(ui, app);
                            close_actions = true;
                        }
                        if (draw_actions_pop_item(ui, "act-git-tools", CUI_ICON_GIT_BRANCH,
                                                  "Branches, Stash & History...", MCODE_MOD_STR " Shift B", false)) {
                            mcode_ui_open_git_tools(app, ui, 0);
                            close_actions = true;
                        }
                        if (draw_actions_pop_item(ui, "act-rdiff", CUI_ICON_REFRESH_CW,
                                                  "Refresh Diff", MCODE_MOD_STR " R", false)) {
                            mcode_app_action_refresh_diff(ui, app);
                            close_actions = true;
                        }
                    } else if (proj && !proj->is_git_repo) {
                        if (draw_actions_pop_item(ui, "act-init-git", CUI_ICON_GIT_BRANCH,
                                                  "Initialize Git Repository", NULL, false)) {
                            char pid[MCODE_ID_MAX];
                            snprintf(pid, sizeof pid, "%s", proj->id);
                            mcode_ui_init_project_git(app, ui, proj);
                            proj = mcode_store_find_project(&app->store, pid);
                            close_actions = true;
                        }
                    }

                    if (draw_actions_pop_item(ui, "act-finder", CUI_ICON_FOLDER_OPEN,
                                              app_open_folder_label(), MCODE_MOD_STR " Shift F", false)) {
                        mcode_app_action_open_folder(ui, app);
                        close_actions = true;
                    }
                    {
                        char ed_lbl[64];
                        mcode_ui_editor_action_label(app, ed_lbl, sizeof ed_lbl);
                        if (draw_actions_pop_item(ui, "act-editor", CUI_ICON_CODE,
                                                  ed_lbl, MCODE_MOD_STR " Shift E", false)) {
                            mcode_app_action_open_in_editor(ui, app);
                            close_actions = true;
                        }
                    }
                    if (!thread->is_draft) {
                        char tid_copy[MCODE_ID_MAX];
                        snprintf(tid_copy, sizeof tid_copy, "%s", thread->id);
                        if (draw_actions_pop_item(ui, "act-rename-thread", CUI_ICON_PENCIL,
                                                  "Rename Thread...", NULL, false)) {
                            mcode_ui_open_rename_thread(app, thread);
                            close_actions = true;
                        }
                        if (draw_actions_pop_item(ui, "act-fork", CUI_ICON_COPY,
                                                  "Fork Thread", NULL, false)) {
                            mcode_ui_fork_thread(app, ui, tid_copy, -1);
                            thread = mcode_store_find_thread(&app->store, tid_copy);
                            close_actions = true;
                        }
                        if (thread && draw_actions_pop_item(ui, "act-export-md", CUI_ICON_DOWNLOAD,
                                                  "Export Thread as Markdown...", NULL, false)) {
                            mcode_ui_export_thread_markdown(app, ui, thread);
                            close_actions = true;
                        }
                        mcode_thread *entry = comparison_thread(app, thread);
                        if (entry && entry->state != MCODE_THREAD_SETTLED) {
                            if (draw_actions_pop_item(ui, "act-settle", CUI_ICON_CIRCLE_CHECK,
                                                      "Mark Thread Settled", NULL, false)) {
                                entry->state = MCODE_THREAD_SETTLED;
                                mcode_ui_mark_dirty(app);
                                close_actions = true;
                            }
                        } else if (thread) {
                            if (draw_actions_pop_item(ui, "act-reopen", CUI_ICON_INBOX,
                                                      "Reopen Thread", NULL, false)) {
                                entry->state = MCODE_THREAD_ACTIVE;
                                mcode_ui_mark_dirty(app);
                                close_actions = true;
                            }
                        }
                    }
                    if (proj) {
                        if (draw_actions_pop_item(ui, "act-qa", CUI_ICON_SLIDERS_HORIZONTAL,
                                                  "Quick Actions...", NULL, false)) {
                            mcode_ui_open_project_actions_for(app, ui, proj->id);
                            close_actions = true;
                        }
                    }
                    if (draw_actions_pop_item(ui, "act-snippets", CUI_ICON_BOOKMARK,
                                              "Prompt Snippets...", NULL, false)) {
                        mcode_ui_open_snippets_dialog(app, ui, 0, NULL);
                        close_actions = true;
                    }
                    cui_separator(ui);
                }

                if (draw_actions_pop_item(ui, "act-android", CUI_ICON_PHONE,
                                          "Android Emulator Preview", MCODE_MOD_STR " Shift M", false)) {
                    mcode_ui_open_android_emulator(app, ui);
                    close_actions = true;
                }
#ifdef __APPLE__
                if (draw_actions_pop_item(ui, "act-ios", CUI_ICON_PHONE,
                                          "iOS Simulator Preview", MCODE_MOD_STR " Shift I", false)) {
                    mcode_ui_open_ios_simulator(app, ui);
                    close_actions = true;
                }
#endif
                if (draw_actions_pop_item(ui, "act-palette", CUI_ICON_COMMAND,
                                          "Command Palette...", MCODE_MOD_STR " K", false)) {
                    app->chrome->palette_open = true;
                    close_actions = true;
                }
                if (draw_actions_pop_item(ui, "act-settings", CUI_ICON_SETTINGS,
                                          "Settings...", MCODE_MOD_STR " ,", false)) {
                    app->chrome->settings_open = true;
                    app->chrome->settings_section = SETTINGS_SECTION_GENERAL;
                    close_actions = true;
                }
            }
        }
        if (close_actions) {
            cui_popover_close(ui, "topbar-actions-pop");
        }

        if (draw_topbar_icon_btn(ui, "tb-terminal", TOPBAR_ICON_BOTTOM_PANEL,
                                 app->store.show_terminal_panel,
                                 "Toggle Terminal", MCODE_MOD_STR " J")) {
            mcode_app_action_toggle_terminal(ui, app);
        }

        char diff_tip[80];
        if (thread && thread->diff_file_count > 0) {
            snprintf(diff_tip, sizeof diff_tip, "Toggle Changes & Files (%d %s)",
                     thread->diff_file_count,
                     thread->diff_file_count == 1 ? "change" : "changes");
        } else {
            snprintf(diff_tip, sizeof diff_tip, "Toggle Changes & Files");
        }
        bool has_project = (thread != NULL || app->store.project_count > 0 ||
                            app->emulator_open || app->ios_open);
        if (draw_topbar_icon_btn(ui, "tb-diff", TOPBAR_ICON_RIGHT_PANEL,
                                 app->store.show_diff_panel && has_project,
                                 diff_tip, MCODE_MOD_STR " D")) {
            mcode_app_action_toggle_diff(ui, app);
        }
    }
}

static void format_single_line_preview(const char *src, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!src) return;
    size_t j = 0;
    bool prev_space = true;
    for (const unsigned char *p = (const unsigned char *)src; *p && j + 1 < cap; ++p) {
        unsigned char c = *p;
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_space) {
                out[j++] = ' ';
                prev_space = true;
            }
        } else if (c >= 0x20) {
            out[j++] = (char)c;
            prev_space = false;
        }
    }
    while (j > 0 && out[j - 1] == ' ') --j;
    out[j] = '\0';
}

static const char *attention_shortcut_label(const mcode_app *app, cui_ctx *ui) {
    if (!app || !app->chrome || !ui) return NULL;
    int kb = app_settings_find_keybinding(&app->chrome->settings, "next_attention");
    if (kb < 0 || kb >= app->chrome->settings.keybinding_count) return NULL;
    cui_key_combo combo = app->chrome->settings.keybindings[kb].combo;
    if (combo.key == CUI_KEY_NONE) return NULL;
    return cui_shortcut_label(ui, combo);
}

static void draw_status_attention_pill(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui) return;

    int running = 0;
    int waiting = 0;
    int working = 0;
    int approvals = 0;
    for (int i = 0; i < app->store.thread_count; ++i) {
        const mcode_thread *t = &app->store.threads[i];
        bool appr = mcode_thread_needs_approval(t);
        bool ques = !appr && mcode_thread_needs_question(t);
        if (t->active_run) {
            ++running;
            if (!appr && !ques) ++working;
        }
        if (appr) {
            ++waiting;
            ++approvals;
        } else if (ques) {
            ++waiting;
        }
    }

    bool open = cui_popover_is_open(ui, "mcode-attention-pop");
    if (running == 0 && waiting == 0 && !open && !app->attention_open_requested) {
        return;
    }

    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    cui_color warn = cui_color_of(ui, CUI_COLOR_WARNING);
    cui_color acc = cui_color_of(ui, app_theme_has_accent(ui) ? CUI_COLOR_ACCENT : CUI_COLOR_INFO);

    cui_id pill_id = cui_make_id(ui, "sb-attention-pill");
    cui_rect prev_r = cui_get_rect(ui, pill_id);
    cui_vec2 mp = cui_mouse_pos(ui);
    bool hov = prev_r.w > 0.0f &&
               mp.x >= prev_r.x && mp.x <= prev_r.x + prev_r.w &&
               mp.y >= prev_r.y && mp.y <= prev_r.y + prev_r.h;
    bool prs = hov && cui_mouse_down(ui, CUI_MOUSE_LEFT);

    cui_color bg;
    cui_color bdr;
    if (waiting > 0) {
        bg = prs ? cui_alpha(warn, dark ? 0.28f : 0.24f)
           : (open || hov) ? cui_alpha(warn, dark ? 0.22f : 0.18f)
                           : cui_alpha(warn, dark ? 0.15f : 0.12f);
        bdr = cui_alpha(warn, dark ? 0.48f : 0.40f);
    } else if (running > 0) {
        bg = prs ? cui_alpha(acc, dark ? 0.24f : 0.19f)
           : (open || hov) ? cui_alpha(acc, dark ? 0.18f : 0.14f)
                           : cui_alpha(acc, dark ? 0.11f : 0.08f);
        bdr = cui_alpha(acc, dark ? 0.34f : 0.26f);
    } else {
        bg = (open || hov) ? cui_color_of(ui, CUI_COLOR_HOVER)
                           : cui_color_of(ui, CUI_COLOR_SURFACE);
        bdr = cui_color_of(ui, CUI_COLOR_BORDER);
    }

    char pill_lbl[64];
    if (waiting > 0 && working > 0) {
        snprintf(pill_lbl, sizeof pill_lbl, "%d running · %d waiting", working, waiting);
    } else if (waiting > 0) {
        snprintf(pill_lbl, sizeof pill_lbl, "%d waiting", waiting);
    } else if (running > 0) {
        snprintf(pill_lbl, sizeof pill_lbl, "%d running", running);
    } else {
        snprintf(pill_lbl, sizeof pill_lbl, "All clear");
    }

    float text_sz = cui_theme_get(ui)->text_sm;
    bool clicked = cui_card_begin(ui, &(cui_card_opts){
        .id = "sb-attention-pill",
        .dir = CUI_ROW,
        .align = CUI_ALIGN_CENTER,
        .height = CUI_PX(22),
        .pad_x = 8,
        .pad_y = 1,
        .gap = 5,
        .hoverable = true,
        .border = 1.0f,
        .border_color = bdr,
        .radius = 11.0f,
        .bg = bg,
    });
    if (waiting > 0) {
        cui_icon(ui, approvals > 0 ? CUI_ICON_SHIELD : CUI_ICON_CIRCLE_HELP, 11.5f, warn);
    } else if (running > 0) {
        cui_spinner(ui, 10.0f);
    } else {
        cui_icon(ui, CUI_ICON_CHECK, 11.5f, cui_color_of(ui, CUI_COLOR_SUCCESS));
    }
    cui_text(ui, pill_lbl, .font = CUI_FONT_MEDIUM, .size = text_sz,
             .color = CUI_COLOR_FOREGROUND, .tabular = true, .nowrap = true);
    cui_icon(ui, open ? CUI_ICON_CHEVRON_DOWN : CUI_ICON_CHEVRON_UP, 10.5f,
             CUI_COLOR_TEXT_SECONDARY);
    cui_card_end(ui);

    const char *sc_lbl = attention_shortcut_label(app, ui);
    if (!open) {
        char tip[160];
        if (sc_lbl && sc_lbl[0]) {
            snprintf(tip, sizeof tip, "Active & waiting agents — Jump to next (%s)", sc_lbl);
        } else {
            snprintf(tip, sizeof tip, "Active & waiting agents");
        }
        cui_tooltip(ui, tip);
    }

    if (clicked) {
        cui_popover_toggle(ui, "mcode-attention-pop");
    }
    if (app->attention_open_requested) {
        app->attention_open_requested = false;
        cui_popover_open(ui, "mcode-attention-pop");
    }

    char jump_tid[MCODE_ID_MAX] = "";
    char approve_tid[MCODE_ID_MAX] = "";
    mcode_approval_decision approve_dec = MCODE_APPROVAL_NONE;
    char dismiss_q_tid[MCODE_ID_MAX] = "";
    char stop_tid[MCODE_ID_MAX] = "";
    bool jump_next = false;
    bool close_pop = false;

    cui_popover(ui, "mcode-attention-pop", .placement = CUI_PLACE_TOP_START,
                .width = 380, .pad = 10, .gap = 6) {
        cui_column(ui, .width = CUI_FILL, .gap = 6) {
            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                cui_text(ui, "Agent Activity", .font = CUI_FONT_MEDIUM, .size = 13.0f,
                         .color = CUI_COLOR_FOREGROUND, .nowrap = true);
                if (waiting > 0) {
                    char wbadge[32];
                    snprintf(wbadge, sizeof wbadge, "%d waiting", waiting);
                    cui_badge(ui, wbadge, .tone = CUI_TONE_WARNING, .size = CUI_SIZE_SM);
                } else if (running > 0) {
                    char rbadge[32];
                    snprintf(rbadge, sizeof rbadge, "%d running", running);
                    cui_badge(ui, rbadge,
                              .tone = app_theme_has_accent(ui) ? CUI_TONE_ACCENT : CUI_TONE_INFO,
                              .size = CUI_SIZE_SM);
                }
                cui_spacer(ui);
                if (waiting > 0 || running > 0) {
                    if (cui_button(ui, "Next", .variant = CUI_BUTTON_GHOST,
                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_ARROW_RIGHT)) {
                        jump_next = true;
                        close_pop = true;
                    }
                    if (sc_lbl && sc_lbl[0]) {
                        char ntip[128];
                        snprintf(ntip, sizeof ntip, "Jump to next waiting agent (%s)", sc_lbl);
                        cui_tooltip(ui, ntip);
                    }
                }
            }

            cui_separator(ui);

            cui_column(ui, .id = "attn-scroll", .width = CUI_FILL, .height = CUI_FIT,
                       .max_height = 352, .scroll_y = true, .gap = 5) {
                if (waiting == 0 && running == 0) {
                    cui_row(ui, .width = CUI_FILL, .pad_y = 10, .gap = 8,
                            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                        cui_icon(ui, CUI_ICON_CHECK, 14.0f, cui_color_of(ui, CUI_COLOR_SUCCESS));
                        cui_text(ui, "All agents are idle.", .size = 12.5f,
                                 .color = CUI_COLOR_TEXT_SECONDARY);
                    }
                }

                if (waiting > 0) {
                    cui_text(ui, "WAITING FOR INPUT", .font = CUI_FONT_MEDIUM, .size = 10.5f,
                             .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                    for (int i = 0; i < app->store.thread_count; ++i) {
                        const mcode_thread *t = &app->store.threads[i];
                        if (!mcode_thread_needs_attention(t)) continue;
                        bool is_appr = mcode_thread_needs_approval(t);
                        bool is_cur = strcmp(app->store.selected_thread_id, t->id) == 0;
                        const mcode_project *p = mcode_store_find_project(&app->store, t->project_id);
                        cui_color tone_col = is_appr ? warn : acc;

                        cui_push_id(ui, t->id);
                        cui_column(ui, .width = CUI_FILL, .pad = 8, .gap = 5, .radius = 8.0f,
                                   .border = 1.0f,
                                   .border_color = cui_alpha(tone_col, dark ? 0.42f : 0.34f),
                                   .bg = cui_alpha(tone_col, dark ? 0.09f : 0.06f)) {
                            cui_id hdr_id = cui_make_id(ui, "attn-hdr");
                            cui_rect hr = cui_get_rect(ui, hdr_id);
                            bool hhov = hr.w > 0.0f &&
                                        mp.x >= hr.x && mp.x <= hr.x + hr.w &&
                                        mp.y >= hr.y && mp.y <= hr.y + hr.h;
                            bool hclk = cui_card_begin(ui, &(cui_card_opts){
                                .id = "attn-hdr",
                                .dir = CUI_ROW,
                                .align = CUI_ALIGN_CENTER,
                                .width = CUI_FILL,
                                .pad_x = 4,
                                .pad_y = 1,
                                .gap = 7,
                                .hoverable = true,
                                .border = -1.0f,
                                .radius = 6.0f,
                                .bg = hhov ? cui_alpha(fg, dark ? 0.07f : 0.05f)
                                           : CUI_RGBA(0x00000001u),
                            });
                            cui_icon(ui, is_appr ? CUI_ICON_SHIELD : CUI_ICON_CIRCLE_HELP,
                                     13.5f, tone_col);
                            cui_column(ui, .width = CUI_FILL, .gap = 1) {
                                cui_text(ui, t->title[0] ? t->title : "Untitled thread",
                                         .font = CUI_FONT_MEDIUM, .size = 12.5f,
                                         .color = CUI_COLOR_FOREGROUND,
                                         .width = CUI_FILL, .nowrap = true);
                                char meta[192] = "";
                                if (p && t->is_worktree && t->branch[0]) {
                                    snprintf(meta, sizeof meta, "%s · %s%s",
                                             p->name, t->branch, is_cur ? " · current" : "");
                                } else if (p) {
                                    snprintf(meta, sizeof meta, "%s%s",
                                             p->name, is_cur ? " · current" : "");
                                } else if (is_cur) {
                                    snprintf(meta, sizeof meta, "current");
                                }
                                if (meta[0]) {
                                    cui_text(ui, meta, .size = 11.0f,
                                             .color = CUI_COLOR_TEXT_MUTED,
                                             .width = CUI_FILL, .nowrap = true);
                                }
                            }
                            mcode_ui_draw_provider_icon(app, ui, t->agent, 13.0f,
                                                        CUI_COLOR_TEXT_SECONDARY);
                            cui_card_end(ui);
                            if (hclk) {
                                snprintf(jump_tid, sizeof jump_tid, "%s", t->id);
                                close_pop = true;
                            }

                            if (is_appr) {
                                const mcode_pending_approval *pa = &t->pending_approval;
                                char prev[200] = "";
                                const char *raw = pa->command[0] ? pa->command
                                                : (pa->reason[0] ? pa->reason
                                                : (pa->title[0] ? pa->title : pa->details));
                                format_single_line_preview(raw, prev, sizeof prev);
                                cui_row(ui, .width = CUI_FILL, .pad_left = 4, .gap = 6,
                                        .align = CUI_ALIGN_CENTER) {
                                    if (pa->tool_name[0]) {
                                        cui_badge(ui, pa->tool_name, .tone = CUI_TONE_WARNING,
                                                  .size = CUI_SIZE_SM);
                                    }
                                    if (prev[0]) {
                                        cui_text(ui, prev,
                                                 .font = pa->command[0] ? CUI_FONT_MONO : CUI_FONT_BODY,
                                                 .size = 11.5f,
                                                 .color = CUI_COLOR_TEXT_SECONDARY,
                                                 .width = CUI_FILL, .nowrap = true);
                                    }
                                }
                                cui_row(ui, .width = CUI_FILL, .pad_left = 4, .gap = 5,
                                        .align = CUI_ALIGN_CENTER, .wrap = true) {
                                    if (cui_button(ui, "Approve###attn-approve",
                                                   .variant = CUI_BUTTON_PRIMARY,
                                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_CHECK)) {
                                        snprintf(approve_tid, sizeof approve_tid, "%s", t->id);
                                        approve_dec = MCODE_APPROVAL_ALLOW_ONCE;
                                    }
                                    if (pa->can_allow_session) {
                                        if (cui_button(ui, "Session###attn-session",
                                                       .variant = CUI_BUTTON_SECONDARY,
                                                       .size = CUI_SIZE_SM, .icon = CUI_ICON_CHECK)) {
                                            snprintf(approve_tid, sizeof approve_tid, "%s", t->id);
                                            approve_dec = MCODE_APPROVAL_ALLOW_SESSION;
                                        }
                                        cui_tooltip(ui, "Allow for session");
                                    }
                                    if (cui_button(ui, "Deny###attn-deny",
                                                   .variant = CUI_BUTTON_OUTLINE,
                                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_X)) {
                                        snprintf(approve_tid, sizeof approve_tid, "%s", t->id);
                                        approve_dec = MCODE_APPROVAL_DENY;
                                    }
                                    cui_spacer(ui);
                                    if (cui_button(ui, "Jump###attn-jump",
                                                   .variant = CUI_BUTTON_GHOST,
                                                   .size = CUI_SIZE_SM,
                                                   .icon = CUI_ICON_ARROW_UP_RIGHT)) {
                                        snprintf(jump_tid, sizeof jump_tid, "%s", t->id);
                                        close_pop = true;
                                    }
                                }
                            } else {
                                const mcode_pending_question *pq = &t->pending_question;
                                char qprev[200] = "";
                                format_single_line_preview(pq->items[0].question, qprev, sizeof qprev);
                                if (qprev[0]) {
                                    cui_row(ui, .width = CUI_FILL, .pad_left = 4, .gap = 6,
                                            .align = CUI_ALIGN_CENTER) {
                                        if (pq->items[0].header[0]) {
                                            cui_badge(ui, pq->items[0].header,
                                                      .tone = app_theme_has_accent(ui)
                                                          ? CUI_TONE_ACCENT : CUI_TONE_INFO,
                                                      .size = CUI_SIZE_SM);
                                        }
                                        cui_text(ui, qprev, .size = 11.5f,
                                                 .color = CUI_COLOR_TEXT_SECONDARY,
                                                 .width = CUI_FILL, .nowrap = true);
                                    }
                                }
                                cui_row(ui, .width = CUI_FILL, .pad_left = 4, .gap = 5,
                                        .align = CUI_ALIGN_CENTER) {
                                    if (cui_button(ui, "Answer###attn-answer",
                                                   .variant = CUI_BUTTON_PRIMARY,
                                                   .size = CUI_SIZE_SM,
                                                   .icon = CUI_ICON_ARROW_UP_RIGHT)) {
                                        snprintf(jump_tid, sizeof jump_tid, "%s", t->id);
                                        close_pop = true;
                                    }
                                    if (cui_button(ui, "Dismiss###attn-dismiss",
                                                   .variant = CUI_BUTTON_OUTLINE,
                                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_X)) {
                                        snprintf(dismiss_q_tid, sizeof dismiss_q_tid, "%s", t->id);
                                    }
                                }
                            }
                        }
                        cui_pop_id(ui);
                    }
                }

                if (working > 0) {
                    if (waiting > 0) cui_gap(ui, 2);
                    cui_text(ui, "RUNNING", .font = CUI_FONT_MEDIUM, .size = 10.5f,
                             .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                    for (int i = 0; i < app->store.thread_count; ++i) {
                        const mcode_thread *t = &app->store.threads[i];
                        if (!t->active_run || mcode_thread_needs_attention(t)) continue;
                        bool is_cur = strcmp(app->store.selected_thread_id, t->id) == 0;
                        const mcode_project *p = mcode_store_find_project(&app->store, t->project_id);

                        cui_push_id(ui, t->id);
                        cui_row(ui, .width = CUI_FILL, .gap = 4, .align = CUI_ALIGN_CENTER) {
                            cui_id rid = cui_make_id(ui, "attn-run-row");
                            cui_rect rr = cui_get_rect(ui, rid);
                            bool rhov = rr.w > 0.0f &&
                                        mp.x >= rr.x && mp.x <= rr.x + rr.w &&
                                        mp.y >= rr.y && mp.y <= rr.y + rr.h;
                            bool rclk = cui_card_begin(ui, &(cui_card_opts){
                                .id = "attn-run-row",
                                .dir = CUI_ROW,
                                .align = CUI_ALIGN_CENTER,
                                .width = CUI_FILL,
                                .pad_x = 8,
                                .pad_y = 5,
                                .gap = 8,
                                .hoverable = true,
                                .border = is_cur ? 1.0f : -1.0f,
                                .border_color = cui_color_of(ui, CUI_COLOR_BORDER),
                                .radius = 7.0f,
                                .bg = rhov
                                    ? cui_alpha(fg, dark ? 0.08f : 0.06f)
                                    : (is_cur ? cui_color_of(ui, CUI_COLOR_SURFACE)
                                              : CUI_RGBA(0x00000001u)),
                            });
                            cui_spinner(ui, 11.0f);
                            cui_column(ui, .width = CUI_FILL, .gap = 1) {
                                cui_text(ui, t->title[0] ? t->title : "Untitled thread",
                                         .font = CUI_FONT_MEDIUM, .size = 12.5f,
                                         .color = CUI_COLOR_FOREGROUND,
                                         .width = CUI_FILL, .nowrap = true);
                                char st_buf[160] = "";
                                const char *st_icon = mcode_ui_format_live_status(
                                    t->status_text, t->workdir, st_buf, sizeof st_buf);
                                cui_row(ui, .width = CUI_FILL, .gap = 4,
                                        .align = CUI_ALIGN_CENTER, .clip = true) {
                                    if (p && p->name[0]) {
                                        char pfx[96];
                                        snprintf(pfx, sizeof pfx, "%s ·", p->name);
                                        cui_text(ui, pfx, .size = 11.0f,
                                                 .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                                    }
                                    if (st_icon) {
                                        cui_icon(ui, st_icon, 11.0f, CUI_COLOR_TEXT_MUTED);
                                    }
                                    cui_text(ui, st_buf, .size = 11.0f,
                                             .color = CUI_COLOR_TEXT_MUTED,
                                             .width = CUI_FILL, .nowrap = true);
                                }
                            }
                            char elapsed[24];
                            float secs = (t->run_started_mono > 0.0)
                                ? (float)(mcode_now_mono() - t->run_started_mono) : 0.0f;
                            mcode_ui_format_elapsed(secs, elapsed, sizeof elapsed);
                            cui_text(ui, elapsed, .font = CUI_FONT_MONO, .size = 11.0f,
                                     .color = CUI_COLOR_TEXT_MUTED, .tabular = true, .nowrap = true);
                            mcode_ui_draw_provider_icon(app, ui, t->agent, 13.0f,
                                                        CUI_COLOR_TEXT_SECONDARY);
                            cui_card_end(ui);
                            if (rclk) {
                                snprintf(jump_tid, sizeof jump_tid, "%s", t->id);
                                close_pop = true;
                            }
                            if (cui_icon_button(ui, CUI_ICON_SQUARE, .size = CUI_SIZE_SM,
                                                .variant = CUI_BUTTON_GHOST,
                                                .tooltip = "Stop Turn")) {
                                snprintf(stop_tid, sizeof stop_tid, "%s", t->id);
                            }
                        }
                        cui_pop_id(ui);
                    }
                }
            }
        }
    }

    if (close_pop) {
        cui_popover_close(ui, "mcode-attention-pop");
    }
    if (approve_tid[0]) {
        mcode_thread *t = mcode_store_find_thread(&app->store, approve_tid);
        if (t && mcode_thread_is_running(t)) {
            if (mcode_thread_is_remote(t)) {
                (void)mcode_remote_approve(app->remote, t, approve_dec);
                t->pending_approval.active = false;
            } else {
                mcode_agent_respond_approval(t->active_run, t, approve_dec);
            }
            cui_request_redraw(ui);
        }
    } else if (dismiss_q_tid[0]) {
        mcode_thread *t = mcode_store_find_thread(&app->store, dismiss_q_tid);
        if (t && (mcode_thread_is_running(t) || t->pending_question.is_async)) {
            if (mcode_thread_is_remote(t)) {
                (void)mcode_remote_question(app->remote, t, false);
                memset(&t->pending_question, 0, sizeof t->pending_question);
            } else {
                mcode_agent_respond_question(t->active_run, t, false);
            }
            cui_request_redraw(ui);
        }
    } else if (stop_tid[0]) {
        mcode_thread *t = mcode_store_find_thread(&app->store, stop_tid);
        if (t && mcode_thread_is_running(t)) {
            mcode_ui_stop_thread(app, ui, t);
        }
    } else if (jump_next) {
        mcode_app_action_next_attention(ui, app);
    } else if (jump_tid[0]) {
        mcode_ui_select_thread(app, jump_tid);
        cui_request_redraw(ui);
    }
}

static void draw_topbar_main_segment(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                                     bool include_left_controls,
                                     bool include_right_controls) {
    mcode_project *proj = thread ? mcode_store_find_project(&app->store, thread->project_id) : NULL;
    if (!proj && app->store.selected_project_id[0]) {
        proj = mcode_store_find_project(&app->store, app->store.selected_project_id);
    }

    cui_row(ui, .width = CUI_FILL, .height = CUI_PX(40),
            .bg = CUI_COLOR_BACKGROUND,
            .pad_left = include_left_controls ? 0 : 14,
            .pad_right = include_right_controls ? 10 : 8,
            .gap = 0, .align = CUI_ALIGN_CENTER) {
        if (include_left_controls) {
            draw_topbar_left_controls(app, ui, false);
            thread = mcode_store_selected_thread(&app->store);
            proj = thread ? mcode_store_find_project(&app->store, thread->project_id) : NULL;
            if (!proj && app->store.selected_project_id[0]) {
                proj = mcode_store_find_project(&app->store, app->store.selected_project_id);
            }
            cui_box(ui, .width = CUI_PX(1), .height = CUI_PX(20),
                    .bg = CUI_COLOR_BORDER) {}
            cui_gap(ui, 12);
        }

        /* Breadcrumb: [Project Badge] project / Thread title */
        if (thread) {
            mcode_thread *entry = comparison_thread(app, thread);
            cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER, .max_width = 620, .clip = true) {
                if (proj) {
                    mcode_ui_draw_project_badge(ui, proj->name, 18.0f);
                    cui_text(ui, proj->name, .font = CUI_FONT_BODY, .size = 13.0f,
                             .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
                    cui_text(ui, "/", .font = CUI_FONT_BODY, .size = 13.0f,
                             .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                }

                cui_box(ui, .max_width = 420, .clip = true) {
                    cui_push_id(ui, entry->id);
                    if (cui_inline_edit(ui, "thread-title", entry->title, sizeof entry->title,
                                        .font = CUI_FONT_MEDIUM, .size = 13.0f,
                                        .placeholder = "Untitled thread") & CUI_CHANGED) {
                        entry->title_auto_fallback[0] = '\0';
                        if (entry->title_run) {
                            mcode_agent_title_stop(entry->title_run);
                        }
                        if (!entry->is_draft) {
                            mcode_ui_promote_project(app, entry->project_id);
                            mcode_ui_mark_dirty(app);
                        }
                    }
                    cui_pop_id(ui);
                }

                if (!thread->comparison_id[0] && thread->is_worktree && thread->branch[0]) {
                    cui_badge(ui, thread->branch,
                              .tone = app_theme_has_accent(ui) ? CUI_TONE_ACCENT : CUI_TONE_INFO,
                              .icon = CUI_ICON_GIT_BRANCH, .size = CUI_SIZE_SM);
                }
                if (!thread->active_run && entry->state == MCODE_THREAD_SETTLED) {
                    cui_badge(ui, "Settled", .tone = CUI_TONE_SUCCESS, .icon = CUI_ICON_CHECK,
                              .size = CUI_SIZE_SM);
                }
            }
        } else if (proj) {
            cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
                mcode_ui_draw_project_badge(ui, proj->name, 18.0f);
                cui_text(ui, proj->name, .font = CUI_FONT_BODY, .size = 13.0f,
                         .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            }
        }

        /* Draggable empty space */
        handle_topbar_drag_zone(app, ui, "tb-drag-main", CUI_FILL);

        /* Right-side 3-icon cluster when right sidebar is hidden */
        if (include_right_controls) {
            draw_topbar_right_controls(app, ui, thread, false);
        }
    }
}

static void draw_comparison_runs(mcode_app *app, cui_ctx *ui, const mcode_thread *thread) {
    const mcode_thread *runs[MCODE_MAX_PROVIDER_TEST_RUNS];
    const char *labels[MCODE_MAX_PROVIDER_TEST_RUNS];
    const char *icons[MCODE_MAX_PROVIDER_TEST_RUNS];
    char names[MCODE_MAX_PROVIDER_TEST_RUNS][MCODE_NAME_MAX];
    int count = 0, selected = 0;
    float tabs_width = 28.0f;
    float text_size = 13.0f * cui_theme_get(ui)->font_scale;
    const app_settings *settings = app_chrome_settings(app->chrome);
    for (int i = 0; i < app->store.thread_count && count < MCODE_MAX_PROVIDER_TEST_RUNS; ++i) {
        const mcode_thread *run = &app->store.threads[i];
        if (strcmp(run->comparison_id, thread->comparison_id) != 0) continue;
        char model[APP_MODEL_NAME_MAX], effort[32];
        mcode_model_format_display(&app->models, run, settings, model, sizeof model, effort, sizeof effort);
        snprintf(names[count], sizeof names[count], "%s%s%s", model, effort[0] ? " · " : "", effort);
        for (int j = 0; j < count; ++j) {
            if (strcmp(names[j], names[count]) == 0) {
                size_t len = strlen(names[count]);
                snprintf(names[count] + len, sizeof names[count] - len, " · Run %d", count + 1);
                break;
            }
        }
        labels[count] = names[count];
        tabs_width += cui_measure_text(ui, CUI_FONT_MEDIUM, text_size, labels[count], -1).width + 48.0f;
        icons[count] = mcode_thread_needs_approval(run) ? CUI_ICON_SHIELD :
                       mcode_thread_needs_question(run) ? CUI_ICON_CIRCLE_HELP :
                       run->active_run ? CUI_ICON_CLOCK :
                       mcode_thread_last_failed(run) ? CUI_ICON_CIRCLE_ALERT :
                       run->has_unread ? CUI_ICON_CIRCLE_DOT : mcode_agent_icon(run->agent);
        runs[count] = run;
        if (run == thread) selected = count;
        ++count;
    }

    bool changed = false;
    cui_push_id(ui, thread->comparison_id);
    float width = cui_get_rect(ui, cui_make_id(ui, "comparison-run-bar")).w;
    cui_column(ui, .id = "comparison-run-bar", .width = CUI_FILL, .pad_x = 14, .bg = CUI_COLOR_BACKGROUND) {
        if (width < tabs_width) {
            cui_row(ui, .width = CUI_FILL, .pad_y = 4, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_secondary(ui, "Run");
                changed = cui_select(ui, "comparison-run-picker", labels, count, &selected,
                                     .icons = icons, .width = CUI_FILL, .font_size = 13);
            }
        } else {
            changed = cui_tabs(ui, "comparison-runs", labels, count, &selected, .icons = icons, .font_size = 13);
        }
    }
    cui_pop_id(ui);
    if (width <= 0) cui_request_redraw(ui);
    if (changed) {
        select_thread(app, runs[selected]->id, false);
        cui_request_redraw(ui);
    }
}

static void draw_center_workspace_body(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                                       bool diff_visible) {
    if (thread && thread->comparison_id[0]) {
        draw_comparison_runs(app, ui, thread);
        thread = mcode_store_selected_thread(&app->store);
    }
    if (app->store.show_terminal_panel) {
        cui_split(ui, diff_visible ? "mcode-term-split" : "mcode-term-split-wide",
                  &app->store.terminal_ratio,
                  .vertical = true, .min_first = 220, .min_second = 150,
                  .width = CUI_FILL, .height = CUI_FILL) {
            mcode_ui_draw_workspace_main(app, ui, thread);
            cui_split_next(ui);
            thread = mcode_store_selected_thread(&app->store);
            mcode_ui_draw_terminal(app, ui, thread);
        }
    } else {
        mcode_ui_draw_workspace_main(app, ui, thread);
    }
}

static void draw_workspace_area(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                                bool include_left_controls, cui_color sidebar_bg) {
    bool has_project = (thread != NULL || app->store.project_count > 0);
    if (app->store.show_diff_panel && (has_project || app->emulator_open || app->ios_open)) {
        cui_split(ui, "mcode-diff-split", &app->store.diff_ratio,
                  .min_first = 360, .min_second = 248,
                  .width = CUI_FILL, .height = CUI_FILL) {
            cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .gap = 0) {
                draw_topbar_main_segment(app, ui, thread, include_left_controls, false);
                thread = mcode_store_selected_thread(&app->store);
                draw_center_workspace_body(app, ui, thread, true);
            }
            cui_split_next(ui);
            cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                       .bg = sidebar_bg, .gap = 0) {
                thread = mcode_store_selected_thread(&app->store);
                draw_topbar_right_controls(app, ui, thread, true);
                thread = mcode_store_selected_thread(&app->store);
                mcode_ui_draw_diff(app, ui, thread);
            }
        }
    } else {
        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .gap = 0) {
            draw_topbar_main_segment(app, ui, thread, include_left_controls, true);
            thread = mcode_store_selected_thread(&app->store);
            draw_center_workspace_body(app, ui, thread, false);
        }
    }
}

bool mcode_ui_any_modal_open(const mcode_app *app) {
    if (!app) return false;
    return app->project_dialog_open ||
           app->new_thread_open ||
           app->provider_test_open ||
           app->git_dialog_open ||
           app->discard_dialog_open ||
           app->unsaved_dialog_open ||
           app->actions_dialog_open ||
           app->snippets_dialog_open ||
           app->rename_project_open ||
           app->rename_thread_open ||
           app->image_lightbox_open ||
           app->git_tools_open ||
           app->fs_modal_open ||
           app->quick_open_open ||
           app->remote_proj_modal_open ||
           app->remote_claude_modal_open ||
           mcode_ui_android_has_modal_open(app) ||
           mcode_ui_ios_has_modal_open(app) ||
           (app->remote && mcode_remote_auth_prompt_get(app->remote)->active) ||
           (app->chrome && (app->chrome->settings_open || app->chrome->palette_open));
}

static void sync_keep_awake(const mcode_app *app) {
    bool want = false;
    if (app && app->chrome && app->chrome->settings.mcode.keep_awake_while_running) {
        for (int i = 0; i < app->store.thread_count; ++i) {
            if (app->store.threads[i].active_run) {
                want = true;
                break;
            }
        }
    }
    app_platform_set_keep_awake(want, want ? "Mcode agent turn running" : NULL);
}

static void maybe_complete_pending_unsaved_action(mcode_app *app, cui_ctx *ui) {
    if (!app || app->pending_unsaved_action == MCODE_UNSAVED_NONE) return;
    for (int i = 0; i < app->tab_count; ++i) {
        const mcode_inspector_tab *t = &app->tabs[i];
        if (t->kind != MCODE_TAB_FILE || !t->remote_saving) continue;
        if (app->pending_unsaved_action == MCODE_UNSAVED_CLOSE_TAB &&
            t->id != app->pending_unsaved_tab_id) continue;
        if (app->pending_unsaved_action == MCODE_UNSAVED_CLOSE_OTHER_TABS &&
            t->id == app->pending_unsaved_tab_id) continue;
        return;
    }
    if (app->pending_unsaved_action == MCODE_UNSAVED_QUIT) {
        for (int w = 0; w < app->saved_workspace_count; ++w) {
            const mcode_workspace_state *ws = &app->saved_workspaces[w];
            for (int i = 0; i < ws->tab_count; ++i) {
                if (ws->tabs[i].kind == MCODE_TAB_FILE && ws->tabs[i].remote_saving) return;
            }
        }
    }
    app->unsaved_action = app->pending_unsaved_action;
    app->unsaved_tab_id = app->pending_unsaved_tab_id;
    app->pending_unsaved_action = MCODE_UNSAVED_NONE;
    app->pending_unsaved_tab_id = 0;
    mcode_ui_finish_unsaved_action(app, ui, false);
}

static void handle_remote_ws_event(mcode_app *app, cui_ctx *ui, mcode_remote_ws_event *ev) {
    if (!app || !ev) return;

    if (ev->kind == MCODE_REM_WS_STATUS) {
        if (!mcode_remote_ws_eq(&ev->ws, &app->git_remote)) return;
        if (app->git_remote_status_req[0] && ev->req_id[0] &&
            strcmp(ev->req_id, app->git_remote_status_req) != 0) {
            return;
        }
        app->git_remote_loading = false;
        if (app->remote_commit_active && app->remote_commit_waiting_status &&
            mcode_remote_ws_eq(&ev->ws, &app->remote_commit_ws)) {
            mcode_ui_clear_remote_commit(app);
        }
        if (!ev->ok) {
            if (ui && ev->error[0]) app_chrome_notify(app->chrome, ui, ev->error, CUI_TONE_DANGER);
            return;
        }
        app->git_remote_loaded = true;

        char prev_path[512] = "";
        bool prev_staged = false;
        if (app->has_pending_git_selected) {
            snprintf(prev_path, sizeof prev_path, "%s", app->pending_git_selected_path);
            prev_staged = app->pending_git_selected_staged;
            app->pending_git_selected_path[0] = '\0';
            app->pending_git_selected_staged = false;
            app->has_pending_git_selected = false;
        } else if (app->git_selected_idx >= 0 && app->git_selected_idx < app->git_file_count) {
            snprintf(prev_path, sizeof prev_path, "%s", app->git_files[app->git_selected_idx].path);
            prev_staged = app->git_files[app->git_selected_idx].staged;
        }

        free(app->git_files);
        app->git_files = ev->files;
        ev->files = NULL;
        app->git_file_count = ev->file_count;
        app->git_total_added = ev->total_added;
        app->git_total_removed = ev->total_removed;
        app->git_sync = ev->sync;

        int next_sel = (app->git_file_count > 0) ? 0 : -1;
        if (prev_path[0]) {
            for (int i = 0; i < app->git_file_count; ++i) {
                if (strcmp(app->git_files[i].path, prev_path) == 0 &&
                    app->git_files[i].staged == prev_staged) {
                    next_sel = i;
                    break;
                }
            }
        }
        app->git_selected_idx = next_sel;
        mcode_ui_load_workspace_diff(app);

        mcode_thread *t = mcode_store_selected_thread(&app->store);
        if (t && mcode_thread_is_remote(t) &&
            strcmp(t->remote_worker_id, ev->ws.worker_id) == 0) {
            mcode_project *tp = mcode_store_find_project(&app->store, t->project_id);
            if (tp && strcmp(tp->remote_project_id, ev->ws.project_id) == 0) {
                free(t->diff_files);
                t->diff_files = NULL;
                if (app->git_file_count > 0) {
                    t->diff_files = malloc((size_t)app->git_file_count * sizeof *t->diff_files);
                    if (t->diff_files) {
                        memcpy(t->diff_files, app->git_files,
                               (size_t)app->git_file_count * sizeof *t->diff_files);
                    }
                }
                t->diff_file_count = t->diff_files ? app->git_file_count : 0;
                t->total_added = app->git_total_added;
                t->total_removed = app->git_total_removed;
                t->selected_diff_file = (t->diff_file_count > 0) ? next_sel : -1;
                if (app->git_sync.valid && app->git_sync.branch[0]) {
                    snprintf(t->branch, sizeof t->branch, "%s", app->git_sync.branch);
                }
            }
        }
        char local_pid[MCODE_ID_MAX];
        snprintf(local_pid, sizeof local_pid, "rem:%s:%s", ev->ws.worker_id, ev->ws.project_id);
        mcode_project *p = mcode_store_find_project(&app->store, local_pid);
        if (p) {
            p->is_git_repo = ev->is_git_repo;
            if (app->git_sync.valid && app->git_sync.branch[0]) {
                snprintf(p->default_branch, sizeof p->default_branch, "%s", app->git_sync.branch);
            }
        }

        mcode_file_tree_refresh_remote(
            &app->file_tree, app->git_workdir, ev->ws.worker_id, ev->is_git_repo,
            app->git_files, app->git_file_count,
            ev->ignored_paths, ev->ignored_count,
            ev->dirs, ev->dir_count);
    } else if (ev->kind == MCODE_REM_WS_LIST_DIR) {
        if (!mcode_remote_ws_eq(&ev->ws, &app->git_remote)) return;
        if (!ev->ok) {
            int nidx = mcode_file_tree_find_node(&app->file_tree, ev->rel_path);
            if (nidx >= 0 && nidx < app->file_tree.count &&
                app->file_tree.nodes[nidx].is_dir &&
                !app->file_tree.nodes[nidx].children_loaded) {
                app->file_tree.nodes[nidx].expanded = false;
            }
            if (ui && ev->error[0]) app_chrome_notify(app->chrome, ui, ev->error, CUI_TONE_DANGER);
            return;
        }
        (void)mcode_file_tree_apply_dir(&app->file_tree, ev->rel_path, ev->entries, ev->entry_count);
    } else if (ev->kind == MCODE_REM_WS_FILE_READ) {
        mcode_workspace_state *tab_ws = NULL;
        int tab_idx = -1;
        mcode_inspector_tab *tab = find_remote_tab_any_ws(
            app, MCODE_TAB_FILE, &ev->ws, ev->req_id, false, ev->rel_path,
            false, false, &tab_ws, &tab_idx);
        if (!tab) return;
        bool was_explicit = tab->remote_loading;
        tab->remote_loading = false;
        tab->remote_req_id[0] = '\0';
        if (!ev->ok) {
            if (!tab->text) {
                if (tab_ws) close_tab_in_array(tab_ws->tabs, &tab_ws->tab_count, &tab_ws->active_tab, tab_idx);
                else mcode_ui_close_inspector_tab(app, tab_idx);
            }
            if (ui && was_explicit) {
                app_chrome_notify(app->chrome, ui,
                                  ev->error[0] ? ev->error : "Could not read remote file.",
                                  CUI_TONE_DANGER);
            }
            return;
        }
        if (!was_explicit && tab->dirty) {
            if (!tab->has_disk_stat || ev->file_size != tab->disk_size ||
                ev->mtime_sec != tab->disk_mtime_sec || ev->mtime_nsec != tab->disk_mtime_nsec) {
                tab->disk_changed = true;
                tab->disk_deleted = false;
            }
            return;
        }
        if (mcode_media_has_external_ext(tab->rel_path) ||
            (ev->is_binary && !mcode_image_has_supported_ext(tab->rel_path))) {
            if (tab_ws) close_tab_in_array(tab_ws->tabs, &tab_ws->tab_count, &tab_ws->active_tab, tab_idx);
            else mcode_ui_close_inspector_tab(app, tab_idx);
            if (ui) cui_request_redraw(ui);
            return;
        }
        size_t text_len = (!ev->is_binary && ev->text) ? ev->text_len : 0;
        char *buf = ev->text;
        ev->text = NULL;
        size_t cap = text_len + 1;
        if (!buf) {
            buf = strdup("");
            cap = 1;
        }
        if (!ev->is_binary && !ev->truncated && buf) {
            size_t edit_cap = text_len + 65536;
            if (edit_cap < 65536) edit_cap = 65536;
            char *grown = realloc(buf, edit_cap);
            if (grown) { buf = grown; cap = edit_cap; }
        }
        bool do_hash = (!ev->is_binary && !ev->truncated && text_len <= 1024 * 1024 && buf);
        free(tab->text);
        tab->text = buf;
        tab->buf_cap = cap;
        tab->dirty = false;
        tab->is_binary = ev->is_binary;
        tab->truncated = ev->truncated;
        tab->full_loaded = false;
        tab->file_size = ev->file_size;
        tab->disk_size = ev->file_size;
        tab->disk_mtime_sec = ev->mtime_sec;
        tab->disk_mtime_nsec = ev->mtime_nsec;
        tab->has_disk_stat = true;
        tab->has_disk_hash = do_hash;
        tab->disk_hash = do_hash ? fnv1a_bytes(buf, text_len) : 0;
        tab->disk_changed = false;
        tab->disk_deleted = false;
        tab->reload_gen++;
        tab->editor_cursor = 0;
        tab->editor_anchor = 0;
        tab->editor_line = 0;
        if (tab->is_binary && mcode_image_has_supported_ext(tab->rel_path)) {
            mcode_ui_worker_image_invalidate(app, &tab->remote, tab->rel_path, NULL);
        }
    } else if (ev->kind == MCODE_REM_WS_IMAGE_READ) {
        mcode_ui_worker_image_handle_event(app, ev);
    } else if (ev->kind == MCODE_REM_WS_FILE_WRITE) {
        mcode_workspace_state *tab_ws = NULL;
        int tab_idx = -1;
        mcode_inspector_tab *tab = find_remote_tab_any_ws(
            app, MCODE_TAB_FILE, &ev->ws, ev->req_id, true, ev->rel_path,
            false, false, &tab_ws, &tab_idx);
        if (!tab) return;
        tab->remote_saving = false;
        tab->remote_save_req_id[0] = '\0';
        if (ev->ok) {
            tab->dirty = false;
            tab->file_size = ev->file_size;
            tab->disk_size = ev->file_size;
            tab->disk_mtime_sec = ev->mtime_sec;
            tab->disk_mtime_nsec = ev->mtime_nsec;
            tab->has_disk_stat = true;
            if (tab->text) {
                tab->has_disk_hash = true;
                tab->disk_hash = fnv1a_bytes(tab->text, strlen(tab->text));
            }
            tab->disk_changed = false;
            tab->disk_deleted = false;
            if (mcode_remote_ws_eq(&ev->ws, &app->git_remote)) {
                mcode_ui_refresh_workspace_git(app);
            }
            maybe_complete_pending_unsaved_action(app, ui);
        } else if (ev->conflict) {
            tab->disk_changed = true;
            tab->disk_deleted = ev->deleted;
            if (tab_ws) tab_ws->active_tab = tab_idx;
            else app->active_tab = tab_idx;
            app->pending_unsaved_action = MCODE_UNSAVED_NONE;
            if (ui) {
                app_chrome_notify(
                    app->chrome, ui,
                    ev->deleted
                        ? "File was deleted on remote host \xe2\x80\x94 click Save to Recreate or Close Tab."
                        : "File changed on remote host \xe2\x80\x94 reload or click Overwrite to save.",
                    CUI_TONE_WARNING);
            }
        } else {
            app->pending_unsaved_action = MCODE_UNSAVED_NONE;
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  ev->error[0] ? ev->error : "Could not save file on remote host.",
                                  CUI_TONE_DANGER);
            }
        }
    } else if (ev->kind == MCODE_REM_WS_FS_OP) {
        bool from_modal = (app->fs_modal_busy && ev->req_id[0] &&
                           strcmp(app->fs_modal_req, ev->req_id) == 0);
        if (from_modal) {
            app->fs_modal_busy = false;
            app->fs_modal_req[0] = '\0';
        }
        if (strcmp(ev->op, "create") == 0 || strcmp(ev->op, "mkdir") == 0) {
            if (ev->ok) {
                if (from_modal) app->fs_modal_open = false;
                if (mcode_remote_ws_eq(&ev->ws, &app->git_remote)) {
                    mcode_ui_refresh_workspace_git(app);
                    if (strcmp(ev->op, "create") == 0 && ev->rel_path[0]) {
                        mcode_ui_open_file_at_line_ex(app, ui, app->git_workdir,
                                                      &ev->ws, ev->rel_path, 0);
                    }
                }
            } else if (from_modal) {
                snprintf(app->fs_modal_err, sizeof app->fs_modal_err, "%s",
                         ev->error[0] ? ev->error : "Operation failed.");
            } else if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  ev->error[0] ? ev->error : "Operation failed.", CUI_TONE_DANGER);
            }
        } else if (strcmp(ev->op, "rename") == 0) {
            if (ev->ok) {
                if (from_modal) app->fs_modal_open = false;
                size_t olen = strlen(ev->rel_path);
                for (int i = 0; i < app->tab_count; ++i) {
                    mcode_inspector_tab *tab = &app->tabs[i];
                    if (tab->kind != MCODE_TAB_FILE || !mcode_remote_ws_eq(&tab->remote, &ev->ws)) continue;
                    if (olen > 0 && strncmp(tab->rel_path, ev->rel_path, olen) == 0 &&
                        (tab->rel_path[olen] == '\0' || tab->rel_path[olen] == '/')) {
                        char updated[512];
                        int n = snprintf(updated, sizeof updated, "%s%s", ev->new_path, tab->rel_path + olen);
                        if (n > 0 && (size_t)n < sizeof updated) {
                            snprintf(tab->rel_path, sizeof tab->rel_path, "%s", updated);
                            const char *base = strrchr(tab->rel_path, '/');
                            snprintf(tab->title, sizeof tab->title, "%s", base ? base + 1 : tab->rel_path);
                        }
                    }
                }
                if (mcode_remote_ws_eq(&ev->ws, &app->git_remote)) {
                    mcode_ui_refresh_workspace_git(app);
                }
            } else if (from_modal) {
                snprintf(app->fs_modal_err, sizeof app->fs_modal_err, "%s",
                         ev->error[0] ? ev->error : "Rename failed.");
            } else if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  ev->error[0] ? ev->error : "Rename failed.", CUI_TONE_DANGER);
            }
        } else if (strcmp(ev->op, "delete") == 0) {
            for (int di = 0; di < ev->deleted_count; ++di) {
                const char *target = ev->deleted_paths[di];
                size_t tlen = strlen(target);
                while (tlen > 0 && target[tlen - 1] == '/') --tlen;
                for (int t = app->tab_count - 1; t >= 0; --t) {
                    if (app->tabs[t].kind != MCODE_TAB_FILE ||
                        !mcode_remote_ws_eq(&app->tabs[t].remote, &ev->ws)) continue;
                    if (strcmp(app->tabs[t].rel_path, target) == 0 ||
                        (tlen > 0 && strncmp(app->tabs[t].rel_path, target, tlen) == 0 &&
                         app->tabs[t].rel_path[tlen] == '/')) {
                        mcode_ui_close_inspector_tab(app, t);
                    }
                }
            }
            mcode_file_tree_clear_selection(&app->file_tree);
            if (ev->deleted_count > 0 && mcode_remote_ws_eq(&ev->ws, &app->git_remote)) {
                mcode_ui_refresh_workspace_git(app);
            }
            if (ui && app->chrome) {
                char msg[320];
                if (ev->failed_count == 0 && ev->deleted_count == 1) {
                    const char *base = strrchr(ev->deleted_paths[0], '/');
                    snprintf(msg, sizeof msg, "Deleted %s.", base ? base + 1 : ev->deleted_paths[0]);
                    app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
                } else if (ev->failed_count == 0 && ev->deleted_count > 1) {
                    snprintf(msg, sizeof msg, "Deleted %d items.", ev->deleted_count);
                    app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
                } else if (ev->failed_count > 0 && ev->deleted_count == 0) {
                    app_chrome_notify(app->chrome, ui, ev->error[0] ? ev->error : "Delete failed.",
                                      CUI_TONE_DANGER);
                } else if (ev->failed_count > 0 && ev->deleted_count > 0) {
                    snprintf(msg, sizeof msg, "Deleted %d; %d failed: %s",
                             ev->deleted_count, ev->failed_count,
                             ev->error[0] ? ev->error : "Delete failed.");
                    app_chrome_notify(app->chrome, ui, msg, CUI_TONE_WARNING);
                }
            }
        }
    } else if (ev->kind == MCODE_REM_WS_LIST_FILES) {
        if (!mcode_remote_ws_eq(&ev->ws, &app->cached_project_files_remote)) return;
        app->cached_project_files_loading = false;
        app->cached_project_files_req[0] = '\0';
        if (ev->ok) {
            free(app->cached_project_files);
            app->cached_project_files = ev->paths;
            ev->paths = NULL;
            app->cached_project_file_count = ev->path_count;
        }
    } else if (ev->kind == MCODE_REM_WS_SEARCH) {
        if (!mcode_remote_ws_eq(&ev->ws, &app->project_search_remote)) return;
        if (app->project_search_req[0] && ev->req_id[0] &&
            strcmp(app->project_search_req, ev->req_id) != 0) return;
        app->project_search_loading = false;
        app->project_search_req[0] = '\0';
        snprintf(app->project_search_last_query, sizeof app->project_search_last_query,
                 "%s", ev->query);
        if (!ev->ok) {
            app->project_search_hit_count = 0;
            app->project_search_selected = -1;
            snprintf(app->project_search_err, sizeof app->project_search_err, "%s",
                     ev->error[0] ? ev->error : "Search failed.");
        } else {
            app->project_search_err[0] = '\0';
            int n = ev->hit_count;
            if (n > MCODE_MAX_SEARCH_HITS) n = MCODE_MAX_SEARCH_HITS;
            if (n > 0 && ev->hits) {
                memcpy(app->project_search_hits, ev->hits, (size_t)n * sizeof ev->hits[0]);
            }
            app->project_search_hit_count = n;
            app->project_search_selected = -1;
        }
    } else if (ev->kind == MCODE_REM_WS_REPLACE) {
        if (!mcode_remote_ws_eq(&ev->ws, &app->project_search_remote)) return;
        app->project_search_loading = false;
        app->project_search_req[0] = '\0';
        if (!ev->ok) {
            snprintf(app->project_search_err, sizeof app->project_search_err, "%s",
                     ev->error[0] ? ev->error : "Replace failed.");
        } else {
            app->project_search_err[0] = '\0';
            snprintf(app->project_search_status, sizeof app->project_search_status,
                     "Replaced %d occurrence%s in %d file%s%s.",
                     ev->replace_res.replacements, ev->replace_res.replacements == 1 ? "" : "s",
                     ev->replace_res.files_changed, ev->replace_res.files_changed == 1 ? "" : "s",
                     ev->replace_res.files_skipped > 0 ? " (some large/binary files skipped)" : "");
            if (mcode_remote_ws_eq(&ev->ws, &app->git_remote)) {
                mcode_ui_refresh_workspace_git(app);
            }
            for (int i = app->tab_count - 1; i >= 0; --i) {
                if (app->tabs[i].kind == MCODE_TAB_FILE && !app->tabs[i].dirty &&
                    mcode_remote_ws_eq(&app->tabs[i].remote, &ev->ws)) {
                    mcode_ui_reload_inspector_tab(app, NULL, i);
                }
            }
            if (ui) {
                app_chrome_notify(app->chrome, ui, app->project_search_status,
                                  ev->replace_res.files_changed > 0 ? CUI_TONE_SUCCESS : CUI_TONE_INFO);
            }
            if (app->project_search_open && app->project_search_query[0]) {
                mcode_search_opts opts = {
                    .case_sensitive = app->project_search_case,
                    .use_regex = app->project_search_regex,
                    .include_glob = app->project_search_include,
                    .exclude_glob = app->project_search_exclude,
                };
                if (mcode_remote_fs_search(app->remote, &app->project_search_remote,
                                           app->project_search_query, &opts,
                                           app->project_search_req, sizeof app->project_search_req)) {
                    app->project_search_loading = true;
                }
            }
        }
    } else if (ev->kind == MCODE_REM_WS_GIT_DIFF) {
        mcode_inspector_tab *tab = find_remote_tab_any_ws(
            app, MCODE_TAB_DIFF, &ev->ws, ev->req_id, false, ev->rel_path,
            true, ev->staged, NULL, NULL);
        if (!tab) return;
        tab->remote_loading = false;
        tab->remote_req_id[0] = '\0';
        if (!ev->ok) {
            if (ui && ev->error[0]) app_chrome_notify(app->chrome, ui, ev->error, CUI_TONE_DANGER);
            return;
        }
        free(tab->diff_old);
        free(tab->diff_new);
        tab->diff_old = ev->old_text;
        tab->diff_new = ev->new_text;
        ev->old_text = NULL;
        ev->new_text = NULL;
    } else if (ev->kind == MCODE_REM_WS_GIT_ACTION) {
        bool is_commit = (strcmp(ev->op, "commit") == 0);
        bool is_tools = (strncmp(ev->op, "branch_", 7) == 0 ||
                         strncmp(ev->op, "stash_", 6) == 0 ||
                         strcmp(ev->op, "worktree_remove") == 0);
        bool matches_commit = (is_commit && app->remote_commit_active &&
                               !app->remote_commit_waiting_status &&
                               (!app->remote_commit_req[0] || !ev->req_id[0] ||
                                strcmp(app->remote_commit_req, ev->req_id) == 0));
        bool from_dialog = (matches_commit && app->remote_commit_from_dialog);
        if (ev->ok) {
            if (is_commit) {
                if (from_dialog) {
                    app->commit_msg[0] = '\0';
                    app->git_dialog_open = false;
                } else {
                    if ((app->commit_gen_run || app->commit_gen_remote_pending) &&
                        app->commit_gen_target == MCODE_COMMIT_GEN_SIDEBAR) {
                        mcode_ui_cancel_commit_msg_gen(app);
                    }
                    app->sidebar_commit_msg[0] = '\0';
                }
                if (ev->started_op) {
                    if (matches_commit) mcode_ui_clear_remote_commit(app);
                    app->remote_git_op_active = true;
                    app->remote_git_op_kind = ev->op_kind;
                    app->remote_git_op_ws = ev->ws;
                    snprintf(app->remote_git_op_req, sizeof app->remote_git_op_req, "%s", ev->req_id);
                    app->remote_git_op_was_commit_followup = true;
                    app->remote_git_op_from_refresh = false;
                }
            }
            if (is_tools && mcode_remote_ws_eq(&ev->ws, &app->git_tools_remote)) {
                app->git_tools_err[0] = '\0';
                if (strcmp(ev->op, "branch_create") == 0) app->new_branch_name[0] = '\0';
                if (strcmp(ev->op, "stash_push") == 0) app->new_stash_msg[0] = '\0';
                mcode_ui_refresh_git_tools(app);
            }
            if (mcode_remote_ws_eq(&ev->ws, &app->git_remote)) {
                mcode_ui_refresh_workspace_git(app);
            }
            if (matches_commit && !ev->started_op) {
                if (mcode_remote_ws_eq(&ev->ws, &app->git_remote) && app->git_remote_loading) {
                    /* Hold busy button until post-commit status refresh clears the file list. */
                    app->remote_commit_waiting_status = true;
                    app->remote_commit_from_dialog = false;
                    app->remote_commit_dialog_push = false;
                    app->remote_commit_req[0] = '\0';
                } else {
                    mcode_ui_clear_remote_commit(app);
                }
            }
            if (strcmp(ev->op, "discard") == 0 || strcmp(ev->op, "discard_all") == 0 ||
                strcmp(ev->op, "branch_checkout") == 0 || strcmp(ev->op, "stash_pop") == 0 ||
                strcmp(ev->op, "stash_apply") == 0 || strcmp(ev->op, "stash_push") == 0 ||
                strcmp(ev->op, "add_to_gitignore") == 0) {
                for (int i = app->tab_count - 1; i >= 0; --i) {
                    mcode_inspector_tab *tab = &app->tabs[i];
                    if (tab->kind == MCODE_TAB_FILE && !tab->dirty &&
                        mcode_remote_ws_eq(&tab->remote, &ev->ws) &&
                        (strcmp(ev->op, "discard") != 0 || strcmp(tab->rel_path, ev->rel_path) == 0) &&
                        (strcmp(ev->op, "add_to_gitignore") != 0 || strcmp(tab->rel_path, ".gitignore") == 0)) {
                        mcode_ui_reload_inspector_tab(app, NULL, i);
                    }
                }
            }
            if (ui && ev->message[0] && !ev->started_op) {
                cui_tone tone = (strcmp(ev->op, "discard") == 0 || strcmp(ev->op, "discard_all") == 0 ||
                                 strcmp(ev->op, "branch_delete") == 0 || strcmp(ev->op, "stash_drop") == 0 ||
                                 strcmp(ev->op, "worktree_remove") == 0)
                    ? CUI_TONE_INFO : CUI_TONE_SUCCESS;
                app_chrome_notify(app->chrome, ui, ev->message, tone);
            }
        } else {
            if (matches_commit) mcode_ui_clear_remote_commit(app);
            if (is_tools && mcode_remote_ws_eq(&ev->ws, &app->git_tools_remote)) {
                snprintf(app->git_tools_err, sizeof app->git_tools_err, "%s",
                         ev->error[0] ? ev->error : "Git action failed.");
            }
            if (mcode_remote_ws_eq(&ev->ws, &app->git_remote)) {
                mcode_ui_refresh_workspace_git(app);
            }
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  ev->error[0] ? ev->error : "Git action failed.",
                                  CUI_TONE_DANGER);
            }
        }
    } else if (ev->kind == MCODE_REM_WS_GIT_OP_DONE) {
        bool was_followup = app->remote_git_op_was_commit_followup;
        bool was_refresh = app->remote_git_op_from_refresh;
        app->remote_git_op_active = false;
        app->remote_git_op_kind = MCODE_GIT_OP_NONE;
        app->remote_git_op_req[0] = '\0';
        app->remote_git_op_was_commit_followup = false;
        app->remote_git_op_from_refresh = false;
        bool same_ws = mcode_remote_ws_eq(&ev->ws, &app->git_remote);
        if (same_ws) {
            mcode_ui_refresh_workspace_git(app);
        }
        if (ui) {
            const char *raw = ev->ok ? ev->message : ev->error;
            if (was_refresh) {
                if (same_ws) {
                    if (ev->ok && raw && raw[0] && strstr(raw, "to pull") != NULL) {
                        app_chrome_notify(app->chrome, ui, raw, CUI_TONE_INFO);
                    } else if (!ev->ok) {
                        char err_buf[300];
                        if (raw && raw[0]) {
                            snprintf(err_buf, sizeof err_buf, "Remote check failed: %s", raw);
                        } else {
                            snprintf(err_buf, sizeof err_buf, "Remote check failed.");
                        }
                        app_chrome_notify(app->chrome, ui, err_buf, CUI_TONE_WARNING);
                    }
                }
            } else {
                char toast_buf[300] = "";
                const char *toast = raw;
                if (was_followup) {
                    if (raw && raw[0]) {
                        snprintf(toast_buf, sizeof toast_buf, "Committed \xe2\x80\x94 %s", raw);
                        toast = toast_buf;
                    } else if (ev->ok) {
                        if (ev->op_kind == MCODE_GIT_OP_SYNC) toast = "Committed and synced.";
                        else if (ev->op_kind == MCODE_GIT_OP_PUBLISH) toast = "Committed and published branch.";
                        else toast = "Committed and pushed.";
                    } else {
                        toast = "Committed \xe2\x80\x94 Git operation failed.";
                    }
                } else if (!toast || !toast[0]) {
                    toast = ev->ok ? "Git operation completed." : "Git operation failed.";
                }
                app_chrome_notify(app->chrome, ui, toast,
                                  ev->ok ? CUI_TONE_SUCCESS : CUI_TONE_DANGER);
            }
        }
    } else if (ev->kind == MCODE_REM_WS_GIT_TOOLS) {
        if (!mcode_remote_ws_eq(&ev->ws, &app->git_tools_remote)) return;
        app->git_tools_loading = false;
        app->git_tools_req[0] = '\0';
        if (!ev->ok) {
            snprintf(app->git_tools_err, sizeof app->git_tools_err, "%s",
                     ev->error[0] ? ev->error : "Could not refresh Git tools.");
            return;
        }
        int bc = ev->branch_count > MCODE_MAX_GIT_BRANCHES ? MCODE_MAX_GIT_BRANCHES : ev->branch_count;
        int sc = ev->stash_count > MCODE_MAX_GIT_STASHES ? MCODE_MAX_GIT_STASHES : ev->stash_count;
        int cc = ev->commit_count > MCODE_MAX_GIT_COMMITS ? MCODE_MAX_GIT_COMMITS : ev->commit_count;
        int wc = ev->worktree_count > MCODE_MAX_GIT_WORKTREES ? MCODE_MAX_GIT_WORKTREES : ev->worktree_count;
        if (bc > 0 && ev->branches) memcpy(app->git_branches, ev->branches, (size_t)bc * sizeof ev->branches[0]);
        if (sc > 0 && ev->stashes) memcpy(app->git_stashes, ev->stashes, (size_t)sc * sizeof ev->stashes[0]);
        if (cc > 0 && ev->commits) memcpy(app->git_commits, ev->commits, (size_t)cc * sizeof ev->commits[0]);
        if (wc > 0 && ev->worktrees) memcpy(app->git_worktrees, ev->worktrees, (size_t)wc * sizeof ev->worktrees[0]);
        app->git_branch_count = bc;
        app->git_stash_count = sc;
        app->git_commit_count = cc;
        app->git_worktree_count = wc;
    } else if (ev->kind == MCODE_REM_WS_GIT_SHOW_COMMIT) {
        mcode_workspace_state *tab_ws = NULL;
        int tab_idx = -1;
        mcode_inspector_tab *tab = find_remote_tab_any_ws(
            app, MCODE_TAB_COMMIT, &ev->ws, ev->req_id, false, ev->commit_hash,
            false, false, &tab_ws, &tab_idx);
        if (!tab) return;
        tab->remote_loading = false;
        tab->remote_req_id[0] = '\0';
        if (!ev->ok || !ev->patch) {
            if (!tab->text) {
                if (tab_ws) close_tab_in_array(tab_ws->tabs, &tab_ws->tab_count, &tab_ws->active_tab, tab_idx);
                else mcode_ui_close_inspector_tab(app, tab_idx);
            }
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  ev->error[0] ? ev->error : "Could not load commit diff.",
                                  CUI_TONE_DANGER);
            }
            return;
        }
        free(tab->text);
        tab->text = ev->patch;
        ev->patch = NULL;
        tab->buf_cap = strlen(tab->text) + 1;
        tab->reload_gen++;
    } else if (ev->kind == MCODE_REM_WS_GIT_COMMIT_CTX) {
        if (!app->commit_gen_remote_pending ||
            (app->commit_gen_remote_req[0] && ev->req_id[0] &&
             strcmp(app->commit_gen_remote_req, ev->req_id) != 0)) {
            return;
        }
        mcode_commit_gen_target tgt = app->commit_gen_target;
        mcode_post_commit_action post_action = app->commit_gen_post_action;
        char gen_wd[MCODE_PATH_MAX];
        snprintf(gen_wd, sizeof gen_wd, "%s", app->commit_gen_workdir);
        app->commit_gen_remote_pending = false;
        app->commit_gen_remote_req[0] = '\0';
        if (!ev->ok || !ev->context || !ev->context[0]) {
            app->commit_gen_target = MCODE_COMMIT_GEN_NONE;
            app->commit_gen_post_action = MCODE_POST_COMMIT_NONE;
            app->commit_gen_workdir[0] = '\0';
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  ev->error[0] ? ev->error : "No changes to summarize.",
                                  CUI_TONE_INFO);
            }
            return;
        }
        (void)start_commit_msg_with_context(app, ui, gen_wd, true, tgt, post_action, ev->context);
    } else if (ev->kind == MCODE_REM_WS_GIT_CREATE_PR) {
        app->remote_pr_busy = false;
        app->remote_pr_req[0] = '\0';
        if (mcode_remote_ws_eq(&ev->ws, &app->git_remote)) {
            mcode_ui_refresh_workspace_git(app);
        }
        if (ev->ok) {
            app->commit_msg[0] = '\0';
            app->git_dialog_open = false;
            if (ev->url[0]) cui_app_open_url(ev->url);
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  ev->created_via_api
                                      ? "Pull Request created and opened."
                                      : "Branch pushed \xe2\x80\x94 opened PR page in browser.",
                                  CUI_TONE_SUCCESS);
            }
        } else if (ui) {
            app_chrome_notify(app->chrome, ui,
                              ev->error[0] ? ev->error : "Could not create PR.",
                              CUI_TONE_DANGER);
        }
    } else if (ev->kind == MCODE_REM_WS_TURN_FINISHED) {
        mcode_ui_worker_image_retry_failed(app, ev->ws.worker_id);
        if (ev->ws.worker_id[0] && ev->ws.thread_id[0]) {
            char lid[MCODE_ID_MAX];
            mcode_remote_make_local_id(ev->ws.worker_id, ev->ws.thread_id, lid, sizeof lid);
            mcode_thread *rt = mcode_store_find_thread(&app->store, lid);
            if (rt) {
                bool was_stopped = rt->stop_requested;
                rt->stop_requested = false;
                /* Older workers without queue_rpc rely on the client to auto-drain queued follow-ups. */
                if (!mcode_remote_worker_supports_queue(app->remote, ev->ws.worker_id)) {
                    bool last_failed = mcode_thread_last_failed(rt);
                    if (!was_stopped && !last_failed && !rt->queue_paused && rt->queued_count > 0) {
                        mcode_ui_send_next_queued(app, ui, rt);
                    } else if ((was_stopped || last_failed) && rt->queued_count > 0) {
                        rt->queue_paused = true;
                    }
                }
            }
        }
        if (mcode_remote_ws_eq(&ev->ws, &app->git_remote) ||
            (mcode_remote_ws_is_set(&app->git_remote) &&
             strcmp(ev->ws.worker_id, app->git_remote.worker_id) == 0 &&
             strcmp(ev->ws.project_id, app->git_remote.project_id) == 0)) {
            mcode_ui_refresh_workspace_git(app);
        }
    } else if (ev->kind == MCODE_REM_WS_TERM_OPENED ||
               ev->kind == MCODE_REM_WS_TERM_OUTPUT ||
               ev->kind == MCODE_REM_WS_TERM_EXIT) {
        mcode_ui_handle_remote_term_event(app, ev);
    } else if (ev->kind == MCODE_REM_WS_ERROR) {
        if (mcode_ui_worker_image_handle_error(app, ev->req_id)) return;
        mcode_ui_handle_remote_term_event(app, ev);
        if (ev->req_id[0] && strcmp(ev->req_id, app->git_remote_status_req) == 0) {
            app->git_remote_loading = false;
            app->git_remote_status_req[0] = '\0';
            if (app->remote_commit_active && app->remote_commit_waiting_status) {
                mcode_ui_clear_remote_commit(app);
            }
        }
        if (ev->req_id[0] && strcmp(ev->req_id, app->remote_commit_req) == 0) {
            mcode_ui_clear_remote_commit(app);
        }
        if (ev->req_id[0] && strcmp(ev->req_id, app->remote_git_op_req) == 0) {
            app->remote_git_op_active = false;
            app->remote_git_op_kind = MCODE_GIT_OP_NONE;
            app->remote_git_op_req[0] = '\0';
            app->remote_git_op_was_commit_followup = false;
            app->remote_git_op_from_refresh = false;
        }
        if (ev->req_id[0] && strcmp(ev->req_id, app->remote_pr_req) == 0) {
            app->remote_pr_busy = false;
            app->remote_pr_req[0] = '\0';
        }
        if (ev->req_id[0] && strcmp(ev->req_id, app->git_tools_req) == 0) {
            app->git_tools_loading = false;
            app->git_tools_req[0] = '\0';
        }
        if (ev->req_id[0] && strcmp(ev->req_id, app->fs_modal_req) == 0) {
            app->fs_modal_busy = false;
            app->fs_modal_req[0] = '\0';
        }
        if (ev->req_id[0] && strcmp(ev->req_id, app->cached_project_files_req) == 0) {
            app->cached_project_files_loading = false;
            app->cached_project_files_req[0] = '\0';
        }
        if (ev->req_id[0] && strcmp(ev->req_id, app->project_search_req) == 0) {
            app->project_search_loading = false;
            app->project_search_req[0] = '\0';
        }
        if (ev->req_id[0] && strcmp(ev->req_id, app->commit_gen_remote_req) == 0) {
            app->commit_gen_remote_pending = false;
            app->commit_gen_remote_req[0] = '\0';
            app->commit_gen_target = MCODE_COMMIT_GEN_NONE;
            app->commit_gen_post_action = MCODE_POST_COMMIT_NONE;
            app->commit_gen_workdir[0] = '\0';
        }
        for (int pass = -1; pass < app->saved_workspace_count; ++pass) {
            mcode_inspector_tab *tabs = (pass < 0) ? app->tabs : app->saved_workspaces[pass].tabs;
            int *tcount = (pass < 0) ? &app->tab_count : &app->saved_workspaces[pass].tab_count;
            int *atab = (pass < 0) ? &app->active_tab : &app->saved_workspaces[pass].active_tab;
            for (int i = *tcount - 1; i >= 0; --i) {
                mcode_inspector_tab *tab = &tabs[i];
                if (ev->req_id[0] && strcmp(tab->remote_req_id, ev->req_id) == 0) {
                    tab->remote_loading = false;
                    tab->remote_req_id[0] = '\0';
                    if (!tab->text && !tab->diff_old && !tab->diff_new) {
                        close_tab_in_array(tabs, tcount, atab, i);
                    }
                } else if (ev->req_id[0] && strcmp(tab->remote_save_req_id, ev->req_id) == 0) {
                    tab->remote_saving = false;
                    tab->remote_save_req_id[0] = '\0';
                    app->pending_unsaved_action = MCODE_UNSAVED_NONE;
                }
            }
        }
        if (ui && ev->error[0]) {
            app_chrome_notify(app->chrome, ui, ev->error, CUI_TONE_DANGER);
        }
    }
}

void mcode_app_frame(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui) return;
    bool skills_open = app->chrome->settings_open && app->chrome->settings_section == SETTINGS_SECTION_SKILLS;
    if (!skills_open) app->skill_delete_open = false;
    if (app->skill_scan && !skills_open) {
        app->skill_scan->stale = true;
        if (skill_scan_done(app->skill_scan)) free_skill_scan(app);
        else cui_request_wakeup(ui, 0.05f);
    }
    mcode_ui_images_begin_frame(app, ui);
    mcode_ui_android_poll(app, ui);
    mcode_ui_ios_poll(app, ui);
    poll_provider_test(app, ui);
    int running_count = 0;
    poll_background_work(app, ui, &running_count);
    if (app->remote) {
        const app_settings *rs = app->chrome ? app_chrome_settings(app->chrome) : NULL;
        if (rs && !(app->chrome && app->chrome->env_screenshot_mode)) {
            mcode_remote_configure(app->remote, rs->mcode.remote_enabled,
                                   rs->mcode.remote_relay_url, rs->mcode.remote_relay_key);
        }
        char rem_err[192] = "";
        char rem_sel[MCODE_ID_MAX] = "";
        if (mcode_remote_poll(app->remote, &app->store, rem_err, sizeof rem_err,
                              rem_sel, sizeof rem_sel)) {
            cui_request_redraw(ui);
        }
        mcode_remote_ws_event wev;
        while (mcode_remote_take_ws_event(app->remote, &wev)) {
            handle_remote_ws_event(app, ui, &wev);
            mcode_remote_ws_event_free(&wev);
            cui_request_redraw(ui);
        }
        mcode_ui_sync_remote_terminals(app);
        if (mcode_remote_ws_is_set(&app->git_remote) &&
            !mcode_ui_remote_ws_is_ready(app, &app->git_remote)) {
            const mcode_remote_worker *gw = mcode_remote_find_worker(app->remote, app->git_remote.worker_id);
            bool keep_cached_ws = gw && (!gw->online || !gw->state_synced || gw->supports_workspace_rpc);
            if (!keep_cached_ws) {
                if (app->git_remote_loaded || app->git_remote_loading || app->git_file_count > 0 ||
                    app->file_tree.count > 0) {
                    app->git_remote_loaded = false;
                    app->git_remote_loading = false;
                    app->last_remote_ws_poll_at = 0.0;
                    app->git_remote_status_req[0] = '\0';
                    free(app->git_files);
                    app->git_files = NULL;
                    app->git_file_count = 0;
                    app->git_total_added = 0;
                    app->git_total_removed = 0;
                    memset(&app->git_sync, 0, sizeof app->git_sync);
                    mcode_file_tree_clear(&app->file_tree);
                    cui_request_redraw(ui);
                }
            } else if (app->git_remote_loaded || app->git_remote_loading || app->git_remote_status_req[0]) {
                /* Keep last-known Git & file tree visible while offline; refresh once worker returns. */
                app->git_remote_loaded = false;
                app->git_remote_loading = false;
                app->last_remote_ws_poll_at = 0.0;
                app->git_remote_status_req[0] = '\0';
                cui_request_redraw(ui);
            }
            if (app->remote_git_op_active &&
                !mcode_ui_remote_ws_is_ready(app, &app->remote_git_op_ws)) {
                app->remote_git_op_active = false;
                app->remote_git_op_kind = MCODE_GIT_OP_NONE;
                app->remote_git_op_was_commit_followup = false;
                app->remote_git_op_from_refresh = false;
            }
        }
        if (app->remote_commit_active &&
            !mcode_ui_remote_ws_is_ready(app, &app->remote_commit_ws)) {
            mcode_ui_clear_remote_commit(app);
            cui_request_redraw(ui);
        }
        if (app->commit_gen_remote_pending &&
            !mcode_ui_remote_ws_is_ready(app, &app->git_remote)) {
            mcode_ui_cancel_commit_msg_gen(app);
            cui_request_redraw(ui);
        }
        if (rem_err[0]) {
            app_chrome_notify(app->chrome, ui, rem_err, CUI_TONE_DANGER);
        }
        char rem_notice[256] = "";
        cui_tone rem_tone = CUI_TONE_INFO;
        while (mcode_remote_take_notice(app->remote, rem_notice, sizeof rem_notice, &rem_tone)) {
            app_chrome_notify(app->chrome, ui, rem_notice, rem_tone);
        }
        if (rem_sel[0]) {
            mcode_ui_select_thread(app, rem_sel);
            cui_request_redraw(ui);
        }
        bool rem_ws_busy = app->git_remote_loading || app->remote_git_op_active ||
                           app->remote_commit_active || app->remote_pr_busy ||
                           app->git_tools_loading || app->fs_modal_busy ||
                           app->project_search_loading ||
                           app->cached_project_files_loading || app->commit_gen_remote_pending;
        for (int ti = 0; !rem_ws_busy && ti < app->tab_count; ++ti) {
            if (app->tabs[ti].remote_loading || app->tabs[ti].remote_saving) rem_ws_busy = true;
        }
        for (int w = 0; !rem_ws_busy && w < app->saved_workspace_count; ++w) {
            const mcode_workspace_state *ws = &app->saved_workspaces[w];
            for (int ti = 0; ti < ws->tab_count; ++ti) {
                if (ws->tabs[ti].remote_loading || ws->tabs[ti].remote_saving) {
                    rem_ws_busy = true;
                    break;
                }
            }
        }
        bool rem_term_active = false;
        if (app->store.show_terminal_panel) {
            for (int ti = 0; ti < app->term_count; ++ti) {
                if (app->terms[ti].is_remote &&
                    (app->terms[ti].remote_ready || app->terms[ti].remote_connecting)) {
                    rem_term_active = true;
                    break;
                }
            }
        }
        bool rem_thread_running = false;
        for (int ti = 0; ti < app->store.thread_count; ++ti) {
            const mcode_thread *rt = &app->store.threads[ti];
            if (mcode_thread_is_remote(rt) && rt->remote_running) {
                const mcode_remote_worker *rw = mcode_remote_find_worker(app->remote, rt->remote_worker_id);
                if (rw && mcode_remote_worker_link(app->remote, rw) != MCODE_WORKER_LINK_OFFLINE) {
                    rem_thread_running = true;
                    break;
                }
            }
        }
        bool rem_syncing = false;
        bool rem_any_offline = false;
        int rw_n = mcode_remote_worker_count(app->remote);
        for (int wi = 0; wi < rw_n; ++wi) {
            const mcode_remote_worker *w = mcode_remote_worker_at(app->remote, wi);
            if (!w) continue;
            if (w->online && !w->state_synced) {
                rem_syncing = true;
            } else if (!w->online) {
                rem_any_offline = true;
            }
        }
        const mcode_thread *rem_sel_t = mcode_store_selected_thread(&app->store);
        if (rem_sel_t && mcode_thread_is_remote(rem_sel_t) && !rem_sel_t->is_draft &&
            rem_sel_t->remote_thread_id[0] &&
            (!rem_sel_t->remote_hydrated || rem_sel_t->remote_stale)) {
            const mcode_remote_worker *sw = mcode_remote_find_worker(app->remote, rem_sel_t->remote_worker_id);
            if (sw && sw->online) rem_syncing = true;
        }
        mcode_remote_status rst = mcode_remote_get_status(app->remote, NULL, 0);
        if (rem_term_active) {
            cui_request_wakeup(ui, 0.016f);
        } else if (rem_ws_busy) {
            cui_request_wakeup(ui, 0.025f);
        } else if (rem_thread_running || rem_syncing) {
            cui_request_wakeup(ui, 0.033f);
        } else if (rst == MCODE_REMOTE_CONNECTING || rst == MCODE_REMOTE_CONNECTED) {
            cui_request_wakeup(ui, 0.08f);
        } else if (rst == MCODE_REMOTE_ERROR || rem_any_offline) {
            /* Keep polling while reconnecting so returning networks & grace transitions update automatically */
            cui_request_wakeup(ui, 0.25f);
        }
        if (app->store.show_diff_panel && mcode_remote_ws_is_set(&app->git_remote) &&
            !app->git_remote_loading && mcode_ui_remote_ws_is_ready(app, &app->git_remote)) {
            mcode_thread *rt = mcode_store_selected_thread(&app->store);
            if (!app->git_remote_loaded && app->last_remote_ws_poll_at <= 0.0) {
                mcode_ui_refresh_workspace_git(app);
            } else if (rt && mcode_thread_is_remote(rt) && mcode_thread_is_running(rt)) {
                double rnow = mcode_now_mono();
                if ((rnow - app->last_remote_ws_poll_at) >= 5.0) {
                    mcode_ui_refresh_workspace_git(app);
                }
            }
        }
    }
    mcode_ui_keep_thread_scrolls_alive(app, ui);
    (void)sync_active_workspace(app, false, false, false);
    mcode_ui_keep_workspace_states_alive(app, ui);

    mcode_thread *thread = mcode_store_selected_thread(&app->store);

    /* Keep menu checkmarks, action availability, and chrome modal guard in sync */
    app_chrome_set_modal_open(app->chrome, mcode_ui_any_modal_open(app));
    app_chrome_set_action_checked(app->chrome, "toggle_sidebar", app->store.show_sidebar);
    app_chrome_set_action_checked(app->chrome, "toggle_diff", app->store.show_diff_panel);
    app_chrome_set_action_checked(app->chrome, "toggle_android",
                                  app->store.show_diff_panel && app->emulator_open && app->emulator_active);
#ifdef __APPLE__
    app_chrome_set_action_checked(app->chrome, "toggle_ios",
                                  app->store.show_diff_panel && app->ios_open && app->ios_active);
#endif
    app_chrome_set_action_checked(app->chrome, "toggle_terminal", app->store.show_terminal_panel);
    app_chrome_set_action_enabled(app->chrome, "commit", thread != NULL);
    app_chrome_set_action_enabled(app->chrome, "create_pr", thread != NULL);
    app_chrome_set_action_enabled(app->chrome, "refresh_diff", thread != NULL);
    bool has_ws = (thread != NULL || app->store.project_count > 0);
    app_chrome_set_action_enabled(app->chrome, "open_in_editor", has_ws);
    app_chrome_set_action_enabled(app->chrome, "quick_open", has_ws);
    app_chrome_set_action_enabled(app->chrome, "project_search", has_ws);
    app_chrome_set_action_enabled(app->chrome, "git_tools", has_ws);
    app_chrome_set_action_enabled(app->chrome, "find_in_chat", thread != NULL);
    app_chrome_set_action_enabled(app->chrome, "fork_thread", thread != NULL && !thread->is_draft);
    app_chrome_set_action_enabled(app->chrome, "export_markdown", thread != NULL && !thread->is_draft);
    app_chrome_set_action_enabled(app->chrome, "close_tab", app->active_tab >= 0);
    int active_running = 0, active_waiting = 0;
    mcode_ui_count_active_runs(&app->store, &active_running, &active_waiting);
    app_chrome_set_action_enabled(app->chrome, "next_attention",
                                  active_running > 0 || active_waiting > 0);

    /* Cancel before the editor or tree can act on Escape. The pressed card
     * still owns the mouse until release, so suppress its click as well. */
    if (app->file_drag.row) {
        bool escape = cui_key_pressed(ui, CUI_KEY_ESCAPE) && !mcode_ui_any_modal_open(app);
        if (escape) cui_key_consume(ui, CUI_KEY_ESCAPE);
        if (escape || !cui_window_focused(ui) || !cui_is_focused(ui, app->file_drag.row) ||
            !app->store.show_diff_panel || !app->store.files_expanded ||
            mcode_ui_any_modal_open(app) || app->file_ctx_open ||
            cui_mouse_clicked(ui, CUI_MOUSE_RIGHT)) {
            app->file_drag.cancelled = true;
            app->file_drag.active = false;
        }
    }

    if (app->file_ctx_open && !app->file_ctx_opened_this_frame &&
        cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
        app->file_ctx_open = false;
        cui_key_consume(ui, CUI_KEY_ESCAPE);
    }

    if (app->quick_open_open) {
        cui_rect qo_r = cui_get_rect(ui, cui_make_id(ui, "Quick Open File"));
        cui_vec2 mp = cui_mouse_pos(ui);
        bool in_qo = (qo_r.w > 0.0f && qo_r.h > 0.0f &&
                      mp.x >= qo_r.x && mp.x <= qo_r.x + qo_r.w &&
                      mp.y >= qo_r.y && mp.y <= qo_r.y + qo_r.h);
        if (!in_qo) cui_scroll_consume(ui);
    }

    cui_box(ui, .id = "mcode-root-stack", .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_FILL) {
        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .gap = 0) {
            cui_box(ui, .width = CUI_FILL, .height = CUI_FILL) {
                cui_color sidebar_bg = mcode_ui_chrome_bg(ui);
                if (app->store.show_sidebar) {
                    cui_split(ui, "mcode-main-split", &app->store.sidebar_ratio,
                              .min_first = 248, .min_second = 420,
                              .width = CUI_FILL, .height = CUI_FILL) {
                        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
                                   .bg = sidebar_bg, .gap = 0) {
                            draw_topbar_left_controls(app, ui, true);
                            mcode_ui_draw_sidebar(app, ui);
                        }
                        cui_split_next(ui);

                        thread = mcode_store_selected_thread(&app->store);
                        draw_workspace_area(app, ui, thread, false, sidebar_bg);
                    }
                } else {
                    draw_workspace_area(app, ui, thread, true, sidebar_bg);
                }
            }
            thread = mcode_store_selected_thread(&app->store);
            (void)running_count;
            draw_status_bar(app, ui, thread);
        }

        mcode_ui_draw_file_context_menu(app, ui);
        mcode_ui_draw_quick_open(app, ui);
    }

    if (app->file_drag.row && !cui_mouse_down(ui, CUI_MOUSE_LEFT)) {
        app->file_drag = (mcode_file_drag){0};
        cui_request_redraw(ui);
    }
    mcode_ui_draw_dialogs(app, ui);
    mcode_ui_draw_remote_project_modal(app, ui);
    sync_keep_awake(app);
}

/* ---- Actions & Command Palette ---- */

void mcode_app_action_add_project(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_ui_open_project_dialog(app, MCODE_PROJ_DIALOG_OPEN);
    if (ui) cui_request_redraw(ui);
}

void mcode_app_action_create_project(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_ui_open_project_dialog(app, MCODE_PROJ_DIALOG_CREATE);
    if (ui) cui_request_redraw(ui);
}

void mcode_app_action_new_thread(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    if (app->store.project_count == 0) {
        mcode_ui_open_project_dialog(app, MCODE_PROJ_DIALOG_OPEN);
        return;
    }
    mcode_thread *sel = mcode_store_selected_thread(&app->store);
    mcode_project *proj = sel ? mcode_store_find_project(&app->store, sel->project_id) : NULL;
    if (!proj && app->store.selected_project_id[0]) {
        proj = mcode_store_find_project(&app->store, app->store.selected_project_id);
    }
    if (!proj) proj = &app->store.projects[0];
    mcode_ui_quick_new_thread(app, ui, proj);
}

void mcode_app_action_toggle_sidebar(cui_ctx *ui, void *user) {
    (void)ui;
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    app->store.show_sidebar = !app->store.show_sidebar;
    mcode_ui_mark_dirty(app);
}

void mcode_app_action_toggle_diff(cui_ctx *ui, void *user) {
    (void)ui;
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    app->store.show_diff_panel = !app->store.show_diff_panel;
    if (app->store.show_diff_panel) {
        mcode_ui_refresh_workspace_git(app);
    }
    mcode_ui_mark_dirty(app);
}

void mcode_app_action_toggle_terminal(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    app->store.show_terminal_panel = !app->store.show_terminal_panel;
    if (app->store.show_terminal_panel) {
        app->composer_want_focus = false;
    }
    app->term_want_focus = app->store.show_terminal_panel;
    mcode_ui_mark_dirty(app);
    if (ui) cui_request_redraw(ui);
}

void mcode_app_action_commit(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_thread *t = mcode_store_selected_thread(&app->store);
    if (!t) {
        if (ui) app_chrome_notify(app->chrome, ui, "Select a thread first.", CUI_TONE_WARNING);
        return;
    }
    if (mcode_thread_is_remote(t)) mcode_ui_refresh_workspace_git(app);
    else mcode_ui_refresh_thread_diff(t);
    app->git_dialog_is_pr = false;
    snprintf(app->commit_msg, sizeof app->commit_msg, "%s", t->title);
    snprintf(app->pr_title, sizeof app->pr_title, "%s", t->title);
    snprintf(app->pr_body, sizeof app->pr_body, "Automated changes from Mcode thread: %s", t->title);
    app->git_dialog_open = true;
}

void mcode_app_action_create_pr(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_thread *t = mcode_store_selected_thread(&app->store);
    if (!t) {
        if (ui) app_chrome_notify(app->chrome, ui, "Select a thread first.", CUI_TONE_WARNING);
        return;
    }
    if (mcode_thread_is_remote(t)) mcode_ui_refresh_workspace_git(app);
    else mcode_ui_refresh_thread_diff(t);
    app->git_dialog_is_pr = true;
    snprintf(app->commit_msg, sizeof app->commit_msg, "%s", t->title);
    snprintf(app->pr_title, sizeof app->pr_title, "%s", t->title);
    snprintf(app->pr_body, sizeof app->pr_body, "Created with Mcode on branch `%s`.", t->branch);
    app->git_dialog_open = true;
}

void mcode_app_action_refresh_diff(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_ui_refresh_workspace_git(app);

    /* Fetch remote refs asynchronously so the Sync button reflects external pushes. */
    bool is_remote = mcode_remote_ws_is_set(&app->git_remote);
    if (app->git_workdir[0] && app->git_sync.valid && app->git_sync.has_remote &&
        !app->git_op && !app->remote_git_op_active && !app->remote_commit_active &&
        (!is_remote || mcode_ui_remote_ws_is_ready(app, &app->git_remote))) {
        if (mcode_ui_start_git_op(app, NULL, MCODE_GIT_OP_FETCH, app->git_workdir, false)) {
            if (is_remote) app->remote_git_op_from_refresh = true;
            else app->git_op_from_refresh = true;
            if (ui) cui_request_redraw(ui);
        }
    }

    if (ui && (mcode_store_selected_thread(&app->store) || app->store.project_count > 0)) {
        app_chrome_notify(app->chrome, ui, "Changes and files refreshed.", CUI_TONE_INFO);
    }
}

void mcode_app_action_project_actions(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_ui_open_project_actions_for(app, ui, NULL);
}

void mcode_ui_open_snippets_dialog(mcode_app *app, cui_ctx *ui, int scope, const char *prefill_body) {
    if (!app) return;
    mcode_thread *sel = mcode_store_selected_thread(&app->store);
    const mcode_project *proj = sel ? mcode_store_find_project(&app->store, sel->project_id)
                                    : (app->store.selected_project_id[0]
                                           ? mcode_store_find_project(&app->store, app->store.selected_project_id)
                                           : NULL);
    bool can_proj = (proj && !mcode_project_is_remote(proj));
    app->snippets_scope = (scope == 1 && can_proj) ? 1 : 0;
    app->snippets_edit_id[0] = '\0';
    app->snippets_name[0] = '\0';
    if (prefill_body && prefill_body[0]) {
        mcode_utf8_copy(app->snippets_body, sizeof app->snippets_body, prefill_body);
    } else {
        app->snippets_body[0] = '\0';
    }
    app->snippets_dialog_open = true;
    app->snippets_want_focus = true;
    if (ui) cui_request_redraw(ui);
}

bool mcode_ui_insert_snippet_into_composer(mcode_app *app, cui_ctx *ui,
                                           const char *body, bool replace_draft) {
    if (!app || !body || !body[0]) return false;
    mcode_thread *t = mcode_store_selected_thread(&app->store);
    if (!t) return false;

    const char *cur = mcode_str_cstr(&t->composer_draft);
    if (replace_draft || mcode_ui_str_is_blank(cur)) {
        mcode_thread_set_composer_draft(t, body);
    } else {
        mcode_str combined;
        mcode_str_init(&combined);
        mcode_str_append_cstr(&combined, cur);
        size_t len = combined.len;
        if (len > 0 && combined.data[len - 1] != '\n') {
            mcode_str_append_cstr(&combined, "\n");
        }
        mcode_str_append_cstr(&combined, body);
        mcode_thread_set_composer_draft(t, mcode_str_cstr(&combined));
        mcode_str_free(&combined);
    }
    app->active_tab = -1;
    app->composer_want_focus = true;
    app->composer_cursor_to_end = true;
    if (ui) cui_request_redraw(ui);
    return true;
}

void mcode_app_action_prompt_snippets(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_ui_open_snippets_dialog(app, ui, 0, NULL);
}

void mcode_app_action_open_folder(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    char dir[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref rem;
    if (!mcode_ui_active_workspace(app, dir, sizeof dir, NULL, &rem, NULL, NULL) || !dir[0]) {
        if (ui) app_chrome_notify(app->chrome, ui, "No project folder selected.", CUI_TONE_WARNING);
        return;
    }
    if (mcode_remote_ws_is_set(&rem)) {
        if (ui) app_chrome_notify(app->chrome, ui, "Open Folder is only available for local projects.", CUI_TONE_INFO);
        return;
    }
    if (!cui_app_open_url(dir) && ui) {
        app_chrome_notify(app->chrome, ui, "Could not open folder.", CUI_TONE_DANGER);
    }
}

void mcode_ui_editor_action_label(const mcode_app *app, char *out, size_t cap) {
    const app_settings *settings = (app && app->chrome) ? app_chrome_settings(app->chrome) : NULL;
    app_external_editor detected = app ? app->detected_editor : APP_EDITOR_AUTO;
    mcode_editor_action_label(settings, detected, out, cap);
}

bool mcode_ui_open_in_editor(mcode_app *app, cui_ctx *ui, const char *target_path,
                             const char *workdir, int line, bool is_dir) {
    if (!app || !target_path || !target_path[0]) {
        if (app && ui) {
            app_chrome_notify(app->chrome, ui, "No file or folder selected.", CUI_TONE_WARNING);
        }
        return false;
    }

    const app_settings *settings = app->chrome ? app_chrome_settings(app->chrome) : NULL;
    mcode_editor_plan plan;
    if (!mcode_editor_build_plan(settings, app->detected_editor,
                                 target_path, workdir, line, is_dir, &plan)) {
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              plan.error[0] ? plan.error : "Could not resolve external editor.",
                              CUI_TONE_WARNING);
        }
        return false;
    }

    const char *argv[MCODE_EDITOR_MAX_ARGS + 1];
    for (int i = 0; i < plan.argc && i < MCODE_EDITOR_MAX_ARGS; ++i) {
        argv[i] = plan.args[i];
    }
    argv[plan.argc] = NULL;

    const char *eff_cwd = (workdir && workdir[0]) ? workdir : (is_dir ? target_path : NULL);
    if (plan.run_in_terminal) {
        const char *base = strrchr(target_path, '/');
#ifdef _WIN32
        const char *bs = strrchr(target_path, '\\');
        if (bs && (!base || bs > base)) base = bs;
#endif
        base = (base && base[1]) ? (base + 1) : target_path;
        char tab_label[64];
        snprintf(tab_label, sizeof tab_label, "nvim \xc2\xb7 %.50s", base);

        mcode_project *ep = (eff_cwd && eff_cwd[0])
            ? mcode_store_find_project_by_path(&app->store, eff_cwd) : NULL;
        mcode_thread *sel = mcode_store_selected_thread(&app->store);
        const char *pid = ep ? ep->id : (sel ? sel->project_id : app->store.selected_project_id);
        if (!mcode_ui_add_terminal_tab_cmd(app, eff_cwd, pid, tab_label, plan.exe, argv)) {
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  "Could not open Neovim tab (close a terminal tab first).",
                                  CUI_TONE_WARNING);
            }
            return false;
        }
        app->store.show_terminal_panel = true;
        app->composer_want_focus = false;
        app->term_want_focus = true;
        mcode_ui_mark_dirty(app);
        if (ui) {
            app_chrome_notify(app->chrome, ui, "Opened in Neovim.", CUI_TONE_INFO);
            cui_request_redraw(ui);
        }
        return true;
    }

    char err[256] = "";
    if (!mcode_proc_launch_detached(argv, eff_cwd, err, sizeof err)) {
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              err[0] ? err : "Could not launch external editor.",
                              CUI_TONE_DANGER);
        }
        return false;
    }
    if (ui) {
        char msg[128];
        snprintf(msg, sizeof msg, "Opened in %s.",
                 plan.label[0] ? plan.label : "External Editor");
        app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
    }
    return true;
}

void mcode_app_action_open_in_editor(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;

    if (app->active_tab >= 0 && app->active_tab < app->tab_count) {
        const mcode_inspector_tab *tab = &app->tabs[app->active_tab];
        if (mcode_remote_ws_is_set(&tab->remote)) {
            if (ui) app_chrome_notify(app->chrome, ui, "External editor is only available for local projects.", CUI_TONE_INFO);
            return;
        }
        bool openable_file = (tab->kind == MCODE_TAB_FILE) ||
                             (tab->kind == MCODE_TAB_DIFF && strcmp(tab->diff_status, "D") != 0);
        if (openable_file && tab->workdir[0] && tab->rel_path[0]) {
            char full[MCODE_PATH_MAX + 512];
            snprintf(full, sizeof full, "%s/%s", tab->workdir, tab->rel_path);
            mcode_ui_open_in_editor(app, ui, full, tab->workdir, 0, false);
            return;
        }
    }

    char root[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref rem;
    if (!mcode_ui_active_workspace(app, root, sizeof root, NULL, &rem, NULL, NULL) || !root[0]) {
        if (ui) app_chrome_notify(app->chrome, ui, "No project folder selected.", CUI_TONE_WARNING);
        return;
    }
    if (mcode_remote_ws_is_set(&rem)) {
        if (ui) app_chrome_notify(app->chrome, ui, "External editor is only available for local projects.", CUI_TONE_INFO);
        return;
    }
    mcode_ui_open_in_editor(app, ui, root, root, 0, true);
}

void mcode_ui_format_file_size(int64_t bytes, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (bytes < 1024) snprintf(out, cap, "%lld B", (long long)bytes);
    else if (bytes < 1024 * 1024) snprintf(out, cap, "%.1f KB", (double)bytes / 1024.0);
    else snprintf(out, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
}

bool mcode_ui_contains_icase(const char *hay, const char *needle) {
    if (!needle || !needle[0]) return true;
    if (!hay || !hay[0]) return false;
    for (; *hay; ++hay) {
        const char *a = hay, *b = needle;
        while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { ++a; ++b; }
        if (!*b) return true;
    }
    return false;
}

bool mcode_ui_score_path_match(const char *path, const char *query, int *out_score) {
    if (!query || !query[0]) {
        if (out_score) *out_score = 0;
        return true;
    }
    if (!path || !path[0]) return false;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t qlen = strlen(query), plen = strlen(path), blen = strlen(base);

    bool base_prefix = true;
    for (size_t i = 0; i < qlen; ++i) {
        if (!base[i] || tolower((unsigned char)base[i]) != tolower((unsigned char)query[i])) {
            base_prefix = false;
            break;
        }
    }
    if (base_prefix) {
        if (out_score) *out_score = 5000 - (int)blen * 2 - (int)plen;
        return true;
    }
    if (mcode_ui_contains_icase(base, query)) {
        if (out_score) *out_score = 3000 - (int)blen * 2 - (int)plen;
        return true;
    }
    if (mcode_ui_contains_icase(path, query)) {
        if (out_score) *out_score = 1500 - (int)plen;
        return true;
    }
    int score = 0;
    const char *h = path, *n = query;
    bool prev = false;
    while (*h && *n) {
        if (tolower((unsigned char)*h) == tolower((unsigned char)*n)) {
            score += prev ? 10 : 4;
            if (h == path || h[-1] == '/' || h[-1] == '_' || h[-1] == '-' || h[-1] == '.') score += 8;
            if (h >= base) score += 4;
            ++n;
            prev = true;
        } else {
            prev = false;
        }
        ++h;
    }
    if (*n != '\0') return false;
    if (out_score) *out_score = score - (int)plen / 3;
    return true;
}

static bool require_active_workspace(mcode_app *app, cui_ctx *ui,
                                     char *root_out, size_t root_cap,
                                     bool *out_is_git, mcode_remote_ws_ref *out_remote) {
    if (!app) return false;
    if (!mcode_ui_active_workspace(app, root_out, root_cap, out_is_git, out_remote, NULL, NULL) ||
        !root_out[0]) {
        if (ui) app_chrome_notify(app->chrome, ui, "Open a project first.", CUI_TONE_WARNING);
        return false;
    }
    if (out_remote && mcode_remote_ws_is_set(out_remote) &&
        !mcode_ui_remote_ws_is_ready(app, out_remote)) {
        if (ui) {
            app_chrome_notify(app->chrome, ui,
                              "Remote machine is offline or needs an Mcode update.",
                              CUI_TONE_WARNING);
        }
        return false;
    }
    return true;
}

void mcode_ui_refresh_git_tools(mcode_app *app) {
    if (!app || !app->git_tools_workdir[0]) return;
    if (mcode_remote_ws_is_set(&app->git_tools_remote)) {
        if (mcode_ui_remote_ws_is_ready(app, &app->git_tools_remote) &&
            mcode_remote_git_tools(app->remote, &app->git_tools_remote,
                                   app->git_tools_req, sizeof app->git_tools_req)) {
            app->git_tools_loading = true;
        } else {
            app->git_tools_loading = false;
        }
        return;
    }
    app->git_branch_count = mcode_git_list_branches(
        app->git_tools_workdir, app->git_branches, MCODE_MAX_GIT_BRANCHES);
    app->git_stash_count = mcode_git_stash_list(
        app->git_tools_workdir, app->git_stashes, MCODE_MAX_GIT_STASHES);
    app->git_commit_count = mcode_git_log(
        app->git_tools_workdir, MCODE_MAX_GIT_COMMITS, app->git_commits);
    app->git_worktree_count = mcode_git_list_worktrees(
        app->git_tools_workdir, app->git_worktrees, MCODE_MAX_GIT_WORKTREES);
}

void mcode_ui_open_git_tools(mcode_app *app, cui_ctx *ui, int tab_idx) {
    char root[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref rem;
    if (!require_active_workspace(app, ui, root, sizeof root, NULL, &rem)) return;
    bool switched = (strcmp(app->git_tools_workdir, root) != 0 ||
                     !mcode_remote_ws_eq(&app->git_tools_remote, &rem));
    snprintf(app->git_tools_workdir, sizeof app->git_tools_workdir, "%s", root);
    app->git_tools_remote = rem;
    if (switched && mcode_remote_ws_is_set(&rem)) {
        app->git_branch_count = 0;
        app->git_stash_count = 0;
        app->git_commit_count = 0;
        app->git_worktree_count = 0;
    }
    app->git_tools_tab = (tab_idx >= 0 && tab_idx <= 3) ? tab_idx : 0;
    app->git_tools_err[0] = app->new_branch_name[0] = app->new_stash_msg[0] = '\0';
    app->new_stash_untracked = true;
    mcode_ui_refresh_git_tools(app);
    app->git_tools_open = true;
}

bool mcode_ui_rename_path(mcode_app *app, const char *workdir, const char *from,
                          const char *to, char *err, size_t err_cap) {
    char dest[512];
    if (strlen(to) >= sizeof dest) {
        snprintf(err, err_cap, "Path is too long.");
        return false;
    }
    snprintf(dest, sizeof dest, "%s", to);
#ifdef _WIN32
    for (char *p = dest; *p; ++p) {
        if (*p == '\\') *p = '/';
    }
#endif
    /* Check every affected editor before moving anything, including unsaved children. */
    size_t len = strlen(from);
    char updated[MCODE_MAX_INSPECTOR_TABS][512] = {{0}};
    for (int i = 0; i < app->tab_count; ++i) {
        mcode_inspector_tab *tab = &app->tabs[i];
        if (tab->kind != MCODE_TAB_FILE || strcmp(tab->workdir, workdir) != 0 ||
            strncmp(tab->rel_path, from, len) != 0 ||
            (tab->rel_path[len] && tab->rel_path[len] != '/')) continue;
        int n = snprintf(updated[i], sizeof updated[i], "%s%s", dest, tab->rel_path + len);
        if (n < 0 || (size_t)n >= sizeof updated[i]) {
            snprintf(err, err_cap, "An open file's new path would be too long.");
            return false;
        }
    }
    if (!mcode_file_rename(workdir, from, dest, err, err_cap)) return false;
    for (int i = 0; i < app->tab_count; ++i) {
        if (!updated[i][0]) continue;
        mcode_inspector_tab *tab = &app->tabs[i];
        snprintf(tab->rel_path, sizeof tab->rel_path, "%s", updated[i]);
        const char *base = strrchr(tab->rel_path, '/');
        snprintf(tab->title, sizeof tab->title, "%s", base ? base + 1 : tab->rel_path);
    }
    return true;
}

void mcode_ui_open_fs_modal(mcode_app *app, mcode_fs_modal_kind kind,
                            const char *workdir, const char *target_rel) {
    if (!app || !workdir || !workdir[0]) return;
    app->fs_modal_kind = kind;
    snprintf(app->fs_modal_workdir, sizeof app->fs_modal_workdir, "%s", workdir);
    if (mcode_remote_ws_is_set(&app->git_remote) && strcmp(app->git_workdir, workdir) == 0) {
        app->fs_modal_remote = app->git_remote;
    } else {
        memset(&app->fs_modal_remote, 0, sizeof app->fs_modal_remote);
    }
    app->fs_modal_busy = false;
    app->fs_modal_req[0] = '\0';
    snprintf(app->fs_modal_target, sizeof app->fs_modal_target, "%s", target_rel ? target_rel : "");
    app->fs_modal_err[0] = '\0';
    if (kind == MCODE_FS_MODAL_RENAME) {
        snprintf(app->fs_modal_input, sizeof app->fs_modal_input, "%s", target_rel ? target_rel : "");
    } else if ((kind == MCODE_FS_MODAL_NEW_FILE || kind == MCODE_FS_MODAL_NEW_FOLDER) &&
               target_rel && target_rel[0]) {
        snprintf(app->fs_modal_input, sizeof app->fs_modal_input, "%s/", target_rel);
    } else {
        app->fs_modal_input[0] = '\0';
    }
    app->fs_modal_want_focus = true;
    app->fs_modal_open = true;
}

void mcode_ui_open_quick_open(mcode_app *app, cui_ctx *ui) {
    char root[MCODE_PATH_MAX] = "";
    bool is_git = false;
    mcode_remote_ws_ref rem;
    if (!require_active_workspace(app, ui, root, sizeof root, &is_git, &rem)) return;
    mcode_ui_ensure_project_file_cache(app, root, is_git);
    app->quick_open_query[0] = '\0';
    app->quick_open_selected = 0;
    app->quick_open_prev_mcount = -1;
    app->quick_open_want_focus = true;
    app->quick_open_scroll_pending = true;
    app->quick_open_open = true;
}

void mcode_ui_open_project_search(mcode_app *app, cui_ctx *ui) {
    (void)sync_active_workspace(app, false, false, false);
    char root[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref rem;
    if (!require_active_workspace(app, ui, root, sizeof root, NULL, &rem)) return;
    if (strcmp(app->project_search_root, root) != 0 ||
        !mcode_remote_ws_eq(&app->project_search_remote, &rem)) {
        snprintf(app->project_search_root, sizeof app->project_search_root, "%s", root);
        app->project_search_remote = rem;
        app->project_search_include[0] = '\0';
        app->project_search_exclude[0] = '\0';
        app->project_search_hit_count = 0;
        app->project_search_selected = -1;
        app->project_search_last_query[0] = '\0';
        app->project_search_loading = false;
        app->project_search_req[0] = '\0';
    }
    if (!app->store.show_diff_panel) {
        app->store.show_diff_panel = true;
        mcode_ui_mark_dirty(app);
    }
    app->project_search_err[0] = '\0';
    app->project_search_status[0] = '\0';
    app->project_search_confirm_replace = false;
    app->project_search_want_focus = true;
    app->project_search_open = true;
    app->project_search_active = true;
    app->emulator_active = false;
    app->ios_active = false;
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_fork_thread(mcode_app *app, cui_ctx *ui, const char *thread_id, int up_to_turn) {
    if (!app || !thread_id || !thread_id[0]) return;
    mcode_thread *src = mcode_store_find_or_load_thread(&app->store, thread_id);
    if (!src) return;
    (void)mcode_store_ensure_turns_loaded(&app->store, src);
    mcode_thread *forked = mcode_store_fork_thread(
        &app->store, src, (up_to_turn >= 0) ? (up_to_turn + 1) : -1, NULL);
    if (!forked) {
        if (ui) app_chrome_notify(app->chrome, ui, "Could not fork thread.", CUI_TONE_DANGER);
        return;
    }
    mcode_ui_select_thread(app, forked->id);
    mcode_ui_mark_dirty(app);
    if (ui) app_chrome_notify(app->chrome, ui, "Forked thread.", CUI_TONE_SUCCESS);
}

void mcode_ui_rewind_turn(mcode_app *app, cui_ctx *ui, mcode_thread *thread,
                          int turn_idx, bool restore_checkpoint) {
    if (!app || !thread || turn_idx < 0 || turn_idx >= thread->turn_count) return;
    if (thread->active_run) {
        if (ui) app_chrome_notify(app->chrome, ui, "Stop the running turn before rewinding.", CUI_TONE_WARNING);
        return;
    }
    char *saved_prompt = strdup(mcode_str_cstr(&thread->turns[turn_idx].prompt));
    char ckpt[sizeof thread->turns[0].checkpoint_tree];
    snprintf(ckpt, sizeof ckpt, "%s", thread->turns[turn_idx].checkpoint_tree);
    mcode_image_list saved_imgs;
    mcode_image_list_init(&saved_imgs);
    mcode_image_list_copy(&saved_imgs, &thread->turns[turn_idx].prompt_images);

    bool restored = false;
    if (restore_checkpoint && ckpt[0] && thread->workdir[0]) {
        char err[256] = "";
        if (mcode_git_restore_tree(thread->workdir, ckpt, err, sizeof err)) restored = true;
        else if (ui) app_chrome_notify(app->chrome, ui, err[0] ? err : "Could not restore file checkpoint.", CUI_TONE_WARNING);
    }

    mcode_store_truncate_turns(thread, turn_idx);
    memset(&thread->pending_question, 0, sizeof thread->pending_question);
    mcode_thread_set_composer_draft(thread, saved_prompt ? saved_prompt : "");
    free(saved_prompt);
    mcode_image_list_copy(&thread->composer_images, &saved_imgs);
    mcode_image_list_free(&saved_imgs);
    app->composer_cursor_to_end = true;
    if (restored && thread->workdir[0]) {
        for (int t = app->tab_count - 1; t >= 0; --t) {
            mcode_inspector_tab *tab = &app->tabs[t];
            if (tab->kind == MCODE_TAB_FILE && strcmp(tab->workdir, thread->workdir) == 0 && !tab->dirty) {
                mcode_ui_reload_inspector_tab(app, NULL, t);
            }
        }
    }
    mcode_ui_refresh_workspace_git(app);
    mcode_ui_mark_dirty(app);
    mcode_ui_focus_composer(app, ui);
    if (ui) {
        app_chrome_notify(app->chrome, ui,
                          restored ? "Rewound conversation and restored file checkpoint."
                                   : "Loaded prompt into composer and rewound turns.",
                          CUI_TONE_INFO);
    }
}

void mcode_ui_export_thread_markdown(mcode_app *app, cui_ctx *ui, const mcode_thread *thread) {
    if (!app || !thread) return;
    char default_name[192];
    size_t w = 0;
    for (const char *p = thread->title; *p && w + 1 < 100; ++p) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '-' || c == '_') default_name[w++] = (char)c;
        else if (c == ' ') default_name[w++] = '-';
    }
    default_name[w] = '\0';
    if (!default_name[0]) snprintf(default_name, sizeof default_name, "thread");
    strncat(default_name, ".md", sizeof default_name - strlen(default_name) - 1);

    char out_path[MCODE_PATH_MAX] = "";
    cui_file_dialog_opts opts = {
        .kind = CUI_FILE_SAVE, .title = "Export Thread as Markdown", .default_name = default_name,
    };
    if (!cui_app_file_dialog(NULL, &opts, out_path, sizeof out_path) || !out_path[0]) return;
    mcode_thread *mut_thr = mcode_store_find_thread(&app->store, thread->id);
    if (mut_thr) (void)mcode_store_ensure_turns_loaded(&app->store, mut_thr);
    const mcode_project *proj = mcode_store_find_project(&app->store, thread->project_id);
    char *md = mcode_store_export_thread_markdown(mut_thr ? mut_thr : thread, proj);
    bool ok = false;
    if (md) {
        FILE *f = fopen(out_path, "wb");
        if (f) {
            size_t len = strlen(md);
            ok = (len == 0 || fwrite(md, 1, len, f) == len);
            if (fclose(f) != 0) ok = false;
        }
        free(md);
    }
    if (ui) {
        app_chrome_notify(app->chrome, ui,
                          ok ? "Exported thread as Markdown." : "Could not write Markdown file.",
                          ok ? CUI_TONE_SUCCESS : CUI_TONE_DANGER);
    }
}

void mcode_app_action_quick_open(cui_ctx *ui, void *user)     { if (user) mcode_ui_open_quick_open((mcode_app *)user, ui); }
void mcode_app_action_project_search(cui_ctx *ui, void *user) { if (user) mcode_ui_open_project_search((mcode_app *)user, ui); }
void mcode_app_action_toggle_android(cui_ctx *ui, void *user) { if (user) mcode_ui_toggle_android_emulator((mcode_app *)user, ui); }
void mcode_app_action_toggle_ios(cui_ctx *ui, void *user)     { if (user) mcode_ui_toggle_ios_simulator((mcode_app *)user, ui); }
void mcode_app_action_git_tools(cui_ctx *ui, void *user)      { if (user) mcode_ui_open_git_tools((mcode_app *)user, ui, 0); }

void mcode_app_action_find_in_chat(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    mcode_thread *t = app ? mcode_store_selected_thread(&app->store) : NULL;
    if (!t) return;
    if (t->turn_count == 0) {
        if (ui) app_chrome_notify(app->chrome, ui, "No messages to search in this thread yet.", CUI_TONE_INFO);
        return;
    }
    app->active_tab = -1;
    app->chat_find_open = true;
    app->chat_find_want_focus = true;
    if (ui) cui_request_redraw(ui);
}

void mcode_app_action_close_tab(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app || app->active_tab < 0) return;
    mcode_ui_request_close_tab(app, app->active_tab);
    if (ui) cui_request_redraw(ui);
}

void mcode_app_action_next_attention(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    int idx = mcode_ui_find_next_attention_thread(&app->store,
                                                  app->store.selected_thread_id,
                                                  app->active_tab >= 0);
    if (idx < 0 || idx >= app->store.thread_count) {
        if (ui) {
            app_chrome_notify(app->chrome, ui, "No waiting or running agents.", CUI_TONE_INFO);
        }
        return;
    }
    char target_id[MCODE_ID_MAX];
    snprintf(target_id, sizeof target_id, "%s", app->store.threads[idx].id);
    mcode_ui_select_thread(app, target_id);
    app->active_tab = -1;
    mcode_ui_focus_composer(app, ui);
    mcode_thread *landed = mcode_store_find_thread(&app->store, target_id);
    if (landed && strcmp(app->store.selected_thread_id, target_id) == 0) {
        landed->scroll_to_bottom_frames = 3;
    }
    if (ui) cui_request_redraw(ui);
}

void mcode_app_action_fork_thread(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    mcode_thread *t = app ? mcode_store_selected_thread(&app->store) : NULL;
    if (t && !t->is_draft) mcode_ui_fork_thread(app, ui, t->id, -1);
}

void mcode_app_action_export_markdown(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    mcode_thread *t = app ? mcode_store_selected_thread(&app->store) : NULL;
    if (t) mcode_ui_export_thread_markdown(app, ui, t);
}

typedef struct {
    mcode_app *app;
    int index;
} palette_target;

static palette_target s_project_targets[64];
static palette_target s_thread_targets[64];
static palette_target s_action_targets[MCODE_MAX_QUICK_ACTIONS];

static void on_palette_new_thread_in_project(cui_ctx *ui, void *user) {
    palette_target *pt = (palette_target *)user;
    if (!pt || !pt->app || pt->index < 0 || pt->index >= pt->app->store.project_count) return;
    mcode_ui_quick_new_thread(pt->app, ui, &pt->app->store.projects[pt->index]);
}

static void on_palette_clone_project(cui_ctx *ui, void *user) {
    (void)ui;
    mcode_app *app = (mcode_app *)user;
    if (app) mcode_ui_open_project_dialog(app, MCODE_PROJ_DIALOG_CLONE);
}

static void on_palette_select_thread(cui_ctx *ui, void *user) {
    palette_target *pt = (palette_target *)user;
    if (!pt || !pt->app || pt->index < 0 || pt->index >= pt->app->store.thread_count) return;
    mcode_ui_select_thread(pt->app, pt->app->store.threads[pt->index].id);
    if (ui) cui_request_redraw(ui);
}

static void on_palette_run_quick_action(cui_ctx *ui, void *user) {
    palette_target *pt = (palette_target *)user;
    if (!pt || !pt->app) return;
    mcode_thread *t = mcode_store_selected_thread(&pt->app->store);
    mcode_project *p = t ? mcode_store_find_project(&pt->app->store, t->project_id) : NULL;
    if (!p && pt->app->store.project_count > 0) p = &pt->app->store.projects[0];
    if (!p || pt->index < 0 || pt->index >= p->action_count) return;
    const char *cwd = (t && t->workdir[0]) ? t->workdir : p->path;
    mcode_ui_run_terminal_cmd(pt->app, ui, p->actions[pt->index].command, cwd);
}

static void on_palette_refresh_usage(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_usage_tracker_refresh(&app->usage, &app->cli_status);
    app->usage_checked_at = mcode_now_mono();
    if (ui) app_chrome_notify(app->chrome, ui, "Refreshing usage limits...", CUI_TONE_INFO);
}

static void on_palette_open_codex_resets(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    app->usage_tab = 0;
    app->usage_resets_expanded = true;
    app->usage_open_requested = true;
    if (ui) cui_request_redraw(ui);
}

static void on_palette_check_cli_updates(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_agent_detect_clis(app_chrome_settings(app->chrome), &app->cli_status);
    app->cli_checked_at = mcode_now_mono();
    mcode_cli_updates_check_all(&app->cli_updates, &app->cli_status, false);
    app->cli_updates_checked_at = mcode_now_mono();
    app->cli_updates_manual_check_pending = true;
    if (ui) app_chrome_notify(app->chrome, ui, "Checking for provider CLI updates...", CUI_TONE_INFO);
}

static void on_palette_open_cli_updates(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    app->cli_updates_open_requested = true;
    if (ui) cui_request_redraw(ui);
}

static void on_palette_send_next_queued(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_thread *t = mcode_store_selected_thread(&app->store);
    if (t && !mcode_thread_is_running(t) && mcode_thread_queued_count(t) > 0) {
        mcode_ui_send_next_queued(app, ui, t);
    }
}

static void on_palette_clear_queue(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_thread *t = mcode_store_selected_thread(&app->store);
    if (t && mcode_thread_queued_count(t) > 0) {
        mcode_ui_clear_queue(app, ui, t);
        if (ui) app_chrome_notify(app->chrome, ui, "Cleared queued messages.", CUI_TONE_INFO);
    }
}

static void on_palette_toggle_busy_submit(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app || !app->chrome) return;
    app->chrome->settings.mcode.busy_submit_mode =
        (app->chrome->settings.mcode.busy_submit_mode == APP_BUSY_SUBMIT_QUEUE)
            ? APP_BUSY_SUBMIT_STEER
            : APP_BUSY_SUBMIT_QUEUE;
    app_settings_save(&app->chrome->settings, app->chrome->cli.settings_path);
    if (ui) {
        const char *msg = (app->chrome->settings.mcode.busy_submit_mode == APP_BUSY_SUBMIT_STEER)
            ? "Enter while busy now steers immediately."
            : "Enter while busy now queues follow-ups.";
        app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
    }
}

static void on_palette_git_sync(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app || !app->git_workdir[0]) return;
    if (app->git_sync.valid && !app->git_sync.has_upstream &&
        !app->git_sync.is_unborn && !app->git_sync.is_detached && app->git_sync.has_remote) {
        mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_PUBLISH, app->git_workdir, false);
    } else {
        mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_SYNC, app->git_workdir, false);
    }
}

static void on_palette_git_pull(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (app && app->git_workdir[0]) {
        mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_PULL, app->git_workdir, false);
    }
}

static void on_palette_git_push(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (app && app->git_workdir[0]) {
        mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_PUSH, app->git_workdir, false);
    }
}

static void on_palette_rename_thread(cui_ctx *ui, void *user) {
    (void)ui;
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    mcode_thread *t = mcode_store_selected_thread(&app->store);
    if (t && !t->is_draft) mcode_ui_open_rename_thread(app, t);
}

static void on_palette_git_fetch(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (app && app->git_workdir[0]) {
        mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_FETCH, app->git_workdir, false);
    }
}

static void on_palette_open_attention(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    app->attention_open_requested = true;
    if (ui) cui_request_redraw(ui);
}

static void on_palette_provider_test(cui_ctx *ui, void *user) {
    mcode_app *app = user;
    mcode_thread *thread = mcode_store_selected_thread(&app->store);
    const char *id = thread ? thread->project_id : app->store.selected_project_id;
    mcode_project *project = mcode_store_find_project(&app->store, id);
    if (!project && app->store.project_count > 0) project = &app->store.projects[0];
    mcode_ui_open_provider_test(app, project);
    cui_request_redraw(ui);
}

static void on_palette_collapse_all_projects(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;
    for (int i = 0; i < app->store.project_count; ++i) {
        mcode_project *p = &app->store.projects[i];
        if (!p->collapsed) {
            mcode_ui_set_project_collapsed(app, p, true);
        }
    }
    if (ui) cui_request_redraw(ui);
}

static void on_palette_android_run(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (app) mcode_ui_run_android_debug(app, ui);
}

static void on_palette_android_build_aab(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (app) mcode_ui_build_android_aab(app, ui);
}

#ifdef __APPLE__
static void on_palette_ios_run(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (app) mcode_ui_run_ios_app(app, ui);
}
#endif

void mcode_app_palette_provider(app_palette_builder *builder, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app) return;

    if (mcode_ui_active_android_project_kind(app) != MCODE_ANDROID_PROJ_NONE) {
        app_palette_add(builder, &(app_palette_command){
            .title = "Android: Run Debug App",
            .icon = CUI_ICON_PLAY,
            .group = "Android",
            .on_trigger = on_palette_android_run,
            .user = app,
        });
        app_palette_add(builder, &(app_palette_command){
            .title = "Android: Build Release AAB",
            .icon = CUI_ICON_PACKAGE,
            .group = "Android",
            .on_trigger = on_palette_android_build_aab,
            .user = app,
        });
    }
#ifdef __APPLE__
    if (mcode_ui_active_ios_project_kind(app) != MCODE_IOS_PROJ_NONE) {
        app_palette_add(builder, &(app_palette_command){
            .title = "iOS: Run App on Simulator",
            .icon = CUI_ICON_PLAY,
            .group = "iOS",
            .on_trigger = on_palette_ios_run,
            .user = app,
        });
    }
#endif

    if (app->store.project_count > 0) {
        app_palette_add(builder, &(app_palette_command){
            .title = "Multi-Provider Test...",
            .icon = CUI_ICON_LAYERS,
            .group = "Projects",
            .on_trigger = on_palette_provider_test,
            .user = app,
        });
        app_palette_add(builder, &(app_palette_command){
            .title = "Collapse All Projects",
            .icon = CUI_ICON_MINIMIZE_2,
            .group = "Projects",
            .on_trigger = on_palette_collapse_all_projects,
            .user = app,
        });
    }

    int act_running = 0, act_waiting = 0;
    mcode_ui_count_active_runs(&app->store, &act_running, &act_waiting);
    if (act_running > 0 || act_waiting > 0) {
        int working = act_running - act_waiting;
        if (working < 0) working = 0;
        char title[96];
        if (act_waiting > 0 && working > 0) {
            snprintf(title, sizeof title, "Agent Activity (%d running, %d waiting)...",
                     working, act_waiting);
        } else if (act_waiting > 0) {
            snprintf(title, sizeof title, "Agent Activity (%d waiting)...", act_waiting);
        } else {
            snprintf(title, sizeof title, "Agent Activity (%d running)...", act_running);
        }
        app_palette_add(builder, &(app_palette_command){
            .title = title,
            .icon = act_waiting > 0 ? CUI_ICON_SHIELD : CUI_ICON_ACTIVITY,
            .group = "Threads",
            .on_trigger = on_palette_open_attention,
            .user = app,
        });
    }

    if (app->git_workdir[0] && app->git_sync.valid) {
        app_palette_add(builder, &(app_palette_command){
            .title = "Git: Branches, Stash, History & Worktrees...",
            .icon = CUI_ICON_GIT_BRANCH,
            .group = "Git",
            .on_trigger = mcode_app_action_git_tools,
            .user = app,
        });
        bool can_pub = (!app->git_sync.has_upstream && !app->git_sync.is_unborn &&
                        !app->git_sync.is_detached && app->git_sync.has_remote);
        if (can_pub) {
            app_palette_add(builder, &(app_palette_command){
                .title = "Git: Publish Branch",
                .icon = CUI_ICON_UPLOAD,
                .group = "Git",
                .on_trigger = on_palette_git_sync,
                .user = app,
            });
        } else if (app->git_sync.has_upstream) {
            char sync_title[64];
            if (app->git_sync.behind > 0 && app->git_sync.ahead > 0) {
                snprintf(sync_title, sizeof sync_title,
                         "Git: Sync Changes %d\xe2\x86\x93 %d\xe2\x86\x91",
                         app->git_sync.behind, app->git_sync.ahead);
            } else if (app->git_sync.behind > 0) {
                snprintf(sync_title, sizeof sync_title,
                         "Git: Sync Changes %d\xe2\x86\x93", app->git_sync.behind);
            } else if (app->git_sync.ahead > 0) {
                snprintf(sync_title, sizeof sync_title,
                         "Git: Sync Changes %d\xe2\x86\x91", app->git_sync.ahead);
            } else {
                snprintf(sync_title, sizeof sync_title, "Git: Sync Changes");
            }
            app_palette_add(builder, &(app_palette_command){
                .title = sync_title,
                .icon = CUI_ICON_REFRESH_CW,
                .group = "Git",
                .on_trigger = on_palette_git_sync,
                .user = app,
            });
            app_palette_add(builder, &(app_palette_command){
                .title = "Git: Pull",
                .icon = CUI_ICON_DOWNLOAD,
                .group = "Git",
                .on_trigger = on_palette_git_pull,
                .user = app,
            });
        }
        if (app->git_sync.has_remote) {
            if (!app->git_sync.is_unborn) {
                app_palette_add(builder, &(app_palette_command){
                    .title = "Git: Push",
                    .icon = CUI_ICON_ARROW_UP_RIGHT,
                    .group = "Git",
                    .on_trigger = on_palette_git_push,
                    .user = app,
                });
            }
            app_palette_add(builder, &(app_palette_command){
                .title = "Git: Fetch",
                .icon = CUI_ICON_ROTATE_CCW,
                .group = "Git",
                .on_trigger = on_palette_git_fetch,
                .user = app,
            });
        }
    }

    mcode_thread *sel_thr = mcode_store_selected_thread(&app->store);
    if (sel_thr && !sel_thr->is_draft) {
        app_palette_add(builder, &(app_palette_command){
            .title = "Rename Current Thread...",
            .icon = CUI_ICON_PENCIL,
            .group = "Threads",
            .on_trigger = on_palette_rename_thread,
            .user = app,
        });
    }
    if (sel_thr && mcode_thread_queued_count(sel_thr) > 0) {
        if (!mcode_thread_is_running(sel_thr)) {
            app_palette_add(builder, &(app_palette_command){
                .title = "Send Next Queued Message",
                .icon = CUI_ICON_PLAY,
                .group = "Queue",
                .on_trigger = on_palette_send_next_queued,
                .user = app,
            });
        }
        app_palette_add(builder, &(app_palette_command){
            .title = "Clear Queued Messages",
            .icon = CUI_ICON_TRASH_2,
            .group = "Queue",
            .on_trigger = on_palette_clear_queue,
            .user = app,
        });
    }
    if (app->chrome) {
        const char *toggle_lbl =
            (app->chrome->settings.mcode.busy_submit_mode == APP_BUSY_SUBMIT_STEER)
                ? "Enter While Busy: Switch to Queue"
                : "Enter While Busy: Switch to Steer";
        app_palette_add(builder, &(app_palette_command){
            .title = toggle_lbl,
            .icon = CUI_ICON_ARROW_RIGHT,
            .group = "Composer",
            .on_trigger = on_palette_toggle_busy_submit,
            .user = app,
        });
    }

    if (app->cli_status.available[APP_AGENT_CLAUDE] ||
        app->cli_status.available[APP_AGENT_CODEX] ||
        app->cli_status.available[APP_AGENT_AGY]) {
        app_palette_add(builder, &(app_palette_command){
            .title = "Refresh Usage & Rate Limits",
            .icon = CUI_ICON_CHART_BAR,
            .group = "Usage",
            .on_trigger = on_palette_refresh_usage,
            .user = app,
        });
        app_palette_add(builder, &(app_palette_command){
            .title = "Check for Provider CLI Updates",
            .icon = CUI_ICON_REFRESH_CW,
            .group = "Updates",
            .on_trigger = on_palette_check_cli_updates,
            .user = app,
        });
        int cli_upd_avail = mcode_cli_updates_available_count(&app->cli_updates);
        if (cli_upd_avail > 0) {
            char title[96];
            snprintf(title, sizeof title, "Provider CLI Updates (%d available)", cli_upd_avail);
            app_palette_add(builder, &(app_palette_command){
                .title = title,
                .icon = CUI_ICON_DOWNLOAD,
                .group = "Updates",
                .on_trigger = on_palette_open_cli_updates,
                .user = app,
            });
        }
    }
    if (app->cli_status.available[APP_AGENT_CODEX] &&
        app->usage.quotas[APP_AGENT_CODEX].reset_credits_available > 0) {
        char title[96];
        long long avail = (long long)app->usage.quotas[APP_AGENT_CODEX].reset_credits_available;
        snprintf(title, sizeof title, "Codex Rate Limit Resets (%lld available)", avail);
        app_palette_add(builder, &(app_palette_command){
            .title = title,
            .icon = CUI_ICON_ROTATE_CCW,
            .group = "Usage",
            .on_trigger = on_palette_open_codex_resets,
            .user = app,
        });
    }

    app_palette_add(builder, &(app_palette_command){
        .title = "Clone Git Repository...",
        .icon = CUI_ICON_DOWNLOAD,
        .group = "Projects",
        .on_trigger = on_palette_clone_project,
        .user = app,
    });

    int max_projects = app->store.project_count < 64 ? app->store.project_count : 64;
    for (int i = 0; i < max_projects; ++i) {
        const mcode_project *p = &app->store.projects[i];
        s_project_targets[i] = (palette_target){ app, i };
        char title[224];
        snprintf(title, sizeof title, "New Thread in %s", p->name);
        app_palette_add(builder, &(app_palette_command){
            .title = title,
            .icon = CUI_ICON_FOLDER_OPEN,
            .group = "Projects",
            .on_trigger = on_palette_new_thread_in_project,
            .user = &s_project_targets[i],
        });
    }

    int added_threads = 0;
    for (int i = app->store.thread_count - 1; i >= 0 && added_threads < 64; --i) {
        const mcode_thread *t = &app->store.threads[i];
        if (t->is_draft || mcode_thread_is_comparison_child(t)) continue;
        const mcode_project *p = mcode_store_find_project(&app->store, t->project_id);
        s_thread_targets[added_threads] = (palette_target){ app, i };
        char title[240];
        snprintf(title, sizeof title, "%s  ·  %s (%s)",
                 t->title, p ? p->name : "Project",
                 t->comparison_id[0] ? "Multi-Provider Test" : mcode_agent_short_label(t->agent));
        app_palette_add(builder, &(app_palette_command){
            .title = title,
            .icon = t->comparison_id[0] ? CUI_ICON_LAYERS : mcode_agent_icon(t->agent),
            .group = "Threads",
            .on_trigger = on_palette_select_thread,
            .user = &s_thread_targets[added_threads],
        });
        ++added_threads;
    }

    mcode_thread *sel = mcode_store_selected_thread(&app->store);
    mcode_project *proj = sel ? mcode_store_find_project(&app->store, sel->project_id) : NULL;
    if (!proj && app->store.project_count > 0) proj = &app->store.projects[0];
    if (proj) {
        for (int i = 0; i < proj->action_count && i < MCODE_MAX_QUICK_ACTIONS; ++i) {
            s_action_targets[i] = (palette_target){ app, i };
            char title[192];
            snprintf(title, sizeof title, "Run %s: %s", proj->actions[i].name, proj->actions[i].command);
            app_palette_add(builder, &(app_palette_command){
                .title = title,
                .icon = CUI_ICON_PLAY,
                .group = "Quick Actions",
                .on_trigger = on_palette_run_quick_action,
                .user = &s_action_targets[i],
            });
        }
    }
}
