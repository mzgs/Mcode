#include "mcode_ui_internal.h"
#include "platform.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool rect_contains(cui_rect r, cui_vec2 p) {
    return r.w > 0.0f && r.h > 0.0f &&
           p.x >= r.x && p.x <= r.x + r.w &&
           p.y >= r.y && p.y <= r.y + r.h;
}

static void sync_sidebar_search_cache(mcode_app *app) {
    if (!app) return;
    if (!app->thread_search[0]) {
        app->thread_search_cached_query[0] = '\0';
        app->thread_search_hit_count = 0;
        return;
    }
    if (strcmp(app->thread_search, app->thread_search_cached_query) == 0 &&
        app->thread_search_cached_rev == app->store.revision) {
        return;
    }
    if (!app->thread_search_hits || app->thread_search_hit_cap < MCODE_SEARCH_THREAD_MAX) {
        char (*buf)[MCODE_ID_MAX] = realloc(app->thread_search_hits,
                                            (size_t)MCODE_SEARCH_THREAD_MAX * sizeof *buf);
        if (!buf) return;
        app->thread_search_hits = buf;
        app->thread_search_hit_cap = MCODE_SEARCH_THREAD_MAX;
    }
    app->thread_search_hit_count = mcode_store_search_threads(
        &app->store, app->thread_search, app->thread_search_hits, app->thread_search_hit_cap);
    snprintf(app->thread_search_cached_query, sizeof app->thread_search_cached_query,
             "%s", app->thread_search);
    app->thread_search_cached_rev = app->store.revision;
}

/* Ranks how strongly a project name matches query (higher = shown first):
 * 4 = exact, 3 = prefix, 2 = word-start substring, 1 = substring, 0 = no match. */
static int project_name_match_rank(const char *name, const char *query) {
    if (!name || !name[0] || !query || !query[0]) return 0;
    size_t nlen = strlen(name);
    size_t qlen = strlen(query);
    if (qlen > nlen) return 0;

    int best = 0;
    for (size_t i = 0; i + qlen <= nlen; ++i) {
        size_t k = 0;
        while (k < qlen &&
               tolower((unsigned char)name[i + k]) == tolower((unsigned char)query[k])) {
            ++k;
        }
        if (k < qlen) continue;
        if (i == 0 && qlen == nlen) return 4;
        int rank;
        if (i == 0) rank = 3;
        else if (name[i - 1] == ' ' || name[i - 1] == '-' ||
                 name[i - 1] == '_' || name[i - 1] == '.' || name[i - 1] == '/') rank = 2;
        else rank = 1;
        if (rank > best) best = rank;
    }
    return best;
}

static bool thread_matches_query(mcode_app *app, const mcode_thread *t, const mcode_project *p) {
    if (!app->thread_search[0]) return true;
    for (int i = 0; i < app->thread_search_hit_count; ++i) {
        if (strcmp(app->thread_search_hits[i], t->id) == 0) return true;
    }
    if (mcode_ui_contains_icase(t->title, app->thread_search)) return true;
    if (t->branch[0] && mcode_ui_contains_icase(t->branch, app->thread_search)) return true;
    if (p && project_name_match_rank(p->name, app->thread_search) > 0) return true;
    return false;
}

static cui_color sidebar_surface_bg(cui_ctx *ui) {
    return mcode_ui_chrome_bg(ui);
}

static cui_color sidebar_hover_bg(cui_ctx *ui, float strength) {
    cui_color base = sidebar_surface_bg(ui);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    return cui_mix(base, fg, strength);
}

static bool draw_thread_status_glyph(cui_ctx *ui, const mcode_thread *t,
                                     bool running, bool needs_approval, bool needs_question,
                                     bool last_failed, bool unread) {
    bool needs_attention = needs_approval || needs_question;
    if (!needs_attention && !running && !last_failed &&
        t->state != MCODE_THREAD_SETTLED &&
        t->state != MCODE_THREAD_SNOOZED &&
        !unread) {
        return false;
    }

    cui_box(ui, .id = "tglyph", .width = CUI_PX(14), .height = CUI_PX(14),
            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        if (needs_approval) {
            cui_icon(ui, CUI_ICON_SHIELD, 12.5f, CUI_COLOR_WARNING);
        } else if (needs_question) {
            cui_icon(ui, CUI_ICON_CIRCLE_HELP, 12.5f,
                     app_theme_has_accent(ui) ? CUI_COLOR_ACCENT : CUI_COLOR_INFO);
        } else if (running) {
            cui_spinner(ui, 11.5f);
        } else if (last_failed) {
            cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 12.5f, CUI_COLOR_DANGER);
        } else if (t->state == MCODE_THREAD_SETTLED) {
            cui_icon(ui, CUI_ICON_CHECK, 12.0f,
                     cui_alpha(cui_color_of(ui, CUI_COLOR_SUCCESS), 0.78f));
        } else if (t->state == MCODE_THREAD_SNOOZED) {
            cui_icon(ui, CUI_ICON_CLOCK, 12.0f,
                     cui_alpha(cui_color_of(ui, CUI_COLOR_WARNING), 0.85f));
        } else {
            cui_box(ui, .width = CUI_PX(6), .height = CUI_PX(6), .radius = 3.0f,
                    .bg = CUI_COLOR_SUCCESS) {}
        }
    }
    return true;
}

