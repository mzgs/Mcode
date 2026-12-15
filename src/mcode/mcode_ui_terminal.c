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
        int tier = (!t->session || cui_vterm_has_exited(t->session)) ? 0
                 : (!t->is_custom_cmd ? 1 : 2);
        if (victim < 0 || tier < victim_tier ||
            (tier == victim_tier && t->last_active_seq < victim_seq)) {
            victim = i;
            victim_tier = tier;
            victim_seq = t->last_active_seq;
        }
    }
    if (victim < 0) return false;
    if (app->terms[victim].session) {
        cui_vterm_destroy(app->terms[victim].session);
        app->terms[victim].session = NULL;
    }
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
    if (app->term_count >= MCODE_MAX_TERM_TABS &&
        !evict_lru_other_scope_tab(app, project_id, cwd)) {
        return false;
    }
    cui_vterm_desc desc = make_term_desc(cwd);
    if (exe && exe[0]) desc.shell = exe;
    if (argv && argv[0]) desc.argv = argv;
    mcode_git_auth_env ga;
    memset(&ga, 0, sizeof ga);
    if (app->chrome && app->chrome->settings.mcode.github_token[0]) {
        if (mcode_git_auth_env_build(&ga, app->chrome->settings.mcode.github_token,
                                     -1, false, false, true)) {
            desc.env = ga.ptrs;
        }
    }
    cui_vterm_session *sess = cui_vterm_create(&desc);
    mcode_git_auth_env_free(&ga);
    if (!sess) return false;

    int idx = app->term_count++;
    mcode_term_tab *tab = &app->terms[idx];
    memset(tab, 0, sizeof *tab);
    tab->session = sess;
    tab->is_custom_cmd = (exe != NULL && exe[0] != '\0');
    snprintf(tab->cwd, sizeof tab->cwd, "%s", (cwd && cwd[0]) ? cwd : "");
    snprintf(tab->project_id, sizeof tab->project_id, "%s",
             (project_id && project_id[0]) ? project_id : "");
    app->term_next_num++;
    tab->id = app->term_next_num;
    if (label_override && label_override[0]) {
        snprintf(tab->label, sizeof tab->label, "%s", label_override);
    } else {
        const char *base = NULL;
        if (cwd && cwd[0]) {
            const char *sl = strrchr(cwd, '/');
#ifdef _WIN32
            const char *bs = strrchr(cwd, '\\');
            if (bs && (!sl || bs > sl)) sl = bs;
#endif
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

    if (app->terms[idx].session) {
        cui_vterm_destroy(app->terms[idx].session);
        app->terms[idx].session = NULL;
    }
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
        if (app->terms[i].session) {
            cui_vterm_destroy(app->terms[i].session);
            app->terms[i].session = NULL;
        }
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
    for (int i = 0; i < app->term_count; ++i) {
        cui_vterm_session *s = app->terms[i].session;
        if (!s) continue;
        if (cui_vterm_poll(s)) dirty = true;
        if (app->store.show_terminal_panel && cui_vterm_is_running(s)) {
            vis_run = true;
        }
    }
    if (out_any_visible_running) *out_any_visible_running = vis_run;
    return dirty;
}

void mcode_ui_destroy_all_terminals(mcode_app *app) {
    if (!app) return;
    for (int i = 0; i < app->term_count; ++i) {
        if (app->terms[i].session) {
            cui_vterm_destroy(app->terms[i].session);
            app->terms[i].session = NULL;
        }
    }
    app->term_count = 0;
    app->active_term = -1;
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

static void restart_active_terminal(mcode_app *app, const char *project_id, const char *cwd) {
    if (!app) return;
    app->term_search_open = false;
    app->term_search_buf[0] = '\0';
    app->term_search_applied[0] = '\0';
    mcode_term_tab *tab = (app->active_term >= 0 && app->active_term < app->term_count)
        ? &app->terms[app->active_term] : NULL;
    if (!tab || !mcode_ui_term_tab_matches(tab, project_id, cwd)) {
        mcode_ui_ensure_terminal_for(app, project_id, cwd, true);
        return;
    }
    cui_vterm_desc desc = make_term_desc(cwd);
    if (tab->session) {
        cui_vterm_restart(tab->session, &desc);
    } else {
        tab->session = cui_vterm_create(&desc);
    }
    snprintf(tab->cwd, sizeof tab->cwd, "%s", (cwd && cwd[0]) ? cwd : "");
    app->term_want_focus = true;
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

    mcode_ui_ensure_terminal_for(app, proj_id, cwd, false);
    mcode_term_tab *cur_tab = (app->active_term >= 0 && app->active_term < app->term_count)
        ? &app->terms[app->active_term] : NULL;
    if (cur_tab && !mcode_ui_term_tab_matches(cur_tab, proj_id, cwd)) {
        cur_tab = NULL;
    }
    cui_vterm_session *term = cur_tab ? cur_tab->session : NULL;
    int scope_count = count_scope_tabs(app, proj_id, cwd);

    bool exited = term && cui_vterm_has_exited(term);
    int exit_code = term ? cui_vterm_exit_code(term) : 0;

    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    cui_color bar_bg = mcode_ui_chrome_bg(ui);

    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = bar_bg, .gap = 0) {
        /* Terminal toolbar with multi-tab strip + quick actions */
        cui_row(ui, .width = CUI_FILL, .height = CUI_PX(34), .bg = bar_bg,
                .pad_x = 10, .gap = 5, .align = CUI_ALIGN_CENTER) {
            cui_icon(ui, CUI_ICON_SQUARE_TERMINAL, 14, CUI_COLOR_TEXT_SECONDARY);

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
                exited = term && cui_vterm_has_exited(term);
                exit_code = term ? cui_vterm_exit_code(term) : 0;
            }
            if (close_idx >= 0) {
                mcode_ui_close_terminal_tab(app, close_idx);
                cur_tab = (app->active_term >= 0 && app->active_term < app->term_count)
                    ? &app->terms[app->active_term] : NULL;
                if (cur_tab && !mcode_ui_term_tab_matches(cur_tab, proj_id, cwd)) {
                    cur_tab = NULL;
                }
                term = cur_tab ? cur_tab->session : NULL;
                exited = term && cui_vterm_has_exited(term);
                exit_code = term ? cui_vterm_exit_code(term) : 0;
            }

            if (mcode_ui_can_add_terminal_tab(app, proj_id, cwd)) {
                if (cui_icon_button(ui, CUI_ICON_PLUS, .size = CUI_SIZE_SM,
                                    .variant = CUI_BUTTON_GHOST,
                                    .tooltip = "New Terminal Tab")) {
                    mcode_ui_add_terminal_tab(app, cwd, proj_id);
                    cur_tab = active_term_tab(app);
                    term = cur_tab ? cur_tab->session : NULL;
                    exited = term && cui_vterm_has_exited(term);
                    exit_code = term ? cui_vterm_exit_code(term) : 0;
                }
            }

            if (exited) {
                char code_lbl[32];
                snprintf(code_lbl, sizeof code_lbl, "exit %d", exit_code);
                cui_badge(ui, code_lbl,
                          .tone = exit_code == 0 ? CUI_TONE_SUCCESS : CUI_TONE_DANGER);
                if (cui_button(ui, "Restart", .variant = CUI_BUTTON_OUTLINE,
                               .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW,
                               .tooltip = "Restart shell in this tab")) {
                    const char *rcwd = (cur_tab && cur_tab->cwd[0]) ? cur_tab->cwd : cwd;
                    restart_active_terminal(app, proj_id, rcwd);
                    cur_tab = active_term_tab(app);
                    if (cur_tab) cur_tab->is_custom_cmd = false;
                    term = cur_tab ? cur_tab->session : NULL;
                    exited = term && cui_vterm_has_exited(term);
                    exit_code = term ? cui_vterm_exit_code(term) : 0;
                }
            }

            if (proj && proj->action_count > 0) {
                cui_box(ui, .width = CUI_PX(1), .height = CUI_PX(16),
                        .bg = CUI_COLOR_BORDER) {}
                for (int i = 0; i < proj->action_count && i < 4; ++i) {
                    cui_push_id_int(ui, 100 + i);
                    if (cui_button(ui, proj->actions[i].name, .variant = CUI_BUTTON_OUTLINE,
                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_PLAY,
                                   .tooltip = proj->actions[i].command)) {
                        mcode_ui_run_terminal_cmd(app, ui, proj->actions[i].command, cwd);
                        cur_tab = active_term_tab(app);
                        term = cur_tab ? cur_tab->session : NULL;
                        exited = term && cui_vterm_has_exited(term);
                        exit_code = term ? cui_vterm_exit_code(term) : 0;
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
                                            .on_key = on_term_key,
                                            .user = app,
                                            .theme = &term_theme);
            cui_pop_id(ui);
            app->term_widget_id = cui_last_id(ui);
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