/* Returns false if the thread was deleted during this frame. */
static bool draw_thread_row(mcode_app *app, cui_ctx *ui, int idx, bool show_project_name) {
    if (idx < 0 || idx >= app->store.thread_count) return false;
    mcode_thread *t = &app->store.threads[idx];
    char tid_copy[MCODE_ID_MAX];
    snprintf(tid_copy, sizeof tid_copy, "%s", t->id);
    const mcode_project *p = mcode_store_find_project(&app->store, t->project_id);
    bool comparison = t->comparison_id[0] != '\0';
    bool is_selected = strcmp(app->store.selected_thread_id, t->id) == 0;
    mcode_thread *run = t;
    if (comparison && !is_selected) {
        mcode_thread *selected = mcode_store_selected_thread(&app->store);
        if (selected && strcmp(selected->comparison_id, t->id) == 0) {
            run = selected;
            is_selected = true;
        }
    }
    bool rem_offline = false;
    if (mcode_thread_is_remote(t) && app->remote) {
        const mcode_remote_worker *rw = mcode_remote_find_worker(app->remote, t->remote_worker_id);
        rem_offline = (mcode_remote_worker_link(app->remote, rw) == MCODE_WORKER_LINK_OFFLINE);
    }
    const mcode_thread *running = (!rem_offline && mcode_thread_is_running(t)) ? t : NULL;
    bool needs_approval = mcode_thread_needs_approval(t);
    bool needs_question = mcode_thread_needs_question(t);
    bool last_failed = mcode_thread_last_failed(t);
    bool unread = t->has_unread && (!is_selected || t != run);
    if (comparison) {
        /* A test's runs are created together and ordered by insertion position. */
        for (int i = idx + 1; i < app->store.thread_count; ++i) {
            const mcode_thread *other = &app->store.threads[i];
            if (strcmp(other->comparison_id, t->id) != 0) break;
            if (!running && mcode_thread_is_running(other)) running = other;
            needs_approval |= mcode_thread_needs_approval(other);
            needs_question |= mcode_thread_needs_question(other);
            last_failed |= mcode_thread_last_failed(other);
            unread |= other->has_unread && (!is_selected || other != run);
        }
    }
    bool needs_attention = needs_approval || needs_question;
    bool muted_state = (t->state == MCODE_THREAD_SNOOZED || t->state == MCODE_THREAD_SETTLED);

    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    cui_color warn = cui_color_of(ui, CUI_COLOR_WARNING);
    cui_color acc = cui_color_of(ui, app_theme_has_accent(ui) ? CUI_COLOR_ACCENT : CUI_COLOR_INFO);

    cui_push_id(ui, t->id);

    cui_id row_id = cui_make_id(ui, "trow");
    bool hov = rect_contains(cui_get_rect(ui, row_id), cui_mouse_pos(ui));

    cui_card_opts row_opts = {
        .id = "trow",
        .width = CUI_FILL,
        .pad_x = 7,
        .pad_y = 6,
        .gap = 2,
        .hoverable = true,
        .border = -1.0f,
        .radius = 7.0f,
        .bg = CUI_RGBA(0x00000001u),
    };

    if (needs_attention) {
        cui_color base = sidebar_surface_bg(ui);
        cui_color tint = needs_approval ? warn : acc;
        row_opts.bg = cui_mix(base, tint, is_selected ? (dark ? 0.16f : 0.14f)
                                                      : (hov ? 0.12f : 0.09f));
        row_opts.border = 1.0f;
        row_opts.border_color = cui_alpha(tint, is_selected ? 0.45f : 0.28f);
    } else if (is_selected) {
        row_opts.bg = cui_color_of(ui, CUI_COLOR_SURFACE);
        row_opts.border = 1.0f;
        row_opts.border_color = dark ? cui_color_of(ui, CUI_COLOR_BORDER) : cui_alpha(fg, 0.10f);
    } else if (hov) {
        row_opts.bg = sidebar_hover_bg(ui, dark ? 0.06f : 0.045f);
    }

    bool clicked = cui_card_begin(ui, &row_opts);

    /* Top line: optional status glyph + title + live timer/review + subtle provider icon */
    bool has_glyph = false;
    cui_row(ui, .width = CUI_FILL, .gap = 7, .align = CUI_ALIGN_CENTER) {
        has_glyph = draw_thread_status_glyph(ui, t, running, needs_approval, needs_question,
                                             last_failed, unread);

        cui_color title_color;
        if (is_selected) {
            title_color = CUI_COLOR_FOREGROUND;
        } else if (muted_state) {
            title_color = CUI_COLOR_TEXT_MUTED;
        } else {
            title_color = cui_mix(fg, cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY), 0.30f);
        }
        cui_text(ui, t->title,
                 .font = is_selected ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                 .size = 13.5f,
                 .color = title_color,
                 .width = CUI_FILL,
                 .nowrap = true);

        if (needs_approval) {
            cui_badge(ui, "Review", .tone = CUI_TONE_WARNING, .size = CUI_SIZE_SM);
        } else if (needs_question) {
            cui_badge(ui, "Question",
                      .tone = app_theme_has_accent(ui) ? CUI_TONE_ACCENT : CUI_TONE_INFO,
                      .size = CUI_SIZE_SM);
        } else if (running) {
            char elapsed[24];
            float secs = (float)(mcode_now_mono() - running->run_started_mono);
            mcode_ui_format_elapsed(secs, elapsed, sizeof elapsed);
            cui_text(ui, elapsed, .font = CUI_FONT_MONO, .size = 11.5f,
                     .color = CUI_COLOR_TEXT_SECONDARY, .tabular = true);
        }

        int qcnt = mcode_thread_queued_count(run);
        if (qcnt > 0) {
            char qbuf[16];
            snprintf(qbuf, sizeof qbuf, "+%d", qcnt);
            cui_badge(ui, qbuf, .tone = CUI_TONE_NEUTRAL, .size = CUI_SIZE_SM);
        }

        float icon_alpha = is_selected ? 0.65f
                         : muted_state ? 0.26f
                         : hov         ? 0.55f
                                       : 0.36f;
        cui_color icon_tint = cui_alpha(cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY), icon_alpha);
        if (comparison) cui_icon(ui, CUI_ICON_LAYERS, 14.0f, icon_tint);
        else mcode_ui_draw_provider_icon(app, ui, t->agent, 14.0f, icon_tint);
    }

    /* Optional second line: cleanly indented under the title text */
    char meta[192] = "";
    if (comparison) {
        snprintf(meta, sizeof meta, "%s%sMulti-Provider Test%s",
                 (show_project_name && p) ? p->name : "",
                 (show_project_name && p) ? " · " : "",
                 t->state == MCODE_THREAD_SNOOZED ? " · snoozed" : "");
    } else if (show_project_name && p) {
        snprintf(meta, sizeof meta, "%s%s%s",
                 p->name,
                 (t->is_worktree && t->branch[0]) ? " · worktree" : "",
                 (t->state == MCODE_THREAD_SNOOZED) ? " · snoozed" : "");
    } else if (t->is_worktree && t->branch[0]) {
        snprintf(meta, sizeof meta, "%s%s",
                 t->branch,
                 (t->state == MCODE_THREAD_SNOOZED) ? " · snoozed" : "");
    } else if (t->state == MCODE_THREAD_SNOOZED) {
        snprintf(meta, sizeof meta, "Snoozed");
    }
    if (meta[0]) {
        cui_color meta_color = cui_alpha(
            cui_color_of(ui, CUI_COLOR_TEXT_MUTED),
            is_selected ? 0.92f : 0.78f);
        cui_row(ui, .width = CUI_FILL, .pad_left = has_glyph ? 21.0f : 0.0f,
                .gap = 4, .align = CUI_ALIGN_CENTER) {
            cui_text(ui, meta, .size = 12.0f, .color = meta_color,
                     .width = CUI_FILL, .nowrap = true);
        }
    }

    cui_card_end(ui);

    bool deleted = false;
    char run_id[MCODE_ID_MAX];
    snprintf(run_id, sizeof run_id, "%s", run->id);
    cui_context_menu(ui, "tmenu") {
        if (t->state != MCODE_THREAD_ACTIVE) {
            if (cui_menu_item(ui, "Move to Active", .icon = CUI_ICON_INBOX)) {
                t->state = MCODE_THREAD_ACTIVE;
                mcode_ui_mark_dirty(app);
            }
        }
        if (t->state != MCODE_THREAD_SNOOZED) {
            if (cui_menu_item(ui, "Snooze", .icon = CUI_ICON_CLOCK)) {
                t->state = MCODE_THREAD_SNOOZED;
                mcode_ui_mark_dirty(app);
            }
        }
        if (t->state != MCODE_THREAD_SETTLED) {
            if (cui_menu_item(ui, "Mark Settled", .icon = CUI_ICON_CHECK)) {
                t->state = MCODE_THREAD_SETTLED;
                mcode_ui_mark_dirty(app);
            }
        }
        if (mcode_thread_is_running(run)) {
            if (cui_menu_item(ui, "Stop Turn", .icon = CUI_ICON_SQUARE)) {
                mcode_ui_stop_thread(app, ui, run);
            }
        }
        if (mcode_thread_queued_count(run) > 0) {
            if (!mcode_thread_is_running(run)) {
                if (cui_menu_item(ui, "Send Next Queued", .icon = CUI_ICON_PLAY)) {
                    mcode_ui_send_next_queued(app, ui, run);
                }
            }
            if (cui_menu_item(ui, "Clear Queued Messages", .icon = CUI_ICON_TRASH_2)) {
                mcode_ui_clear_queue(app, ui, run);
            }
        }
        cui_menu_separator(ui);
        if (cui_menu_item(ui, "Rename Thread...", .icon = CUI_ICON_PENCIL)) {
            mcode_ui_open_rename_thread(app, t);
        }
        if (cui_menu_item(ui, comparison ? "Fork Run" : "Fork Thread", .icon = CUI_ICON_COPY)) {
            mcode_ui_fork_thread(app, ui, run_id, -1);
            run = mcode_store_find_thread(&app->store, run_id);
        }
        if (run && cui_menu_item(ui, comparison ? "Export Run as Markdown..." : "Export as Markdown...",
                                 .icon = CUI_ICON_DOWNLOAD)) {
            mcode_ui_export_thread_markdown(app, ui, run);
        }
        if (run && cui_menu_item(ui, app_open_folder_label(), .icon = CUI_ICON_FOLDER_OPEN)) {
            if (run->workdir[0] && !cui_app_open_url(run->workdir)) {
                app_chrome_notify(app->chrome, ui, "Could not open folder.", CUI_TONE_DANGER);
            }
        }
        if (run && cui_menu_item(ui, "Refresh Diff", .icon = CUI_ICON_REFRESH_CW)) {
            mcode_ui_refresh_thread_diff(run);
        }
        if (cui_menu_item(ui, comparison ? "Remove Test from Mcode" : "Delete Thread",
                          .icon = CUI_ICON_TRASH_2, .danger = true)) {
            mcode_ui_delete_thread(app, ui, tid_copy);
            deleted = true;
        }
    }

    if (clicked && !deleted) {
        mcode_ui_select_thread(app, run_id);
    }
    cui_pop_id(ui);
    return !deleted;
}

enum {
    SIDEBAR_PROJECT_DEFAULT_THREADS = 3,
};

static bool draw_sidebar_more_row(cui_ctx *ui, const char *id, const char *icon, const char *lbl) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_id lid = cui_make_id(ui, id);
    bool lhov = rect_contains(cui_get_rect(ui, lid), cui_mouse_pos(ui));
    bool clk = cui_card_begin(ui, &(cui_card_opts){
        .id = id,
        .dir = CUI_ROW,
        .align = CUI_ALIGN_CENTER,
        .width = CUI_FILL,
        .pad_x = 7,
        .pad_y = 5,
        .gap = 7,
        .hoverable = true,
        .border = -1.0f,
        .radius = 7.0f,
        .bg = lhov ? sidebar_hover_bg(ui, dark ? 0.06f : 0.045f)
                   : CUI_RGBA(0x00000001u),
    });
    cui_box(ui, .width = CUI_PX(14), .height = CUI_PX(14),
            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        cui_icon(ui, icon, 12.5f,
                 lhov ? CUI_COLOR_TEXT_SECONDARY : CUI_COLOR_TEXT_MUTED);
    }
    cui_text(ui, lbl, .size = 12.5f,
             .color = lhov ? CUI_COLOR_TEXT_SECONDARY : CUI_COLOR_TEXT_MUTED,
             .width = CUI_FILL, .nowrap = true);
    cui_card_end(ui);
    return clk;
}

static bool draw_load_more_row(cui_ctx *ui, const char *id, int remaining) {
    if (remaining <= 0) return false;
    int batch = remaining < MCODE_THREADS_PAGE_SIZE ? remaining : MCODE_THREADS_PAGE_SIZE;
    char lbl[64];
    if (remaining > batch) {
        snprintf(lbl, sizeof lbl, "Load %d more (%d left)", batch, remaining);
    } else {
        snprintf(lbl, sizeof lbl, "Load %d more", remaining);
    }
    return draw_sidebar_more_row(ui, id, CUI_ICON_CHEVRON_DOWN, lbl);
}

/* Draws one collapsible project section and its non-settled threads.
 * Sets *out_visible when the section was visible (not filtered out).
 * Returns false if the project was removed during this frame. */
static bool draw_project_section(mcode_app *app, cui_ctx *ui, int proj_idx, bool *out_visible) {
    mcode_project *p = &app->store.projects[proj_idx];
    char proj_id[MCODE_ID_MAX];
    snprintf(proj_id, sizeof proj_id, "%s", p->id);

    bool searching = (app->thread_search[0] != '\0');
    bool proj_name_matches = !searching ||
                             project_name_match_rank(p->name, app->thread_search) > 0;

    bool proj_rem_offline = false;
    if (mcode_project_is_remote(p) && app->remote) {
        const mcode_remote_worker *rw = mcode_remote_find_worker(app->remote, p->remote_worker_id);
        proj_rem_offline = (mcode_remote_worker_link(app->remote, rw) == MCODE_WORKER_LINK_OFFLINE);
    }

    int matching_open_count = 0;
    int running_count = 0;
    int review_count = 0;
    bool has_selected_thread = false;
    for (int i = 0; i < app->store.thread_count; ++i) {
        const mcode_thread *t = &app->store.threads[i];
        if (t->is_draft) continue;
        if (strcmp(t->project_id, proj_id) != 0) continue;
        if (t->state == MCODE_THREAD_SETTLED) continue;
        if (!proj_rem_offline && mcode_thread_is_running(t)) ++running_count;
        if (mcode_thread_needs_attention(t)) ++review_count;
        if (strcmp(app->store.selected_thread_id, t->id) == 0) has_selected_thread = true;
        if (!mcode_thread_is_comparison_child(t) &&
            (proj_name_matches || thread_matches_query(app, t, p))) ++matching_open_count;
    }

    if (searching && !proj_name_matches && matching_open_count == 0) {
        return true;
    }
    if (out_visible) *out_visible = true;

    const app_settings *settings = app->chrome ? app_chrome_settings(app->chrome) : NULL;
    bool caret_only = settings && settings->mcode.project_collapse_caret_only;
    bool expanded = searching || !p->collapsed;
    bool is_active_proj = has_selected_thread ||
                          (strcmp(app->store.selected_project_id, proj_id) == 0);
    bool removed = false;
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);

    cui_push_id(ui, proj_id);

    cui_column(ui, .width = CUI_FILL, .gap = 3) {
        /* Project header row: clickable toggle + new thread screen + subtle 1-click "+" action */
        cui_vec2 mp = cui_mouse_pos(ui);
        cui_id cid = cui_make_id(ui, "pcaret");
        cui_id hid = cui_make_id(ui, "phdr");
        cui_id pid = cui_make_id(ui, "padd");
        bool caret_hov = caret_only && rect_contains(cui_get_rect(ui, cid), mp);
        bool hdr_hov = rect_contains(cui_get_rect(ui, hid), mp);
        bool add_hov = rect_contains(cui_get_rect(ui, pid), mp);
        bool row_hov = caret_hov || hdr_hov || add_hov;

        cui_row(ui, .width = CUI_FILL, .gap = 2, .align = CUI_ALIGN_CENTER) {
            bool caret_clicked = false;
            if (caret_only) {
                cui_color caret_bg = caret_hov
                    ? sidebar_hover_bg(ui, dark ? 0.12f : 0.08f)
                    : CUI_RGBA(0x00000001u);
                cui_color caret_ic = caret_hov
                    ? CUI_COLOR_FOREGROUND
                    : cui_alpha(fg, row_hov ? 0.65f : 0.40f);
                caret_clicked = cui_card_begin(ui, &(cui_card_opts){
                    .id = "pcaret",
                    .width = CUI_PX(24),
                    .height = CUI_PX(24),
                    .pad = 1,
                    .hoverable = true,
                    .radius = 6.0f,
                    .bg = caret_bg,
                    .border = -1.0f,
                });
                cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
                        .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                    cui_icon(ui, expanded ? CUI_ICON_CHEVRON_DOWN : CUI_ICON_CHEVRON_RIGHT,
                             12.5f, caret_ic);
                }
                cui_card_end(ui);
                cui_tooltip(ui, searching ? "Expanded while filtering"
                                          : (expanded ? "Collapse project" : "Expand project"));
            }

            cui_color hbg = hdr_hov
                ? sidebar_hover_bg(ui, dark ? 0.065f : 0.045f)
                : CUI_RGBA(0x00000001u);

            bool hdr_clicked = cui_card_begin(ui, &(cui_card_opts){
                .id = "phdr",
                .dir = CUI_ROW,
                .align = CUI_ALIGN_CENTER,
                .width = CUI_FILL,
                .pad_x = caret_only ? 5 : 6,
                .pad_y = 4,
                .gap = 6,
                .hoverable = true,
                .border = -1.0f,
                .radius = 7.0f,
                .bg = hbg,
            });
            if (!caret_only) {
                cui_icon(ui, expanded ? CUI_ICON_CHEVRON_DOWN : CUI_ICON_CHEVRON_RIGHT,
                         12.5f, cui_alpha(fg, hdr_hov ? 0.65f : 0.40f));
            }

            mcode_ui_draw_project_badge(ui, p->name, 19.0f);

            cui_text(ui, p->name,
                     .font = CUI_FONT_MEDIUM,
                     .size = 13.5f,
                     .color = (expanded || is_active_proj)
                                  ? CUI_COLOR_FOREGROUND
                                  : CUI_COLOR_TEXT_SECONDARY,
                     .width = CUI_FILL,
                     .nowrap = true);

            if (review_count > 0) {
                char rlbl[24];
                if (review_count == 1) snprintf(rlbl, sizeof rlbl, "Review");
                else snprintf(rlbl, sizeof rlbl, "Review (%d)", review_count);
                cui_badge(ui, rlbl, .tone = CUI_TONE_WARNING, .dot = true, .size = CUI_SIZE_SM);
            } else if (running_count > 0) {
                cui_spinner(ui, 11.5f);
            }
            cui_card_end(ui);

            char tip[MCODE_PATH_MAX + 32];
            mcode_git_shorten_home_path(p->path, tip, sizeof tip);
            cui_tooltip(ui, tip);

            /* Right-click project management menu */
            cui_context_menu(ui, "pmenu") {
                if (cui_menu_item(ui, "New Thread", .icon = CUI_ICON_PLUS)) {
                    mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                    if (cur) {
                        mcode_ui_set_project_collapsed(app, cur, false);
                        mcode_ui_quick_new_thread(app, ui, cur);
                    }
                }
                if (cui_menu_item(ui, "New Thread (Custom Options...)",
                                  .icon = CUI_ICON_SLIDERS_HORIZONTAL)) {
                    mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                    if (cur) mcode_ui_open_new_thread_dialog(app, cur);
                }
                if (cui_menu_item(ui, "Multi-Provider Test...", .icon = CUI_ICON_LAYERS)) {
                    mcode_ui_open_provider_test(app, mcode_store_find_project(&app->store, proj_id));
                }
                cui_menu_separator(ui);
                if (!mcode_project_is_remote(p)) {
                    if (cui_menu_item(ui, app_open_folder_label(), .icon = CUI_ICON_FOLDER_OPEN)) {
                        mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                        if (cur && cur->path[0] && !cui_app_open_url(cur->path)) {
                            app_chrome_notify(app->chrome, ui, "Could not open folder.", CUI_TONE_DANGER);
                        }
                    }
                    {
                        char ed_lbl[64];
                        mcode_ui_editor_action_label(app, ed_lbl, sizeof ed_lbl);
                        if (cui_menu_item(ui, ed_lbl, .icon = CUI_ICON_CODE)) {
                            mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                            if (cur && cur->path[0]) {
                                mcode_ui_open_in_editor(app, ui, cur->path, cur->path, 0, true);
                            }
                        }
                    }
                }
                {
                    mcode_project *cur_gh = mcode_store_find_project(&app->store, proj_id);
                    char gh_slug[256];
                    if (cur_gh &&
                        mcode_github_extract_owner_repo(cur_gh->remote_url, gh_slug, sizeof gh_slug) &&
                        cui_menu_item(ui, "Open in GitHub", .icon = CUI_ICON_EXTERNAL_LINK)) {
                        char gh_url[320];
                        snprintf(gh_url, sizeof gh_url, "https://github.com/%s", gh_slug);
                        if (!cui_app_open_url(gh_url)) {
                            app_chrome_notify(app->chrome, ui, "Could not open GitHub.", CUI_TONE_DANGER);
                        }
                    }
                }
                if (cui_menu_item(ui, "Copy Path", .icon = CUI_ICON_COPY)) {
                    mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                    if (cur && cur->path[0]) {
                        cui_clipboard_set(ui, cur->path);
                    }
                }
                if (cui_menu_item(ui, "Quick Actions...", .icon = CUI_ICON_SQUARE_TERMINAL)) {
                    mcode_ui_open_project_actions_for(app, ui, proj_id);
                }
                if (!p->is_git_repo) {
                    if (cui_menu_item(ui, "Initialize Git Repository", .icon = CUI_ICON_GIT_BRANCH)) {
                        mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                        if (cur) mcode_ui_init_project_git(app, ui, cur);
                    }
                }
                if (cui_menu_item(ui, "Rename Project...", .icon = CUI_ICON_PENCIL)) {
                    mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                    if (cur) mcode_ui_open_rename_project(app, cur);
                }
                cui_menu_separator(ui);
                if (cui_menu_item(ui, "Remove from Mcode", .icon = CUI_ICON_TRASH_2, .danger = true)) {
                    mcode_ui_remove_project(app, ui, proj_id);
                    removed = true;
                }
            }

            if (caret_clicked && !removed && !searching) {
                mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                if (cur) {
                    mcode_ui_set_project_collapsed(app, cur, !cur->collapsed);
                    cui_request_redraw(ui);
                }
            }

            if (hdr_clicked && !removed) {
                mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                if (cur) {
                    bool next_collapsed = (searching || caret_only)
                        ? cur->collapsed
                        : !cur->collapsed;
                    mcode_ui_quick_new_thread(app, ui, cur);
                    cur = mcode_store_find_project(&app->store, proj_id);
                    if (cur) {
                        mcode_ui_set_project_collapsed(app, cur, next_collapsed);
                        if (!mcode_project_is_remote(cur)) mcode_ui_mark_dirty(app);
                    }
                }
            }

            if (!removed) {
                mcode_project *cur_for_add = mcode_store_find_project(&app->store, proj_id);
                char add_tip[192];
                snprintf(add_tip, sizeof add_tip, "New thread in %s",
                         cur_for_add ? cur_for_add->name : "Project");
                cui_color add_bg = add_hov
                    ? sidebar_hover_bg(ui, dark ? 0.12f : 0.08f)
                    : CUI_RGBA(0x00000001u);
                cui_color add_ic = (add_hov || row_hov)
                    ? CUI_COLOR_FOREGROUND
                    : cui_mix(fg, cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY), 0.35f);
                bool add_clicked = cui_card_begin(ui, &(cui_card_opts){
                    .id = "padd",
                    .width = CUI_PX(24),
                    .height = CUI_PX(24),
                    .pad = 1,
                    .hoverable = true,
                    .radius = 6.0f,
                    .bg = add_bg,
                    .border = -1.0f,
                });
                cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
                        .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                    cui_icon(ui, CUI_ICON_PLUS, 13.5f, add_ic);
                }
                cui_card_end(ui);
                cui_tooltip(ui, add_tip);
                if (add_clicked) {
                    mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                    if (cur) {
                        mcode_ui_set_project_collapsed(app, cur, false);
                        mcode_ui_quick_new_thread(app, ui, cur);
                    }
                }
            }
        }

        /* Nested threads under this project with a delicate vertical tree rail */
        if (!removed && expanded) {
            cui_color rail = cui_alpha(fg, dark ? 0.09f : 0.08f);
            cui_row(ui, .width = CUI_FILL, .pad_left = 11, .pad_bottom = 4, .gap = 6,
                    .align = CUI_ALIGN_STRETCH) {
                cui_box(ui, .width = CUI_PX(1), .bg = rail) {}
                cui_column(ui, .width = CUI_FILL, .gap = 2) {
                    mcode_project *cur_p = mcode_store_find_project(&app->store, proj_id);
                    bool show_all = searching || (cur_p && cur_p->show_all_threads);
                    int drawn = 0;
                    int hidden_loaded = 0;
                    for (int i = app->store.thread_count - 1; i >= 0; --i) {
                        mcode_thread *t = &app->store.threads[i];
                        if (t->is_draft || mcode_thread_is_comparison_child(t)) continue;
                        if (strcmp(t->project_id, proj_id) != 0) continue;
                        if (t->state == MCODE_THREAD_SETTLED) continue;
                        mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                        if (!proj_name_matches && !thread_matches_query(app, t, cur)) continue;
                        if (!show_all && drawn >= SIDEBAR_PROJECT_DEFAULT_THREADS) {
                            ++hidden_loaded;
                            continue;
                        }
                        ++drawn;
                        (void)draw_thread_row(app, ui, i, false);
                        if (i > app->store.thread_count) i = app->store.thread_count;
                    }
                    if (!searching) {
                        int remaining_open = mcode_store_project_unloaded_open_count(&app->store, proj_id);
                        if (!show_all) {
                            int more_count = hidden_loaded + remaining_open;
                            if (more_count > 0) {
                                char lbl[64];
                                snprintf(lbl, sizeof lbl, "Show more (%d)", more_count);
                                if (draw_sidebar_more_row(ui, "show-more-proj",
                                                          CUI_ICON_CHEVRON_DOWN, lbl)) {
                                    mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                                    if (cur) cur->show_all_threads = true;
                                    if (hidden_loaded == 0 && remaining_open > 0) {
                                        (void)mcode_store_load_more_project_threads(
                                            &app->store, proj_id, MCODE_THREADS_PAGE_SIZE);
                                    }
                                    cui_request_redraw(ui);
                                }
                            }
                        } else {
                            if (remaining_open > 0 &&
                                draw_load_more_row(ui, "load-more-proj", remaining_open)) {
                                if (mcode_store_load_more_project_threads(
                                        &app->store, proj_id, MCODE_THREADS_PAGE_SIZE) > 0) {
                                    cui_request_redraw(ui);
                                }
                            }
                            if (drawn > SIDEBAR_PROJECT_DEFAULT_THREADS) {
                                if (draw_sidebar_more_row(ui, "show-less-proj",
                                                          CUI_ICON_CHEVRON_UP, "Show less")) {
                                    mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                                    if (cur) cur->show_all_threads = false;
                                    cui_request_redraw(ui);
                                }
                            } else if (remaining_open == 0) {
                                mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                                if (cur) cur->show_all_threads = false;
                            }
                        }
                    }
                    if (drawn == 0 && !searching &&
                        mcode_store_project_unloaded_open_count(&app->store, proj_id) == 0) {
                        cui_id nid = cui_make_id(ui, "empty-new-thr");
                        bool nhov = rect_contains(cui_get_rect(ui, nid), cui_mouse_pos(ui));
                        bool nclk = cui_card_begin(ui, &(cui_card_opts){
                            .id = "empty-new-thr",
                            .dir = CUI_ROW,
                            .align = CUI_ALIGN_CENTER,
                            .width = CUI_FILL,
                            .pad_x = 7,
                            .pad_y = 6,
                            .gap = 7,
                            .hoverable = true,
                            .border = -1.0f,
                            .radius = 7.0f,
                            .bg = nhov ? sidebar_hover_bg(ui, dark ? 0.06f : 0.045f)
                                       : CUI_RGBA(0x00000001u),
                        });
                        cui_box(ui, .width = CUI_PX(14), .height = CUI_PX(14),
                                .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                            cui_icon(ui, CUI_ICON_PLUS, 13.0f,
                                     nhov ? CUI_COLOR_TEXT_SECONDARY : CUI_COLOR_TEXT_MUTED);
                        }
                        cui_text(ui, "New thread", .size = 13.0f,
                                 .color = nhov ? CUI_COLOR_TEXT_SECONDARY : CUI_COLOR_TEXT_MUTED,
                                 .width = CUI_FILL, .nowrap = true);
                        cui_card_end(ui);
                        if (nclk) {
                            mcode_project *cur = mcode_store_find_project(&app->store, proj_id);
                            if (cur) mcode_ui_quick_new_thread(app, ui, cur);
                        }
                    }
                }
            }
        }
    }

    cui_pop_id(ui);
    return !removed;
}

static bool project_belongs_to_scope(const mcode_project *p, const char *worker_id) {
    if (worker_id) {
        return mcode_project_is_remote(p) && strcmp(p->remote_worker_id, worker_id) == 0;
    }
    return !mcode_project_is_remote(p);
}

typedef struct {
    bool has_matching_projs;
    bool has_selected;
    int running_count;
    int review_count;
} worker_sidebar_summary;

static worker_sidebar_summary summarize_remote_worker(mcode_app *app, const char *worker_id,
                                                      bool searching, bool offline) {
    worker_sidebar_summary s = {0};
    for (int pi = 0; pi < app->store.project_count; ++pi) {
        const mcode_project *p = &app->store.projects[pi];
        if (!project_belongs_to_scope(p, worker_id)) continue;
        if (strcmp(app->store.selected_project_id, p->id) == 0) s.has_selected = true;
        if (searching && project_name_match_rank(p->name, app->thread_search) > 0) {
            s.has_matching_projs = true;
        }
    }
    for (int ti = 0; ti < app->store.thread_count; ++ti) {
        const mcode_thread *t = &app->store.threads[ti];
        if (t->is_draft || t->state == MCODE_THREAD_SETTLED) continue;
        if (!mcode_thread_is_remote(t) || strcmp(t->remote_worker_id, worker_id) != 0) continue;
        if (!offline && mcode_thread_is_running(t)) ++s.running_count;
        if (mcode_thread_needs_attention(t)) ++s.review_count;
        if (strcmp(app->store.selected_thread_id, t->id) == 0) s.has_selected = true;
        if (searching && !s.has_matching_projs && !mcode_thread_is_comparison_child(t)) {
            const mcode_project *p = mcode_store_find_project(&app->store, t->project_id);
            if (p && project_belongs_to_scope(p, worker_id) && thread_matches_query(app, t, p)) {
                s.has_matching_projs = true;
            }
        }
    }
    return s;
}

/* Snapshot project IDs in display order so mid-frame promotion or removal cannot
 * duplicate or skip a section. Returns the number of projects in this scope. */
static int draw_project_sections_for(mcode_app *app, cui_ctx *ui,
                                     const char *worker_id, bool searching,
                                     bool *any_visible) {
    int nproj = app->store.project_count;
    char stack_ids[64][MCODE_ID_MAX];
    char (*ordered_ids)[MCODE_ID_MAX] = stack_ids;
    if (nproj > 64) {
        ordered_ids = malloc((size_t)nproj * sizeof *ordered_ids);
    }
    int nout = 0;
    if (ordered_ids) {
        if (searching) {
            for (int pass = 4; pass >= 0; --pass) {
                for (int pi = 0; pi < nproj; ++pi) {
                    if (!project_belongs_to_scope(&app->store.projects[pi], worker_id)) continue;
                    if (project_name_match_rank(app->store.projects[pi].name,
                                                app->thread_search) == pass) {
                        snprintf(ordered_ids[nout++], MCODE_ID_MAX, "%s",
                                 app->store.projects[pi].id);
                    }
                }
            }
        } else {
            for (int pi = 0; pi < nproj; ++pi) {
                if (!project_belongs_to_scope(&app->store.projects[pi], worker_id)) continue;
                snprintf(ordered_ids[nout++], MCODE_ID_MAX, "%s",
                         app->store.projects[pi].id);
            }
        }
        for (int oi = 0; oi < nout; ++oi) {
            int pi = -1;
            for (int j = 0; j < app->store.project_count; ++j) {
                if (strcmp(app->store.projects[j].id, ordered_ids[oi]) == 0) {
                    pi = j;
                    break;
                }
            }
            if (pi >= 0) {
                (void)draw_project_section(app, ui, pi, any_visible);
            }
        }
        if (ordered_ids != stack_ids) free(ordered_ids);
    } else {
        for (int pi = 0; pi < app->store.project_count; ++pi) {
            if (!project_belongs_to_scope(&app->store.projects[pi], worker_id)) continue;
            ++nout;
            if (!draw_project_section(app, ui, pi, any_visible)) {
                --pi;
            }
        }
    }
    return nout;
}

typedef struct {
    bool hovered;
    bool pressed;
} folder_plus_paint;

static void paint_folder_plus_btn(cui_ctx *ui, cui_rect r, void *user) {
    const folder_plus_paint *p = (const folder_plus_paint *)user;
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    cui_color base_bg = mcode_ui_chrome_input_bg(ui);
    cui_color bg = p->pressed ? cui_mix(base_bg, fg, dark ? 0.14f : 0.08f)
                 : p->hovered ? cui_mix(base_bg, fg, dark ? 0.08f : 0.04f)
                              : base_bg;
    cui_color bdr = p->hovered ? cui_color_of(ui, CUI_COLOR_BORDER_STRONG)
                               : cui_color_of(ui, CUI_COLOR_BORDER);
    cui_draw_rect_border(ui, r, CUI_CORNERS(8.0f), bg, bdr, 1.0f);

    cui_color ic = p->hovered ? fg : cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY);
    cui_draw_icon(ui, CUI_ICON_FOLDER, r, 15.0f, ic);

    /* Centered "+" inside the Lucide folder body (matching Lucide folder-plus) */
    float cx = r.x + r.w * 0.5f;
    float cy = r.y + r.h * 0.5f + 1.0f;
    float arm = 2.0f;
    cui_draw_line(ui, (cui_vec2){ cx - arm, cy }, (cui_vec2){ cx + arm, cy }, 1.25f, ic);
    cui_draw_line(ui, (cui_vec2){ cx, cy - arm }, (cui_vec2){ cx, cy + arm }, 1.25f, ic);
}

void mcode_ui_draw_sidebar(mcode_app *app, cui_ctx *ui) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    cui_color sidebar_bg = sidebar_surface_bg(ui);

    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL,
               .bg = sidebar_bg, .pad_top = 10, .pad_bottom = 0, .gap = 10) {

        /* Unified filter input + add-project button */
        cui_row(ui, .width = CUI_FILL, .pad_x = 10, .gap = 6, .align = CUI_ALIGN_CENTER) {
            cui_color search_bg = mcode_ui_chrome_input_bg(ui);
            cui_color search_bdr = cui_color_of(ui, CUI_COLOR_BORDER);
            int sf = cui_search(ui, "thread-search", app->thread_search, sizeof app->thread_search,
                                .placeholder = "Filter projects & threads...",
                                .size = CUI_SIZE_SM,
                                .font_size = 13.0f,
                                .width = CUI_FILL,
                                .bg = search_bg,
                                .border_color = search_bdr,
                                .radius = 8.0f);
            if (sf & CUI_CHANGED) {
                cui_scroll_to(ui, "sidebar-threads", 0.0f);
            }
            sync_sidebar_search_cache(app);

            cui_id aid = cui_make_id(ui, "add-project-btn");
            bool ahov = rect_contains(cui_get_rect(ui, aid), cui_mouse_pos(ui));
            folder_plus_paint fpp = { ahov, ahov && cui_mouse_down(ui, CUI_MOUSE_LEFT) };
            cui_canvas_result acr = cui_canvas(ui, "add-project-btn", CUI_PX(30), CUI_PX(30),
                                               paint_folder_plus_btn, &fpp, sizeof fpp);
#ifdef __APPLE__
            cui_tooltip(ui, "Open, create, or clone a project  (Cmd Shift O)");
#else
            cui_tooltip(ui, "Open, create, or clone a project  (Ctrl Shift O)");
#endif
            if (acr.clicked) {
                mcode_ui_open_project_dialog(app, MCODE_PROJ_DIALOG_OPEN);
            }
        }

        /* Project tree + settled section.
         * Span the scroll area across the full sidebar width and reserve a 14px
         * right gutter inside its content so the 12px overlay scrollbar zone never
         * overlaps or intercepts project "+" buttons. */
        cui_scroll(ui, .id = "sidebar-threads", .width = CUI_FILL, .height = CUI_FILL,
                   .gap = 0, .fade_edges = true, .fade_color = sidebar_bg) {
            cui_column(ui, .width = CUI_FILL,
                       .pad_left = 10, .pad_right = 14, .pad_bottom = 8, .gap = 6) {
            bool searching = (app->thread_search[0] != '\0');
            bool any_visible = false;

            int local_proj_count = 0;
            for (int pi = 0; pi < app->store.project_count; ++pi) {
                if (!mcode_project_is_remote(&app->store.projects[pi])) ++local_proj_count;
            }
            int remote_wcount = mcode_remote_worker_count(app->remote);

            if (local_proj_count == 0 && remote_wcount == 0) {
                cui_column(ui, .width = CUI_FILL, .pad_top = 36, .pad_bottom = 16,
                           .pad_x = 12, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_box(ui, .width = CUI_PX(36), .height = CUI_PX(36), .radius = 10,
                            .bg = cui_alpha(fg, dark ? 0.06f : 0.05f),
                            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                        cui_icon(ui, CUI_ICON_FOLDER_OPEN, 16, CUI_COLOR_TEXT_MUTED);
                    }
                    cui_text(ui, "No projects yet", .font = CUI_FONT_MEDIUM, .size = 13.5f,
                             .color = CUI_COLOR_TEXT_SECONDARY);
                    cui_text(ui, "Open a repo or create a folder to start.",
                             .size = 12.5f, .color = CUI_COLOR_TEXT_MUTED,
                             .align = CUI_TEXT_CENTER);
                    cui_gap(ui, 4);
                    cui_column(ui, .width = CUI_FILL, .gap = 5) {
                        if (cui_button(ui, "Open Folder", .variant = CUI_BUTTON_SECONDARY,
                                       .size = CUI_SIZE_SM, .icon = CUI_ICON_FOLDER_OPEN,
                                       .full_width = true, .radius = 8.0f)) {
                            mcode_ui_open_project_dialog(app, MCODE_PROJ_DIALOG_OPEN);
                        }
                        if (cui_button(ui, "New Project", .variant = CUI_BUTTON_GHOST,
                                       .size = CUI_SIZE_SM, .icon = CUI_ICON_PLUS,
                                       .full_width = true, .radius = 8.0f)) {
                            mcode_ui_open_project_dialog(app, MCODE_PROJ_DIALOG_CREATE);
                        }
                    }
                }
                any_visible = true;
            } else {
                (void)draw_project_sections_for(app, ui, NULL, searching, &any_visible);

                /* Orphan threads (defensive fallback if a thread has no project) */
                for (int i = app->store.thread_count - 1; i >= 0; --i) {
                    mcode_thread *t = &app->store.threads[i];
                    if (t->is_draft || mcode_thread_is_comparison_child(t)) continue;
                    if (t->state == MCODE_THREAD_SETTLED) continue;
                    if (mcode_store_find_project(&app->store, t->project_id)) continue;
                    if (!thread_matches_query(app, t, NULL)) continue;
                    any_visible = true;
                    (void)draw_thread_row(app, ui, i, true);
                    if (i > app->store.thread_count) i = app->store.thread_count;
                }
            }

            /* Remote Machines section */
            const app_settings *rset = app->chrome ? app_chrome_settings(app->chrome) : NULL;
            bool show_remote = (remote_wcount > 0) || (rset && rset->mcode.remote_enabled);
            if (show_remote) {
                cui_column(ui, .width = CUI_FILL, .pad_top = 4, .gap = 4) {
                    cui_box(ui, .width = CUI_FILL, .height = CUI_PX(1),
                            .bg = cui_alpha(fg, dark ? 0.08f : 0.07f)) {}
                    cui_row(ui, .width = CUI_FILL, .pad_x = 6, .pad_top = 2, .gap = 6,
                            .align = CUI_ALIGN_CENTER) {
                        cui_icon(ui, CUI_ICON_GLOBE, 12.0f, CUI_COLOR_TEXT_MUTED);
                        cui_text(ui, "REMOTE", .font = CUI_FONT_MEDIUM, .size = 11.0f,
                                 .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL, .nowrap = true);
                        if (cui_icon_button(ui, CUI_ICON_SETTINGS, .size = CUI_SIZE_SM,
                                            .variant = CUI_BUTTON_GHOST,
                                            .tooltip = "Remote Relay Settings")) {
                            app->chrome->settings_section = SETTINGS_SECTION_REMOTE;
                            app->chrome->settings_open = true;
                        }
                    }
                    if (remote_wcount == 0) {
                        char rerr[128] = "";
                        mcode_remote_status rst = mcode_remote_get_status(app->remote, rerr, sizeof rerr);
                        const char *msg = rst == MCODE_REMOTE_CONNECTED ? "No workers online"
                                        : rst == MCODE_REMOTE_CONNECTING ? "Connecting to relay..."
                                        : (rerr[0] ? rerr : "Disconnected");
                        cui_row(ui, .width = CUI_FILL, .pad_x = 8, .pad_y = 2, .gap = 6,
                                .align = CUI_ALIGN_CENTER) {
                            cui_box(ui, .width = CUI_PX(6), .height = CUI_PX(6), .radius = 3.0f,
                                    .bg = rst == MCODE_REMOTE_CONNECTED ? CUI_COLOR_SUCCESS
                                        : rst == MCODE_REMOTE_ERROR ? CUI_COLOR_DANGER
                                                                    : CUI_COLOR_WARNING) {}
                            cui_text(ui, msg, .size = 12.0f, .color = CUI_COLOR_TEXT_MUTED,
                                     .width = CUI_FILL, .nowrap = true);
                        }
                    } else {
                        any_visible = true;
                        for (int wi = 0; wi < remote_wcount; ++wi) {
                            const mcode_remote_worker *w = mcode_remote_worker_at(app->remote, wi);
                            if (!w) continue;
                            char wid_copy[MCODE_ID_MAX];
                            snprintf(wid_copy, sizeof wid_copy, "%s", w->id);
                            mcode_worker_link_state wlink = mcode_remote_worker_link(app->remote, w);
                            bool w_online = w->online;
                            bool w_synced = w->state_synced;
                            bool w_reconn = (wlink == MCODE_WORKER_LINK_RECONNECTING);
                            bool w_offline = (wlink == MCODE_WORKER_LINK_OFFLINE);
                            cui_color dot_bg = w_reconn ? CUI_COLOR_WARNING
                                             : w_offline ? cui_alpha(cui_color_of(ui, CUI_COLOR_TEXT_MUTED), 0.55f)
                                                         : CUI_COLOR_SUCCESS;
                            bool w_collapsed = w->collapsed;
                            worker_sidebar_summary ws = summarize_remote_worker(
                                app, wid_copy, searching, w_offline);
                            bool w_expanded = (searching && ws.has_matching_projs) || !w_collapsed;
                            bool dismissed = false;

                            cui_push_id(ui, wid_copy);
                            cui_column(ui, .width = CUI_FILL, .gap = 3) {
                                cui_id whid = cui_make_id(ui, "whdr");
                                bool whov = rect_contains(cui_get_rect(ui, whid), cui_mouse_pos(ui));

                                cui_row(ui, .width = CUI_FILL, .gap = 2, .align = CUI_ALIGN_CENTER) {
                                    bool whdr_clicked = cui_card_begin(ui, &(cui_card_opts){
                                        .id = "whdr",
                                        .dir = CUI_ROW,
                                        .align = CUI_ALIGN_CENTER,
                                        .width = CUI_FILL,
                                        .pad_x = 6,
                                        .pad_y = 4,
                                        .gap = 5,
                                        .hoverable = true,
                                        .border = -1.0f,
                                        .radius = 7.0f,
                                        .bg = whov ? sidebar_hover_bg(ui, dark ? 0.065f : 0.045f)
                                                   : CUI_RGBA(0x00000001u),
                                    });
                                    cui_icon(ui, w_expanded ? CUI_ICON_CHEVRON_DOWN : CUI_ICON_CHEVRON_RIGHT,
                                             12.5f, cui_alpha(fg, whov ? 0.65f : 0.40f));
                                    cui_box(ui, .width = CUI_PX(7), .height = CUI_PX(7), .radius = 3.5f,
                                            .bg = dot_bg) {}
                                    cui_icon(ui, CUI_ICON_MONITOR, 12.5f,
                                             w_offline ? CUI_COLOR_TEXT_MUTED : CUI_COLOR_TEXT_SECONDARY);
                                    cui_color name_col = w_offline
                                        ? CUI_COLOR_TEXT_MUTED
                                        : ((whov || (!w_expanded && ws.has_selected))
                                               ? CUI_COLOR_FOREGROUND
                                               : CUI_COLOR_TEXT_SECONDARY);
                                    cui_text(ui, w->name, .font = CUI_FONT_MEDIUM, .size = 12.5f,
                                             .color = name_col, .width = CUI_FILL, .nowrap = true);
                                    if (w_reconn) {
                                        cui_badge(ui, "Reconnecting", .tone = CUI_TONE_WARNING,
                                                  .size = CUI_SIZE_SM);
                                    } else if (w_offline) {
                                        cui_badge(ui, "Offline", .tone = CUI_TONE_NEUTRAL,
                                                  .size = CUI_SIZE_SM);
                                    } else if (!w_expanded && ws.review_count > 0) {
                                        char rlbl[24];
                                        if (ws.review_count == 1) snprintf(rlbl, sizeof rlbl, "Review");
                                        else snprintf(rlbl, sizeof rlbl, "Review (%d)", ws.review_count);
                                        cui_badge(ui, rlbl, .tone = CUI_TONE_WARNING, .dot = true,
                                                  .size = CUI_SIZE_SM);
                                    } else if (!w_expanded && ws.running_count > 0) {
                                        cui_spinner(ui, 11.0f);
                                    } else if (w->os[0]) {
                                        cui_text(ui, w->os, .size = 10.5f,
                                                 .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                                    }
                                    cui_card_end(ui);
                                    cui_tooltip(ui, (searching && ws.has_matching_projs)
                                                        ? "Expanded while filtering"
                                                        : (w_expanded ? "Collapse machine"
                                                                      : "Expand machine"));

                                    if (w_offline) {
                                        if (cui_icon_button(ui, CUI_ICON_X, .size = CUI_SIZE_SM,
                                                            .variant = CUI_BUTTON_GHOST,
                                                            .tooltip = "Remove offline machine from sidebar")) {
                                            if (mcode_remote_dismiss_worker(app->remote, &app->store, wid_copy)) {
                                                dismissed = true;
                                                cui_request_redraw(ui);
                                            }
                                        }
                                    } else if (!w_reconn) {
                                        if (cui_icon_button(ui, CUI_ICON_PLUS, .size = CUI_SIZE_SM,
                                                            .variant = CUI_BUTTON_GHOST,
                                                            .disabled = !w_online,
                                                            .tooltip = "Create or add project on remote machine")) {
                                            mcode_ui_open_remote_project_modal(app, wid_copy);
                                        }
                                    }

                                    if (whdr_clicked && !dismissed && !searching) {
                                        w_collapsed = !w_collapsed;
                                        mcode_ui_set_remote_worker_collapsed(
                                            app, wid_copy, w_collapsed);
                                        w_expanded = !w_collapsed;
                                        cui_request_redraw(ui);
                                    }
                                }

                                if (!dismissed && w_expanded && (!searching || ws.has_matching_projs)) {
                                    cui_color rail = cui_alpha(fg, dark ? 0.09f : 0.08f);
                                    cui_row(ui, .width = CUI_FILL, .pad_left = 11, .pad_bottom = 4,
                                            .gap = 6, .align = CUI_ALIGN_STRETCH) {
                                        cui_box(ui, .width = CUI_PX(1), .bg = rail) {}
                                        cui_column(ui, .width = CUI_FILL, .gap = 4) {
                                            int w_projs = draw_project_sections_for(
                                                app, ui, wid_copy, searching, &any_visible);
                                            if (w_projs == 0 && !searching) {
                                                cui_row(ui, .width = CUI_FILL, .pad_left = 4, .pad_y = 2,
                                                        .gap = 6, .align = CUI_ALIGN_CENTER) {
                                                    if (w_offline) {
                                                        cui_text(ui, "Offline — waiting to reconnect",
                                                                 .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                                                                 .nowrap = true);
                                                    } else if (w_reconn || !w_online) {
                                                        cui_spinner(ui, 11.0f);
                                                        cui_text(ui, "Reconnecting...",
                                                                 .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                                                                 .nowrap = true);
                                                    } else if (!w_synced) {
                                                        cui_spinner(ui, 11.0f);
                                                        cui_text(ui, "Syncing projects...",
                                                                 .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                                                                 .nowrap = true);
                                                    } else {
                                                        cui_text(ui, "Click + to create or add a project",
                                                                 .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                                                                 .nowrap = true);
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            cui_pop_id(ui);
                            if (dismissed) {
                                remote_wcount = mcode_remote_worker_count(app->remote);
                                --wi;
                            }
                        }
                    }
                }
            }

            /* Collapsible Settled threads across projects */
            int settled_count = 0;
            for (int i = 0; i < app->store.thread_count; ++i) {
                const mcode_thread *t = &app->store.threads[i];
                if (t->is_draft || mcode_thread_is_comparison_child(t)) continue;
                if (t->state != MCODE_THREAD_SETTLED) continue;
                const mcode_project *p = mcode_store_find_project(&app->store, t->project_id);
                if (thread_matches_query(app, t, p)) ++settled_count;
            }
            int unloaded_settled = searching ? 0 : mcode_store_unloaded_settled_count(&app->store);
            int total_settled_display = settled_count + unloaded_settled;
            if (total_settled_display > 0) {
                any_visible = true;
                cui_column(ui, .width = CUI_FILL, .pad_top = 4, .gap = 4) {
                    cui_box(ui, .width = CUI_FILL, .height = CUI_PX(1),
                            .bg = cui_alpha(fg, dark ? 0.08f : 0.07f)) {}
                    cui_gap(ui, 2);

                    cui_id sid = cui_make_id(ui, "settled-toggle");
                    bool shov = rect_contains(cui_get_rect(ui, sid), cui_mouse_pos(ui));
                    bool sclk = cui_card_begin(ui, &(cui_card_opts){
                        .id = "settled-toggle",
                        .dir = CUI_ROW,
                        .align = CUI_ALIGN_CENTER,
                        .width = CUI_FILL,
                        .pad_x = 6,
                        .pad_y = 5,
                        .gap = 6,
                        .hoverable = true,
                        .border = -1.0f,
                        .radius = 7.0f,
                        .bg = shov ? sidebar_hover_bg(ui, dark ? 0.065f : 0.045f)
                                   : CUI_RGBA(0x00000001u),
                    });
                    cui_icon(ui, app->store.settled_expanded
                                     ? CUI_ICON_CHEVRON_DOWN
                                     : CUI_ICON_CHEVRON_RIGHT,
                             12.5f, cui_alpha(fg, shov ? 0.65f : 0.40f));
                    cui_text(ui, "Settled", .font = CUI_FONT_MEDIUM, .size = 13.0f,
                             .color = shov ? CUI_COLOR_TEXT_SECONDARY : CUI_COLOR_TEXT_MUTED,
                             .width = CUI_FILL, .nowrap = true);
                    char cnt[16];
                    snprintf(cnt, sizeof cnt, "%d", total_settled_display);
                    cui_text(ui, cnt, .font = CUI_FONT_MONO, .size = 12.0f,
                             .color = CUI_COLOR_TEXT_MUTED, .tabular = true);
                    cui_card_end(ui);

                    if (sclk) {
                        app->store.settled_expanded = !app->store.settled_expanded;
                        mcode_ui_mark_dirty(app);
                    }

                    if (app->store.settled_expanded) {
                        cui_color rail = cui_alpha(fg, dark ? 0.07f : 0.065f);
                        cui_row(ui, .width = CUI_FILL, .pad_left = 11, .gap = 6,
                                .align = CUI_ALIGN_STRETCH) {
                            cui_box(ui, .width = CUI_PX(1), .bg = rail) {}
                            cui_column(ui, .width = CUI_FILL, .gap = 2) {
                                for (int pass = searching ? 4 : 0; pass >= 0; --pass) {
                                    for (int i = app->store.thread_count - 1; i >= 0; --i) {
                                        mcode_thread *t = &app->store.threads[i];
                                        if (t->is_draft || mcode_thread_is_comparison_child(t)) continue;
                                        if (t->state != MCODE_THREAD_SETTLED) continue;
                                        const mcode_project *p = mcode_store_find_project(&app->store, t->project_id);
                                        if (!thread_matches_query(app, t, p)) continue;
                                        if (searching &&
                                            project_name_match_rank(p ? p->name : NULL,
                                                                    app->thread_search) != pass) {
                                            continue;
                                        }
                                        (void)draw_thread_row(app, ui, i, true);
                                        if (i > app->store.thread_count) i = app->store.thread_count;
                                    }
                                }
                                if (!searching) {
                                    int rem_s = mcode_store_unloaded_settled_count(&app->store);
                                    if (rem_s > 0 && draw_load_more_row(ui, "load-more-settled", rem_s)) {
                                        if (mcode_store_load_more_settled_threads(
                                                &app->store, MCODE_THREADS_PAGE_SIZE) > 0) {
                                            cui_request_redraw(ui);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            if (searching && !any_visible) {
                cui_column(ui, .width = CUI_FILL, .pad_top = 28, .pad_x = 12, .gap = 8,
                           .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, CUI_ICON_SEARCH, 18, CUI_COLOR_TEXT_MUTED);
                    cui_text(ui, "No matching projects or threads", .font = CUI_FONT_MEDIUM, .size = 13.5f,
                             .color = CUI_COLOR_TEXT_SECONDARY);
                    if (cui_button(ui, "Clear filter", .variant = CUI_BUTTON_GHOST,
                                   .size = CUI_SIZE_SM)) {
                        app->thread_search[0] = '\0';
                    }
                }
            }
            }
        }
    }
}
