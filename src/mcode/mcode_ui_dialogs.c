#include "mcode_ui_internal.h"
#include "mcode_git.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void dlg_handle_escape(cui_ctx *ui, bool *open) {
    if (*open && cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
        *open = false;
        cui_key_consume(ui, CUI_KEY_ESCAPE);
    }
}

static void dlg_focus_last(cui_ctx *ui, bool *want_focus) {
    cui_id id = cui_last_id(ui);
    if (*want_focus && id != 0) {
        cui_set_focus(ui, id);
        cui_request_redraw(ui);
        *want_focus = false;
    }
}

static void format_join_preview(const char *parent, const char *leaf, char *out, size_t cap) {
    if (!out || cap == 0) return;
    char short_parent[MCODE_PATH_MAX];
    mcode_git_shorten_home_path(parent ? parent : "", short_parent, sizeof short_parent);
    size_t plen = strlen(short_parent);
    while (plen > 1 && (short_parent[plen - 1] == '/' || short_parent[plen - 1] == '\\')) {
        short_parent[--plen] = '\0';
    }
    const char *name = (leaf && leaf[0]) ? leaf : "<project-name>";
    if (short_parent[0]) {
        snprintf(out, cap, "%s/%s", short_parent, name);
    } else {
        snprintf(out, cap, "%s", name);
    }
}

static void try_create_project(mcode_app *app, cui_ctx *ui) {
    char created_path[MCODE_PATH_MAX] = "";
    char err[256] = "";
    if (!mcode_git_create_project_dir(app->new_proj_parent, app->new_proj_name,
                                      app->new_proj_init_git,
                                      created_path, sizeof created_path,
                                      err, sizeof err)) {
        snprintf(app->project_dialog_err, sizeof app->project_dialog_err, "%s",
                 err[0] ? err : "Could not create project folder.");
        return;
    }
    app->project_dialog_err[0] = '\0';
    mcode_ui_add_project_and_open(app, ui, created_path, app->new_proj_name);
    app->project_dialog_open = false;
}

static const mcode_project *find_project_by_github_slug(const mcode_app *app,
                                                        const char *full_name) {
    if (!app || !full_name || !full_name[0]) return NULL;
    char target[192] = "";
    for (size_t i = 0; full_name[i] && i + 1 < sizeof target; ++i) {
        target[i] = (char)tolower((unsigned char)full_name[i]);
        target[i + 1] = '\0';
    }
    for (int i = 0; i < app->store.project_count; ++i) {
        const mcode_project *p = &app->store.projects[i];
        char slug[192] = "";
        if (p->remote_url[0] &&
            mcode_github_extract_owner_repo(p->remote_url, slug, sizeof slug) &&
            strcmp(slug, target) == 0) {
            return p;
        }
    }
    return NULL;
}

static void draw_project_dialog_github(mcode_app *app, cui_ctx *ui, bool cloning) {
    if (app->github_state == MCODE_GITHUB_IDLE || app->github_state == MCODE_GITHUB_LOADING) {
        cui_box(ui, .pad_y = 28, .width = CUI_FILL, .align = CUI_ALIGN_CENTER) {
            cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_spinner(ui, 15);
                cui_text(ui, "Loading GitHub repositories...",
                         .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            }
        }
        return;
    }

    if (app->github_state == MCODE_GITHUB_NO_TOKEN) {
        cui_card(ui, .width = CUI_FILL, .pad = 16, .gap = 10, .muted = true, .radius = 8) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_icon(ui, CUI_ICON_LOCK, 16, CUI_COLOR_ACCENT);
                cui_text(ui, "GitHub token required", .font = CUI_FONT_MEDIUM, .size = 14);
            }
            cui_text(ui, "Enter your GitHub personal access token in Settings to browse and clone repositories, push, pull, and create Pull Requests.",
                     .size = 12.5f, .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL);
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                if (cui_button(ui, "Open Settings", .variant = CUI_BUTTON_PRIMARY,
                               .icon = CUI_ICON_SETTINGS)) {
                    mcode_ui_open_github_token_settings(app, ui);
                }
                if (cui_button(ui, "Create Token", .variant = CUI_BUTTON_OUTLINE,
                               .icon = CUI_ICON_EXTERNAL_LINK)) {
                    cui_app_open_url("https://github.com/settings/tokens");
                }
            }
        }
        return;
    }

    if (app->github_state == MCODE_GITHUB_ERROR) {
        cui_alert(ui, app->github_err[0] ? app->github_err : "Could not load GitHub repositories.",
                  .tone = CUI_TONE_DANGER);
        cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
            if (cui_button(ui, "Retry", .variant = CUI_BUTTON_PRIMARY,
                           .icon = CUI_ICON_REFRESH_CW)) {
                mcode_ui_github_refresh(app);
            }
            if (cui_button(ui, "Open Settings", .variant = CUI_BUTTON_OUTLINE,
                           .icon = CUI_ICON_SETTINGS)) {
                mcode_ui_open_github_token_settings(app, ui);
            }
        }
        return;
    }

    /* MCODE_GITHUB_READY */
    cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
        cui_icon(ui, CUI_ICON_CIRCLE_USER, 15, CUI_COLOR_TEXT_SECONDARY);
        char acct[128];
        snprintf(acct, sizeof acct, "@%s", app->github_username[0] ? app->github_username : "github");
        cui_text(ui, acct, .font = CUI_FONT_MEDIUM, .size = 13);
        if (app->github_repo_count > 0) {
            char cnt[16];
            snprintf(cnt, sizeof cnt, "%d", app->github_repo_count);
            cui_badge(ui, cnt, .size = CUI_SIZE_SM);
        }
        cui_spacer(ui);
        if (cui_icon_button(ui, CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM,
                            .variant = CUI_BUTTON_GHOST, .disabled = cloning,
                            .tooltip = "Refresh GitHub repositories")) {
            mcode_ui_github_refresh(app);
        }
        if (cui_button(ui, "Token Settings", .size = CUI_SIZE_SM, .variant = CUI_BUTTON_GHOST,
                       .icon = CUI_ICON_SETTINGS, .disabled = cloning,
                       .tooltip = "Change or clear your GitHub token in Settings")) {
            mcode_ui_open_github_token_settings(app, ui);
        }
    }

    cui_search(ui, "github-repo-filter", app->github_filter, sizeof app->github_filter,
               .placeholder = "Search GitHub repositories...",
               .size = CUI_SIZE_SM, .width = CUI_FILL, .disabled = cloning);
    dlg_focus_last(ui, &app->project_dialog_want_focus);

    if (app->github_repo_count == 0) {
        cui_box(ui, .pad_y = 18, .width = CUI_FILL) {
            cui_muted(ui, "No repositories found on this GitHub account.");
        }
    } else {
        float list_h = app->github_repo_count <= 4 ? (float)app->github_repo_count * 52.0f + 8.0f : 224.0f;
        cui_scroll(ui, .id = "github-repo-list", .width = CUI_FILL,
                   .height = CUI_PX(list_h), .gap = 4) {
            int shown = 0;
            for (int i = 0; i < app->github_repo_count; ++i) {
                const mcode_github_repo *r = &app->github_repos[i];
                if (app->github_filter[0] &&
                    !mcode_ui_contains_icase(r->full_name, app->github_filter) &&
                    !mcode_ui_contains_icase(r->description, app->github_filter) &&
                    !mcode_ui_contains_icase(r->language, app->github_filter)) {
                    continue;
                }
                ++shown;
                const mcode_project *existing = find_project_by_github_slug(app, r->full_name);
                bool cloning_this = cloning && strcmp(app->github_cloning_repo, r->full_name) == 0;

                cui_push_id_int(ui, i);
                bool clicked = cui_card_begin(ui, &(cui_card_opts){
                    .id = "githubrepo",
                    .dir = CUI_ROW,
                    .align = CUI_ALIGN_CENTER,
                    .width = CUI_FILL,
                    .pad_x = 10,
                    .pad_y = 7,
                    .gap = 8,
                    .hoverable = !cloning,
                    .muted = true,
                    .radius = 7,
                });
                cui_icon(ui, r->is_private ? CUI_ICON_LOCK : CUI_ICON_GIT_BRANCH, 14,
                         CUI_COLOR_TEXT_SECONDARY);
                cui_column(ui, .width = CUI_FILL, .gap = 2) {
                    cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                        cui_text(ui, r->full_name, .font = CUI_FONT_MEDIUM, .size = 13,
                                 .nowrap = true);
                        if (r->is_private) {
                            cui_badge(ui, "Private", .size = CUI_SIZE_SM);
                        }
                        if (r->is_archived) {
                            cui_badge(ui, "Archived", .size = CUI_SIZE_SM);
                        }
                        if (r->language[0]) {
                            cui_text(ui, r->language, .size = 11,
                                     .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                        }
                    }
                    if (r->description[0]) {
                        cui_text(ui, r->description, .size = 11.5f,
                                 .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL,
                                 .nowrap = true);
                    }
                }
                if (existing) {
                    cui_badge(ui, "Open", .tone = CUI_TONE_SUCCESS, .size = CUI_SIZE_SM);
                } else if (cloning_this) {
                    cui_spinner(ui, 13);
                } else {
                    cui_icon(ui, CUI_ICON_DOWNLOAD, 14, CUI_COLOR_ACCENT);
                }
                cui_card_end(ui);
                cui_pop_id(ui);

                if (clicked && !cloning) {
                    if (existing) {
                        char ppath[MCODE_PATH_MAX];
                        char pname[MCODE_NAME_MAX];
                        snprintf(ppath, sizeof ppath, "%s", existing->path);
                        snprintf(pname, sizeof pname, "%s", existing->name);
                        mcode_ui_add_project_and_open(app, ui, ppath, pname);
                        app->project_dialog_open = false;
                    } else {
                        mcode_ui_start_github_clone(app, ui, r, app->new_proj_parent);
                    }
                    break;
                }
            }
            if (shown == 0) {
                cui_box(ui, .pad = 8) {
                    cui_muted(ui, "No repositories match your search.");
                }
            }
        }
    }

    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_END) {
        int lf = cui_input(ui, "github-clone-parent", app->new_proj_parent,
                           sizeof app->new_proj_parent,
                           .label = "Clone into",
                           .placeholder = "~/.mcode/projects",
                           .size = CUI_SIZE_SM,
                           .disabled = cloning,
                           .width = CUI_FILL);
        if (lf & CUI_CHANGED) app->project_dialog_err[0] = '\0';
        if (cui_button(ui, "Browse...", .variant = CUI_BUTTON_OUTLINE, .size = CUI_SIZE_SM,
                       .icon = CUI_ICON_FOLDER_OPEN, .disabled = cloning)) {
            char dir[MCODE_PATH_MAX] = "";
            if (cui_app_file_dialog(NULL, &(cui_file_dialog_opts){
                    .kind = CUI_FILE_FOLDER,
                    .title = "Choose Parent Folder",
                }, dir, sizeof dir)) {
                snprintf(app->new_proj_parent, sizeof app->new_proj_parent, "%s", dir);
                app->project_dialog_err[0] = '\0';
            }
        }
    }

    if (cloning) {
        char status[256] = "";
        mcode_mutex_lock(&app->clone_mu);
        snprintf(status, sizeof status, "%s",
                 app->clone_status[0] ? app->clone_status : "Cloning repository...");
        mcode_mutex_unlock(&app->clone_mu);
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_spinner(ui, 14);
            cui_text(ui, status, .font = CUI_FONT_MONO, .size = 12,
                     .color = CUI_COLOR_TEXT_SECONDARY, .width = CUI_FILL, .nowrap = true);
        }
    }
}

static void draw_project_dialog(mcode_app *app, cui_ctx *ui) {
    bool was_open = app->project_dialog_open;
    bool cloning = (app->clone_proc != NULL);

    cui_dialog(ui, "Add Project", &app->project_dialog_open,
               .description = "Open a local folder, create a new project, clone a URL, or browse GitHub.",
               .width = 560) {
        dlg_handle_escape(ui, &app->project_dialog_open);
        static const char *const mode_labels[4] = {
            "Open Folder", "New Project", "Clone URL", "GitHub"
        };
        static const char *const mode_icons[4] = {
            CUI_ICON_FOLDER_OPEN, CUI_ICON_PLUS, CUI_ICON_DOWNLOAD, CUI_ICON_GIT_BRANCH
        };
        int seg_mode = app->project_dialog_mode;
        if (cui_segmented(ui, "proj-dialog-mode", mode_labels, 4, &seg_mode,
                          .icons = mode_icons, .full_width = true)) {
            if (!cloning && seg_mode != app->project_dialog_mode) {
                app->project_dialog_mode = seg_mode;
                app->project_dialog_err[0] = '\0';
                if (app->project_dialog_mode == MCODE_PROJ_DIALOG_OPEN) {
                    mcode_ui_refresh_discovered_repos(app);
                } else if (app->project_dialog_mode == MCODE_PROJ_DIALOG_GITHUB) {
                    mcode_ui_set_project_dialog_parent(app, MCODE_PROJ_DIALOG_GITHUB);
                    if (app->github_state == MCODE_GITHUB_IDLE &&
                        !(app->chrome && app->chrome->env_screenshot_mode)) {
                        mcode_ui_github_refresh(app);
                    }
                    app->project_dialog_want_focus = (app->github_state == MCODE_GITHUB_READY);
                } else {
                    mcode_ui_set_project_dialog_parent(
                        app, (mcode_project_dialog_mode)app->project_dialog_mode);
                    app->project_dialog_want_focus =
                        (app->project_dialog_mode == MCODE_PROJ_DIALOG_CREATE);
                }
            }
        }

        if (app->project_dialog_mode == MCODE_PROJ_DIALOG_OPEN) {
            if (cui_button(ui, "Choose Folder...", .variant = CUI_BUTTON_PRIMARY,
                           .icon = CUI_ICON_FOLDER_OPEN, .full_width = true)) {
                char path[MCODE_PATH_MAX] = "";
                if (cui_app_file_dialog(NULL, &(cui_file_dialog_opts){
                        .kind = CUI_FILE_FOLDER,
                        .title = "Select Project Folder",
                    }, path, sizeof path)) {
                    mcode_ui_add_project_and_open(app, ui, path, NULL);
                    app->project_dialog_open = false;
                }
            }

            cui_separator(ui);

            /* Quick-add list of discovered local Git repositories */
            int avail_count = 0;
            for (int i = 0; i < app->discovered_repo_count; ++i) {
                if (!mcode_store_find_project_by_path(&app->store, app->discovered_repos[i].path)) {
                    ++avail_count;
                }
            }

            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                cui_text(ui, "Detected local repositories", .font = CUI_FONT_MEDIUM, .size = 12.5f);
                if (avail_count > 0) {
                    char cnt[16];
                    snprintf(cnt, sizeof cnt, "%d", avail_count);
                    cui_badge(ui, cnt, .size = CUI_SIZE_SM);
                }
                cui_spacer(ui);
                if (cui_icon_button(ui, CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM,
                                    .variant = CUI_BUTTON_GHOST,
                                    .tooltip = "Rescan local developer folders")) {
                    mcode_ui_refresh_discovered_repos(app);
                }
            }

            if (avail_count > 5) {
                cui_search(ui, "disc-filter", app->discovered_filter, sizeof app->discovered_filter,
                           .placeholder = "Filter detected repositories...",
                           .size = CUI_SIZE_SM, .width = CUI_FILL);
            }

            if (avail_count == 0) {
                cui_box(ui, .pad_y = 14, .width = CUI_FILL) {
                    cui_muted(ui, "No additional Git repositories found in ~/Developer or ~/Projects. "
                                  "Use Choose Folder... above to open any directory.");
                }
            } else {
                float list_h = avail_count <= 4 ? (float)avail_count * 46.0f + 8.0f : 210.0f;
                cui_scroll(ui, .id = "disc-repo-list", .width = CUI_FILL,
                           .height = CUI_PX(list_h), .gap = 4) {
                    int shown = 0;
                    for (int i = 0; i < app->discovered_repo_count; ++i) {
                        const mcode_discovered_repo *r = &app->discovered_repos[i];
                        if (mcode_store_find_project_by_path(&app->store, r->path)) continue;
                        if (!mcode_ui_contains_icase(r->name, app->discovered_filter) &&
                            !mcode_ui_contains_icase(r->path, app->discovered_filter)) {
                            continue;
                        }
                        ++shown;
                        cui_push_id_int(ui, i);
                        bool clicked = cui_card_begin(ui, &(cui_card_opts){
                            .id = "drepo",
                            .dir = CUI_ROW,
                            .align = CUI_ALIGN_CENTER,
                            .width = CUI_FILL,
                            .pad_x = 10,
                            .pad_y = 7,
                            .gap = 8,
                            .hoverable = true,
                            .muted = true,
                            .radius = 7,
                        });
                        cui_icon(ui, CUI_ICON_FOLDER, 15, CUI_COLOR_TEXT_SECONDARY);
                        cui_column(ui, .width = CUI_FILL, .gap = 1) {
                            cui_text(ui, r->name, .font = CUI_FONT_MEDIUM, .size = 13,
                                     .nowrap = true);
                            char short_p[MCODE_PATH_MAX];
                            mcode_git_shorten_home_path(r->path, short_p, sizeof short_p);
                            cui_text(ui, short_p, .font = CUI_FONT_MONO, .size = 11,
                                     .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                        }
                        cui_icon(ui, CUI_ICON_PLUS, 14, CUI_COLOR_ACCENT);
                        cui_card_end(ui);
                        cui_pop_id(ui);

                        if (clicked) {
                            mcode_ui_add_project_and_open(app, ui, r->path, r->name);
                            app->project_dialog_open = false;
                            break;
                        }
                    }
                    if (shown == 0) {
                        cui_box(ui, .pad = 8) {
                            cui_muted(ui, "No repositories match your filter.");
                        }
                    }
                }
            }
        } else if (app->project_dialog_mode == MCODE_PROJ_DIALOG_CREATE) {
            int nf = cui_input(ui, "new-proj-name", app->new_proj_name, sizeof app->new_proj_name,
                               .label = "Project name",
                               .placeholder = "e.g. my-app",
                               .width = CUI_FILL);
            dlg_focus_last(ui, &app->project_dialog_want_focus);
            if (nf & CUI_CHANGED) app->project_dialog_err[0] = '\0';

            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_END) {
                int lf = cui_input(ui, "new-proj-parent", app->new_proj_parent,
                                   sizeof app->new_proj_parent,
                                   .label = "Location",
                                   .placeholder = "~/.mcode/projects",
                                   .width = CUI_FILL);
                if (lf & CUI_CHANGED) app->project_dialog_err[0] = '\0';
                if (cui_button(ui, "Browse...", .variant = CUI_BUTTON_OUTLINE,
                               .icon = CUI_ICON_FOLDER_OPEN)) {
                    char dir[MCODE_PATH_MAX] = "";
                    if (cui_app_file_dialog(NULL, &(cui_file_dialog_opts){
                            .kind = CUI_FILE_FOLDER,
                            .title = "Choose Parent Folder",
                        }, dir, sizeof dir)) {
                        snprintf(app->new_proj_parent, sizeof app->new_proj_parent, "%s", dir);
                        app->project_dialog_err[0] = '\0';
                    }
                }
            }

            char preview[MCODE_PATH_MAX + MCODE_NAME_MAX + 32];
            format_join_preview(app->new_proj_parent, app->new_proj_name, preview, sizeof preview);
            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                cui_icon(ui, CUI_ICON_FOLDER, 13, CUI_COLOR_TEXT_MUTED);
                cui_text(ui, preview, .font = CUI_FONT_MONO, .size = 11.5f,
                         .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL, .nowrap = true);
            }

            cui_switch(ui, "Initialize Git repository", &app->new_proj_init_git,
                       .description = "Runs git init so diffs and commits work immediately");

            if ((nf & CUI_SUBMITTED) && app->new_proj_name[0] && app->new_proj_parent[0]) {
                try_create_project(app, ui);
            }
        } else if (app->project_dialog_mode == MCODE_PROJ_DIALOG_CLONE) {
            int uf = cui_input(ui, "clone-url", app->clone_url, sizeof app->clone_url,
                               .label = "Git repository URL",
                               .placeholder = "https://github.com/owner/repo.git",
                               .disabled = cloning,
                               .width = CUI_FILL);
            if (uf & CUI_CHANGED) {
                app->project_dialog_err[0] = '\0';
                if (!app->clone_folder_edited) {
                    mcode_git_repo_name_from_url(app->clone_url, app->clone_folder,
                                                 sizeof app->clone_folder);
                }
            }

            int ff = cui_input(ui, "clone-folder", app->clone_folder, sizeof app->clone_folder,
                               .label = "Folder name",
                               .placeholder = "Derived automatically from URL",
                               .disabled = cloning,
                               .width = CUI_FILL);
            if (ff & CUI_CHANGED) {
                app->clone_folder_edited = (app->clone_folder[0] != '\0');
                app->project_dialog_err[0] = '\0';
            }

            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_END) {
                int lf = cui_input(ui, "clone-parent", app->new_proj_parent,
                                   sizeof app->new_proj_parent,
                                   .label = "Location",
                                   .placeholder = "~/.mcode/projects",
                                   .disabled = cloning,
                                   .width = CUI_FILL);
                if (lf & CUI_CHANGED) app->project_dialog_err[0] = '\0';
                if (cui_button(ui, "Browse...", .variant = CUI_BUTTON_OUTLINE,
                               .icon = CUI_ICON_FOLDER_OPEN, .disabled = cloning)) {
                    char dir[MCODE_PATH_MAX] = "";
                    if (cui_app_file_dialog(NULL, &(cui_file_dialog_opts){
                            .kind = CUI_FILE_FOLDER,
                            .title = "Choose Parent Folder",
                        }, dir, sizeof dir)) {
                        snprintf(app->new_proj_parent, sizeof app->new_proj_parent, "%s", dir);
                        app->project_dialog_err[0] = '\0';
                    }
                }
            }

            char preview[MCODE_PATH_MAX + MCODE_NAME_MAX + 32];
            format_join_preview(app->new_proj_parent, app->clone_folder, preview, sizeof preview);
            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                cui_icon(ui, CUI_ICON_FOLDER, 13, CUI_COLOR_TEXT_MUTED);
                cui_text(ui, preview, .font = CUI_FONT_MONO, .size = 11.5f,
                         .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL, .nowrap = true);
            }

            if (cloning) {
                char status[256] = "";
                mcode_mutex_lock(&app->clone_mu);
                snprintf(status, sizeof status, "%s",
                         app->clone_status[0] ? app->clone_status : "Cloning repository...");
                mcode_mutex_unlock(&app->clone_mu);
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_spinner(ui, 14);
                    cui_text(ui, status, .font = CUI_FONT_MONO, .size = 12,
                             .color = CUI_COLOR_TEXT_SECONDARY, .width = CUI_FILL, .nowrap = true);
                }
            }

            if (!cloning && ((uf & CUI_SUBMITTED) || (ff & CUI_SUBMITTED)) &&
                app->clone_url[0] && app->new_proj_parent[0] && app->clone_folder[0]) {
                mcode_ui_start_clone(app, ui, app->clone_url, app->new_proj_parent,
                                     app->clone_folder);
            }
        } else {
            draw_project_dialog_github(app, ui, cloning);
        }

        if (app->project_dialog_err[0]) {
            cui_alert(ui, app->project_dialog_err, .tone = CUI_TONE_DANGER);
        }

        cui_dialog_footer(ui) {
            if (cloning) {
                if (cui_button(ui, "Stop Clone", .variant = CUI_BUTTON_DANGER,
                               .icon = CUI_ICON_SQUARE)) {
                    mcode_ui_cancel_clone(app);
                }
            } else {
                bool is_close = (app->project_dialog_mode == MCODE_PROJ_DIALOG_OPEN ||
                                 app->project_dialog_mode == MCODE_PROJ_DIALOG_GITHUB);
                if (cui_button(ui, is_close ? "Close" : "Cancel")) {
                    app->project_dialog_open = false;
                }
            }

            if (app->project_dialog_mode == MCODE_PROJ_DIALOG_CREATE) {
                bool dis = !app->new_proj_name[0] || !app->new_proj_parent[0];
                if (cui_button(ui, "Create Project",
                               .variant = dis ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                               .icon = CUI_ICON_PLUS, .disabled = dis)) {
                    try_create_project(app, ui);
                }
            } else if (app->project_dialog_mode == MCODE_PROJ_DIALOG_CLONE) {
                bool dis = !app->clone_url[0] || !app->new_proj_parent[0] ||
                           !app->clone_folder[0];
                if (cui_button(ui, "Clone Project",
                               .variant = dis ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                               .icon = CUI_ICON_DOWNLOAD,
                               .loading = cloning, .disabled = dis)) {
                    mcode_ui_start_clone(app, ui, app->clone_url, app->new_proj_parent,
                                         app->clone_folder);
                }
            }
        }
    }

    /* If dialog was dismissed via Esc/backdrop while cloning, stop cleanly */
    if (was_open && !app->project_dialog_open) {
        if (app->clone_proc) mcode_ui_cancel_clone(app);
    }
}

static void draw_rename_project_dialog(mcode_app *app, cui_ctx *ui) {
    mcode_project *proj = mcode_store_find_project(&app->store, app->rename_project_id);
    if (!proj) {
        app->rename_project_open = false;
        return;
    }

    cui_dialog(ui, "Rename Project", &app->rename_project_open,
               .description = "Updates the display name in Mcode without renaming the folder on disk.",
               .width = 400) {
        dlg_handle_escape(ui, &app->rename_project_open);
        int f = cui_input(ui, "rename-proj-input", app->rename_project_buf,
                          sizeof app->rename_project_buf,
                          .label = "Display name",
                          .width = CUI_FILL);
        bool blank = mcode_ui_str_is_blank(app->rename_project_buf);
        bool save = (f & CUI_SUBMITTED) && !blank;

        cui_dialog_footer(ui) {
            if (cui_button(ui, "Cancel")) {
                app->rename_project_open = false;
            }
            if (cui_button(ui, "Save",
                           .variant = blank ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                           .disabled = blank)) {
                save = true;
            }
        }

        if (save) {
            const char *s = app->rename_project_buf;
            while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
            size_t len = strlen(s);
            while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                               s[len - 1] == '\r' || s[len - 1] == '\n')) {
                --len;
            }
            if (len > 0) {
                char trimmed[MCODE_NAME_MAX];
                snprintf(trimmed, sizeof trimmed, "%.*s", (int)len, s);
                if (mcode_project_is_remote(proj)) {
                    if (mcode_remote_rename_project(app->remote, proj->remote_worker_id,
                                                    proj->remote_project_id, trimmed)) {
                        snprintf(proj->name, sizeof proj->name, "%s", trimmed);
                        mcode_ui_promote_project(app, app->rename_project_id);
                        app->store.revision++;
                        app->rename_project_open = false;
                    } else {
                        app_chrome_notify(app->chrome, ui, "Remote relay is not connected.",
                                          CUI_TONE_DANGER);
                    }
                } else {
                    snprintf(proj->name, sizeof proj->name, "%s", trimmed);
                    mcode_ui_promote_project(app, app->rename_project_id);
                    mcode_ui_mark_dirty(app);
                    app->rename_project_open = false;
                }
            }
        }
    }
}

static void draw_rename_thread_dialog(mcode_app *app, cui_ctx *ui) {
    mcode_thread *thr = mcode_store_find_thread(&app->store, app->rename_thread_id);
    if (!thr) {
        app->rename_thread_open = false;
        return;
    }

    cui_dialog(ui, "Rename Thread", &app->rename_thread_open,
               .description = "Update the thread title shown in the sidebar.",
               .width = 420) {
        dlg_handle_escape(ui, &app->rename_thread_open);
        int f = cui_input(ui, "rename-thread-input", app->rename_thread_buf,
                          sizeof app->rename_thread_buf,
                          .label = "Thread title",
                          .placeholder = "Enter a thread title...",
                          .width = CUI_FILL);
        dlg_focus_last(ui, &app->rename_thread_want_focus);
        bool blank = mcode_ui_str_is_blank(app->rename_thread_buf);
        bool save = (f & CUI_SUBMITTED) && !blank;

        cui_dialog_footer(ui) {
            if (cui_button(ui, "Cancel")) {
                app->rename_thread_open = false;
            }
            if (cui_button(ui, "Save",
                           .variant = blank ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                           .disabled = blank)) {
                save = true;
            }
        }

        if (save) {
            const char *s = app->rename_thread_buf;
            while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
            size_t len = strlen(s);
            while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                               s[len - 1] == '\r' || s[len - 1] == '\n')) {
                --len;
            }
            if (len > 0) {
                snprintf(thr->title, sizeof thr->title, "%.*s", (int)len, s);
                thr->title_auto_fallback[0] = '\0';
                thr->updated_at = mcode_now_epoch();
                mcode_ui_mark_dirty(app);
                app->rename_thread_open = false;
            }
        }
    }
}

static void draw_new_thread_dialog(mcode_app *app, cui_ctx *ui) {
    cui_dialog(ui, "New Thread", &app->new_thread_open,
               .description = "Launch an AI coding thread with custom options.",
               .width = 480) {
        if (app->store.project_count > 0) {
            const char *proj_names[64];
            int n_proj = app->store.project_count < 64 ? app->store.project_count : 64;
            for (int i = 0; i < n_proj; ++i) proj_names[i] = app->store.projects[i].name;
            if (app->new_thread_project_idx < 0 || app->new_thread_project_idx >= n_proj) {
                app->new_thread_project_idx = 0;
            }
            cui_select(ui, "nt-project", proj_names, n_proj, &app->new_thread_project_idx,
                       .label = "Project", .width = CUI_FILL);

            static const char *const agent_labels[APP_AGENT_COUNT] = {
                "Claude Code", "Codex", "Antigravity CLI"
            };
            cui_text(ui, "Agent", .font = CUI_FONT_MEDIUM);
            if (cui_segmented(ui, "nt-agent", agent_labels, APP_AGENT_COUNT, &app->new_thread_agent,
                              .full_width = true)) {
                const app_settings *s = app_chrome_settings(app->chrome);
                snprintf(app->new_thread_model, sizeof app->new_thread_model, "%s",
                         mcode_agent_default_model(s, (app_agent_kind)app->new_thread_agent));
                app->new_thread_custom_model = false;
            }
            if (!app->cli_status.available[app->new_thread_agent]) {
                app_agent_kind miss_ag = (app_agent_kind)app->new_thread_agent;
                mcode_cli_updates_snapshot usnap;
                mcode_cli_updates_snapshot_get(&app->cli_updates, &usnap);
                const mcode_cli_update_info *ci = &usnap.items[miss_ag];
                cui_alert(ui, "CLI not detected",
                          .description = "Install the CLI below, or create the thread and configure its path in Settings.",
                          .tone = CUI_TONE_WARNING);
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER, .wrap = true) {
                    mcode_ui_draw_cli_install_button(app, ui, miss_ag, true,
                                                     CUI_SIZE_SM, CUI_BUTTON_PRIMARY);
                    if (ci->installing && ci->status_line[0]) {
                        cui_text(ui, ci->status_line, .font = CUI_FONT_MONO, .size = 11.0f,
                                 .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                    } else if (ci->error[0]) {
                        cui_text(ui, ci->error, .size = 11.0f, .color = CUI_COLOR_DANGER);
                    }
                }
            }

            cui_input(ui, "nt-title", app->new_thread_title, sizeof app->new_thread_title,
                      .label = "Title (optional)",
                      .placeholder = "e.g. Fix auth token refresh (auto-titled from first prompt)",
                      .width = CUI_FILL);

            {
                app_agent_kind ag = (app_agent_kind)app->new_thread_agent;
                const char *cli_def = (ag >= 0 && ag < APP_AGENT_COUNT)
                    ? app->models.cli_default_model[ag] : "";
                int cat_count = (ag >= 0 && ag < APP_AGENT_COUNT) ? app->models.count[ag] : 0;
                const char *model_labels[MCODE_MAX_MODELS_PER_AGENT + 2];
                char def_label[128];
                if (cli_def[0]) {
                    snprintf(def_label, sizeof def_label, "Auto (%s)",
                             mcode_model_display_label(&app->models, ag, cli_def));
                } else {
                    snprintf(def_label, sizeof def_label, "Auto");
                }
                model_labels[0] = def_label;

                int custom_idx = cat_count + 1;
                int sel_idx = 0;
                if (app->new_thread_custom_model) {
                    sel_idx = custom_idx;
                } else if (app->new_thread_model[0]) {
                    sel_idx = custom_idx;
                }
                for (int i = 0; i < cat_count; ++i) {
                    model_labels[i + 1] = app->models.items[ag][i].label[0]
                        ? app->models.items[ag][i].label
                        : app->models.items[ag][i].id;
                    if (!app->new_thread_custom_model && app->new_thread_model[0] &&
                        strcmp(app->new_thread_model, app->models.items[ag][i].id) == 0) {
                        sel_idx = i + 1;
                    }
                }
                model_labels[custom_idx] = "Custom model ID...";

                if (cui_select(ui, "nt-model-select", model_labels, custom_idx + 1, &sel_idx,
                               .label = "Model", .searchable = true, .width = CUI_FILL)) {
                    if (sel_idx == 0) {
                        app->new_thread_model[0] = '\0';
                        app->new_thread_custom_model = false;
                    } else if (sel_idx == custom_idx) {
                        app->new_thread_custom_model = true;
                    } else if (sel_idx >= 1 && sel_idx <= cat_count) {
                        snprintf(app->new_thread_model, sizeof app->new_thread_model, "%s",
                                 app->models.items[ag][sel_idx - 1].id);
                        app->new_thread_custom_model = false;
                    }
                }
                if (sel_idx == custom_idx) {
                    cui_input(ui, "nt-model-custom", app->new_thread_model,
                              sizeof app->new_thread_model,
                              .placeholder = "Enter custom model ID (e.g. sonnet, gpt-6.2-sol)",
                              .width = CUI_FILL);
                }
            }

            {
                static const mcode_permission_mode perm_modes[APP_PERM_COUNT] = {
                    MCODE_PERM_PLAN, MCODE_PERM_SUPERVISED,
                    MCODE_PERM_ACCEPT_EDITS, MCODE_PERM_FULL_ACCESS
                };
                static const char *const perm_labels[APP_PERM_COUNT] = {
                    "Plan", "Supervised", "Auto-accept edits", "Full access"
                };
                static const char *const perm_icons[APP_PERM_COUNT] = {
                    CUI_ICON_COMPASS, CUI_ICON_LOCK, CUI_ICON_SQUARE_PEN, CUI_ICON_TRIANGLE_ALERT
                };
                int perm_idx = 2;
                for (int i = 0; i < APP_PERM_COUNT; ++i) {
                    if (perm_modes[i] == app->new_thread_perm_mode) { perm_idx = i; break; }
                }
                if (cui_select(ui, "nt-perm-mode", perm_labels, APP_PERM_COUNT, &perm_idx,
                               .label = "Permissions", .icons = perm_icons, .width = CUI_FILL)) {
                    app->new_thread_perm_mode = perm_modes[perm_idx];
                }
            }

            mcode_project *sel_p = &app->store.projects[app->new_thread_project_idx];
            if (sel_p->is_git_repo && !mcode_project_is_remote(sel_p)) {
                cui_switch(ui, "Isolate in Git worktree", &app->new_thread_use_worktree,
                           .description = "Create a separate Git worktree & branch so parallel agents don't collide");
                if (app->new_thread_use_worktree) {
                    cui_input(ui, "nt-wt-branch", app->new_thread_worktree_branch,
                              sizeof app->new_thread_worktree_branch,
                              .label = "Worktree branch (optional)",
                              .placeholder = "Leave blank to auto-name (e.g. feat/refactor-auth)",
                              .width = CUI_FILL);
                }
            }
        } else {
            cui_secondary(ui, "Add a project folder first to create a thread.");
        }

        cui_dialog_footer(ui) {
            if (cui_button(ui, "Cancel")) {
                app->new_thread_open = false;
            }
            bool dis = app->store.project_count == 0;
            if (cui_button(ui, "Create Thread",
                           .variant = dis ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                           .icon = CUI_ICON_PLUS, .disabled = dis)) {
                mcode_project *p = &app->store.projects[app->new_thread_project_idx];
                mcode_ui_set_project_collapsed(app, p, false);
                app_agent_kind ag = (app_agent_kind)app->new_thread_agent;
                mcode_ui_save_default_model(app, ag, app->new_thread_model, NULL);
                mcode_ui_save_default_perm_mode(app, app->new_thread_perm_mode);
                mcode_ui_create_thread_ex(app, ui, p,
                                          app->new_thread_title,
                                          ag,
                                          app->new_thread_model,
                                          app->new_thread_perm_mode,
                                          app->new_thread_use_worktree,
                                          app->new_thread_worktree_branch);
                app->new_thread_open = false;
            }
        }
    }
}

static bool draw_provider_test_run(mcode_app *app, cui_ctx *ui, mcode_provider_test_run *run,
                                   bool compact, cui_id *focused) {
    static const char *const providers[] = { "Claude Code", "Codex", "Antigravity CLI" };
    static const char *const fallback_efforts[] = { "low", "medium", "high", "xhigh", "max" };
    bool changed = false;
    bool remove = false;
    cui_push_id_int(ui, run->id);
    cui_box(ui, .dir = compact ? CUI_COLUMN : CUI_ROW,
            .width = CUI_FILL, .gap = 8, .align = compact ? CUI_ALIGN_STRETCH : CUI_ALIGN_END) {
        if (cui_select(ui, "test-provider", providers, APP_AGENT_COUNT, &run->agent,
                       .label = "Provider", .width = compact ? CUI_FILL : CUI_PX(144))) {
            run->model[0] = run->effort[0] = '\0';
            run->custom_model = false;
            changed = true;
        }
        app_agent_kind agent = (app_agent_kind)run->agent;
        int count = app->models.count[agent];
        const char *models[MCODE_MAX_MODELS_PER_AGENT + 1];
        int index = -1;
        for (int i = 0; i < count; ++i) {
            const mcode_model_option *opt = &app->models.items[agent][i];
            models[i] = opt->label[0] ? opt->label : opt->id;
            if (strcmp(opt->id, run->model) == 0) index = i;
        }
        models[count] = "Custom model ID...";
        if (run->custom_model || (index < 0 && run->model[0])) index = count;
        if (cui_select(ui, "test-model", models, count + 1, &index,
                       .label = agent == APP_AGENT_AGY ? "Model / effort" : "Model",
                       .placeholder = "Choose a model", .searchable = true, .width = CUI_FILL)) {
            run->custom_model = index == count;
            snprintf(run->model, sizeof run->model, "%s",
                     run->custom_model ? "" : app->models.items[agent][index].id);
            run->effort[0] = '\0';
            changed = true;
        }
        if (agent != APP_AGENT_AGY) {
            const mcode_model_option *opt = mcode_model_find(&app->models, agent, run->model);
            const char *efforts[MCODE_MAX_EFFORTS_PER_MODEL + 2] = { "" };
            const char *labels[MCODE_MAX_EFFORTS_PER_MODEL + 2] = { "Default" };
            int n = 1;
            if (opt) {
                for (int i = 0; i < opt->effort_count; ++i) efforts[n++] = opt->efforts[i];
            } else if (index == count) {
                for (int i = 0; i < (agent == APP_AGENT_CLAUDE ? 5 : 4); ++i) efforts[n++] = fallback_efforts[i];
            }
            int effort = 0;
            for (int i = 1; i < n; ++i) {
                if (strcmp(efforts[i], run->effort) == 0) effort = i;
            }
            if (effort == 0 && run->effort[0]) {
                effort = n;
                efforts[n++] = run->effort;
            }
            for (int i = 1; i < n; ++i) labels[i] = mcode_effort_display_label(efforts[i]);
            if (cui_select(ui, "test-effort", labels, n, &effort,
                           .label = "Reasoning effort", .width = compact ? CUI_FILL : CUI_PX(132),
                           .disabled = n == 1)) {
                snprintf(run->effort, sizeof run->effort, "%s", efforts[effort]);
                changed = true;
            }
        }
        remove = cui_button(ui, "Remove", .variant = CUI_BUTTON_GHOST,
                            .disabled = app->provider_test_count == 1);
        if (cui_is_focused(ui, cui_last_id(ui))) *focused = cui_last_id(ui);
    }
    const mcode_model_option *model = mcode_model_find(&app->models, (app_agent_kind)run->agent, run->model);
    if (run->custom_model || (!model && run->model[0])) {
        if (cui_input(ui, "test-custom-model", run->model, sizeof run->model,
                      .label = "Custom model ID", .width = CUI_FILL) & CUI_CHANGED) changed = true;
    }
    const char *const fields[] = { "test-provider", "test-model", "test-effort", "test-custom-model" };
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
        cui_id id = cui_make_id(ui, fields[i]);
        if (cui_is_focused(ui, id)) *focused = id;
    }
    cui_pop_id(ui);
    if (changed) app->provider_test_error[0] = '\0';
    return remove;
}

static void draw_provider_test_dialog(mcode_app *app, cui_ctx *ui) {
    const mcode_project *proj = mcode_store_find_project(&app->store, app->provider_test_project_id);
    bool preparing = app->provider_test_setup != NULL;
    cui_dialog(ui, "Multi-Provider Test", &app->provider_test_open,
               .description = proj ? proj->name : NULL, .width = 648,
               .persistent = preparing, .no_close_button = preparing) {
        if (preparing) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_spinner(ui, 16);
                cui_secondary(ui, "Preparing Git worktrees…");
            }
        } else if (!proj) {
            cui_secondary(ui, "Open a project folder to run a multi-provider test.");
        } else {
            cui_vec2 viewport = cui_viewport_size(ui);
            bool compact = viewport.x < 580.0f;
            cui_id focused = 0;
            int remove = -1;
            const char *scroll_id = "provider-test-scroll";
            bool has_error = app->provider_test_error[0] != '\0';
            bool reveal_error = has_error && !app->provider_test_showed_error;
            app->provider_test_showed_error = has_error;
            if (app->provider_test_focus_task || reveal_error) cui_scroll_to(ui, scroll_id, 0);
            cui_column(ui, .id = scroll_id, .width = CUI_FILL, .scroll_y = true,
                       .max_height = fmaxf(54.0f, viewport.y - 238.0f)) {
                cui_column(ui, .id = "provider-test-fields", .width = CUI_FILL, .gap = 12, .pad = 4) {
                    if (has_error) cui_text(ui, app->provider_test_error, .color = CUI_COLOR_DANGER);
                    if (app->provider_test_focus_task) {
                        cui_set_focus(ui, cui_make_id(ui, "test-task"));
                        app->provider_test_focus_task = false;
                    }
                    cui_textarea(ui, "test-task", app->provider_test_task, sizeof app->provider_test_task,
                                 .label = "Task", .placeholder = "Describe the task each agent should run…",
                                 .height = viewport.y < 500.0f ? 60 : 102, .width = CUI_FILL);
                    if (cui_is_focused(ui, cui_last_id(ui))) focused = cui_last_id(ui);
                    cui_secondary(ui, "Switch between runs in one thread. Each run gets its own worktree from the current Git commit or a snapshot of the project files.");
                    for (int i = 0; i < app->provider_test_count; ++i) {
                        if (compact && i > 0) cui_separator(ui);
                        if (draw_provider_test_run(app, ui, &app->provider_test_runs[i], compact, &focused)) remove = i;
                    }
                    if (cui_button(ui, "Add Run", .variant = CUI_BUTTON_OUTLINE, .icon = CUI_ICON_PLUS,
                                   .disabled = app->provider_test_count >= MCODE_MAX_PROVIDER_TEST_RUNS)) {
                        int n = app->provider_test_count++;
                        app->provider_test_runs[n] = app->provider_test_runs[n - 1];
                        app->provider_test_runs[n].id = ++app->provider_test_next_id;
                        app->provider_test_error[0] = '\0';
                        cui_request_redraw(ui);
                    }
                    if (cui_is_focused(ui, cui_last_id(ui))) focused = cui_last_id(ui);
                }
            }
            if (remove >= 0) {
                --app->provider_test_count;
                memmove(&app->provider_test_runs[remove], &app->provider_test_runs[remove + 1],
                        (size_t)(app->provider_test_count - remove) * sizeof app->provider_test_runs[0]);
                app->provider_test_error[0] = '\0';
                cui_set_focus(ui, cui_make_id(ui, "Add Run"));
                cui_request_redraw(ui);
            }
            if (!reveal_error && focused && focused != app->provider_test_last_focus) {
                cui_rect field = cui_get_rect(ui, focused);
                cui_rect view = cui_get_rect(ui, cui_make_id(ui, scroll_id));
                cui_rect content = cui_get_rect(ui, cui_make_id(ui, "provider-test-fields"));
                if (view.h > 0 && field.h > 0 &&
                    (field.y < view.y || field.y + field.h > view.y + view.h)) {
                    cui_scroll_to(ui, scroll_id, field.y - content.y - 4.0f);
                    cui_request_redraw(ui);
                }
            }
            app->provider_test_last_focus = focused;
        }

        if (!preparing) {
            cui_dialog_footer(ui) {
                if (cui_button(ui, "Cancel")) app->provider_test_open = false;
                if (proj) {
                    char label[48];
                    snprintf(label, sizeof label, "Run %d Tests###run-provider-test", app->provider_test_count);
                    bool disabled = app->provider_test_count < 2 || mcode_ui_str_is_blank(app->provider_test_task);
                    if (cui_button(ui, app->provider_test_count < 2 ? "Run Tests###run-provider-test" : label,
                                   .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_PLAY,
                                   .disabled = disabled)) {
                        mcode_ui_start_provider_test(app, ui, proj);
                        cui_request_redraw(ui);
                    }
                }
            }
        }
    }
}

static void draw_git_dialog(mcode_app *app, cui_ctx *ui) {
    mcode_thread *t = mcode_store_selected_thread(&app->store);
    const char *title = app->git_dialog_is_pr ? "Push & Create Pull Request" : "Commit Changes";

    cui_dialog(ui, title, &app->git_dialog_open,
               .description = t ? t->branch : NULL,
               .width = 500) {
        if (t) {
            char summary[128];
            snprintf(summary, sizeof summary, "%d changed file(s) (+%d / -%d) in %s",
                     t->diff_file_count, t->total_added, t->total_removed,
                     t->branch[0] ? t->branch : "HEAD");
            cui_secondary(ui, summary);

            bool local_commit_busy = (app->git_op != NULL &&
                                      mcode_git_op_kind_of(app->git_op) == MCODE_GIT_OP_COMMIT);
            bool any_commit_busy = app->remote_commit_active || local_commit_busy;

            if (t->diff_file_count > 0 || !app->git_dialog_is_pr) {
                cui_column(ui, .width = CUI_FILL, .gap = 6) {
                    cui_label(ui, "Commit message");
                    mcode_ui_draw_commit_msg_input(
                        app, ui, "git-commit-msg", app->commit_msg, sizeof app->commit_msg,
                        "Describe your changes...", CUI_SIZE_MD, 0.0f,
                        (cui_color){ 0 }, (cui_color){ 0 }, 0.0f,
                        t->workdir, false, t->diff_file_count > 0 && !any_commit_busy,
                        MCODE_COMMIT_GEN_DIALOG);
                }
            }

            if (app->git_dialog_is_pr) {
                const mcode_project *tp = mcode_store_find_project(&app->store, t->project_id);
                bool pr_is_rem = mcode_thread_is_remote(t) || mcode_project_is_remote(tp);
                bool pr_gen = mcode_ui_is_generating_pr_desc(app);
                bool can_pr_gen = !pr_is_rem && t->workdir[0] != '\0';
                cui_column(ui, .width = CUI_FILL, .gap = 6) {
                    cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .gap = 6) {
                        cui_label(ui, "Pull Request title");
                        cui_spacer(ui);
                        if (pr_gen) {
                            cui_spinner(ui, 12.0f);
                            if (cui_button(ui, "Cancel###git-pr-autogen",
                                           .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                           .tooltip = "Cancel PR description generation")) {
                                mcode_ui_cancel_pr_desc_gen(app);
                            }
                        } else {
                            if (cui_button(ui, "Generate###git-pr-autogen",
                                           .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                           .icon = CUI_ICON_SPARKLES,
                                           .disabled = !can_pr_gen,
                                           .tooltip = can_pr_gen
                                               ? "Generate PR title & description from branch commits and diff"
                                               : "AI PR generation requires a local Git repository")) {
                                mcode_ui_start_pr_desc_gen(app, ui, t->workdir);
                            }
                        }
                    }
                    cui_input(ui, "git-pr-title", app->pr_title, sizeof app->pr_title,
                              .placeholder = "Brief summary of this pull request...",
                              .width = CUI_FILL);
                }
                cui_textarea(ui, "git-pr-body", app->pr_body, sizeof app->pr_body,
                             .label = "Description", .height = 128, .width = CUI_FILL);
            }
        }

        cui_dialog_footer(ui) {
            if (cui_button(ui, "Cancel")) {
                app->git_dialog_open = false;
            }
            bool local_commit_busy = (app->git_op != NULL &&
                                      mcode_git_op_kind_of(app->git_op) == MCODE_GIT_OP_COMMIT);
            bool commit_busy = app->remote_commit_active || local_commit_busy;
            bool git_busy = t && (mcode_ui_is_git_op_running(app, t->workdir) ||
                                  commit_busy || app->remote_pr_busy);
            bool msg_blank = mcode_ui_str_is_blank(app->commit_msg);
            int staged_count = 0;
            if (t && strcmp(app->git_workdir, t->workdir) == 0) {
                for (int gi = 0; gi < app->git_file_count; ++gi) {
                    if (app->git_files[gi].staged) staged_count++;
                }
            }
            mcode_remote_ws_ref dlg_rem;
            memset(&dlg_rem, 0, sizeof dlg_rem);
            const mcode_project *tp = t ? mcode_store_find_project(&app->store, t->project_id) : NULL;
            if (t && (mcode_thread_is_remote(t) || mcode_project_is_remote(tp))) {
                const char *wid = t->remote_worker_id[0] ? t->remote_worker_id
                                : (tp ? tp->remote_worker_id : "");
                snprintf(dlg_rem.worker_id, sizeof dlg_rem.worker_id, "%s", wid);
                if (tp) snprintf(dlg_rem.project_id, sizeof dlg_rem.project_id, "%s", tp->remote_project_id);
                if (!t->is_draft) snprintf(dlg_rem.thread_id, sizeof dlg_rem.thread_id, "%s", t->remote_thread_id);
            }
            bool dlg_is_rem = mcode_remote_ws_is_set(&dlg_rem);
            if (t && !app->git_dialog_is_pr) {
                bool commit_loading = (app->remote_commit_active && app->remote_commit_from_dialog &&
                                       !app->remote_commit_dialog_push) ||
                                      (local_commit_busy && app->git_op_commit_from_dialog &&
                                       app->git_op_commit_followup == MCODE_POST_COMMIT_NONE);
                if (cui_button(ui, commit_loading ? "Committing..." : "Commit",
                               .variant = CUI_BUTTON_SECONDARY,
                               .loading = commit_loading,
                               .disabled = git_busy || msg_blank || t->diff_file_count == 0)) {
                    if (dlg_is_rem) {
                        char req_id[32] = "";
                        if (mcode_ui_remote_ws_is_ready(app, &dlg_rem) &&
                            mcode_remote_git_action(app->remote, &dlg_rem, "commit", NULL,
                                                    app->commit_msg, "", staged_count > 0, false,
                                                    req_id, sizeof req_id)) {
                            app->remote_commit_active = true;
                            app->remote_commit_from_dialog = true;
                            app->remote_commit_dialog_push = false;
                            app->remote_commit_waiting_status = false;
                            app->remote_commit_ws = dlg_rem;
                            snprintf(app->remote_commit_req, sizeof app->remote_commit_req, "%s", req_id);
                            cui_request_redraw(ui);
                        } else {
                            app_chrome_notify(app->chrome, ui, "Could not commit on remote host.", CUI_TONE_DANGER);
                        }
                    } else {
                        (void)mcode_ui_start_local_commit(app, ui, t->workdir, t->project_id,
                                                          app->commit_msg, staged_count > 0,
                                                          true, MCODE_POST_COMMIT_NONE);
                    }
                }
                bool push_loading = (app->remote_commit_active && app->remote_commit_from_dialog &&
                                     app->remote_commit_dialog_push) ||
                                    (local_commit_busy && app->git_op_commit_from_dialog &&
                                     app->git_op_commit_followup != MCODE_POST_COMMIT_NONE);
                bool push_dis = git_busy || (t->diff_file_count > 0 && msg_blank);
                if (cui_button(ui, push_loading ? "Committing..." : "Commit & Push",
                               .variant = push_dis ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                               .icon = push_loading ? NULL : CUI_ICON_UPLOAD,
                               .loading = push_loading,
                               .disabled = push_dis)) {
                    if (dlg_is_rem) {
                        if (t->diff_file_count > 0) {
                            char req_id[32] = "";
                            if (mcode_ui_remote_ws_is_ready(app, &dlg_rem) &&
                                mcode_remote_git_action(app->remote, &dlg_rem, "commit", NULL,
                                                        app->commit_msg, "push", staged_count > 0, false,
                                                        req_id, sizeof req_id)) {
                                app->remote_commit_active = true;
                                app->remote_commit_from_dialog = true;
                                app->remote_commit_dialog_push = true;
                                app->remote_commit_waiting_status = false;
                                app->remote_commit_ws = dlg_rem;
                                snprintf(app->remote_commit_req, sizeof app->remote_commit_req, "%s", req_id);
                                cui_request_redraw(ui);
                            } else {
                                app_chrome_notify(app->chrome, ui, "Could not commit & push on remote host.", CUI_TONE_DANGER);
                            }
                        } else if (mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_PUSH, t->workdir, false)) {
                            app->git_dialog_open = false;
                        }
                    } else {
                        if (t->diff_file_count > 0) {
                            (void)mcode_ui_start_local_commit(app, ui, t->workdir, t->project_id,
                                                              app->commit_msg, staged_count > 0,
                                                              true, MCODE_POST_COMMIT_PUSH);
                        } else if (mcode_ui_start_git_op(app, ui, MCODE_GIT_OP_PUSH, t->workdir, false)) {
                            app->git_dialog_open = false;
                        }
                    }
                }
            } else if (t && app->git_dialog_is_pr) {
                if (cui_button(ui, "Push & Open PR", .variant = CUI_BUTTON_PRIMARY,
                               .icon = app->remote_pr_busy ? NULL : CUI_ICON_EXTERNAL_LINK,
                               .loading = app->remote_pr_busy,
                               .disabled = git_busy)) {
                    if (dlg_is_rem) {
                        const char *cmsg = (t->diff_file_count > 0 && !msg_blank) ? app->commit_msg : "";
                        if (mcode_ui_remote_ws_is_ready(app, &dlg_rem) &&
                            mcode_remote_git_create_pr(app->remote, &dlg_rem,
                                                       app->pr_title, app->pr_body,
                                                       cmsg, staged_count > 0,
                                                       app->remote_pr_req, sizeof app->remote_pr_req)) {
                            app->remote_pr_busy = true;
                        } else {
                            app_chrome_notify(app->chrome, ui, "Could not create PR on remote host.", CUI_TONE_DANGER);
                        }
                    } else {
                        char err[256] = "";
                        bool ok = true;
                        bool committed = false;
                        if (t->diff_file_count > 0 && !msg_blank) {
                            ok = (staged_count > 0)
                                ? mcode_git_commit_staged(t->workdir, app->commit_msg, err, sizeof err)
                                : mcode_git_commit_all(t->workdir, app->commit_msg, err, sizeof err);
                            if (ok) {
                                committed = true;
                                app->commit_msg[0] = '\0';
                                mcode_ui_promote_project(app, t->project_id);
                                mcode_ui_refresh_workspace_git(app);
                            }
                        }
                        char url[1024] = "";
                        bool created_via_api = false;
                        if (ok) {
                            ok = mcode_git_create_pr(t->workdir, app->pr_title, app->pr_body,
                                                     url, sizeof url, &created_via_api, err, sizeof err);
                        }
                        if (ok) {
                            if (!committed) mcode_ui_promote_project(app, t->project_id);
                            mcode_ui_refresh_workspace_git(app);
                            if (url[0]) cui_app_open_url(url);
                            app_chrome_notify(app->chrome, ui,
                                              created_via_api ? "Pull Request created and opened."
                                                              : "Branch pushed — opened PR page in browser.",
                                              CUI_TONE_SUCCESS);
                            app->git_dialog_open = false;
                        } else {
                            mcode_ui_refresh_workspace_git(app);
                            app_chrome_notify(app->chrome, ui, err[0] ? err : "Could not create PR.", CUI_TONE_DANGER);
                        }
                    }
                }
            }
        }
    }

    if (!app->git_dialog_open &&
        app->commit_gen_run && app->commit_gen_target == MCODE_COMMIT_GEN_DIALOG) {
        mcode_ui_cancel_commit_msg_gen(app);
    }
    if (!app->git_dialog_open && app->pr_gen_run) {
        mcode_ui_cancel_pr_desc_gen(app);
    }
}

static void draw_project_actions_dialog(mcode_app *app, cui_ctx *ui) {
    bool was_open = app->actions_dialog_open;
    mcode_project *proj = app->actions_project_id[0]
        ? mcode_store_find_project(&app->store, app->actions_project_id) : NULL;
    if (!proj) {
        mcode_thread *sel = mcode_store_selected_thread(&app->store);
        proj = sel ? mcode_store_find_project(&app->store, sel->project_id) : NULL;
    }
    if (!proj && app->store.selected_project_id[0]) {
        proj = mcode_store_find_project(&app->store, app->store.selected_project_id);
    }
    if (!proj && app->store.project_count > 0) proj = &app->store.projects[0];

    char proj_id[MCODE_ID_MAX] = "";
    char proj_name[MCODE_NAME_MAX] = "";
    if (proj) {
        snprintf(proj_id, sizeof proj_id, "%s", proj->id);
        snprintf(proj_name, sizeof proj_name, "%s", proj->name);
    }

    cui_dialog(ui, "Project Quick Actions", &app->actions_dialog_open,
               .description = proj_name[0] ? proj_name : NULL,
               .width = 540) {
        if (proj) {
            bool is_remote = mcode_project_is_remote(proj);
            const mcode_remote_worker *rw = (is_remote && app->remote)
                ? mcode_remote_find_worker(app->remote, proj->remote_worker_id) : NULL;
            bool rem_offline = is_remote && (!rw || !rw->online);
            bool rem_legacy = is_remote && rw && rw->online && rw->state_synced &&
                              !rw->supports_project_config_rpc;

            cui_scroll(ui, .id = "proj-actions-scroll", .width = CUI_FILL,
                       .height = CUI_PX(430), .gap = 10) {
                char short_p[MCODE_PATH_MAX];
                mcode_git_shorten_home_path(proj->path, short_p, sizeof short_p);
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, CUI_ICON_FOLDER, 14, CUI_COLOR_TEXT_MUTED);
                    cui_text(ui, short_p, .font = CUI_FONT_MONO, .size = 12,
                             .color = CUI_COLOR_TEXT_SECONDARY, .width = CUI_FILL, .nowrap = true);
                    if (proj->is_git_repo) {
                        cui_badge(ui, proj->default_branch[0] ? proj->default_branch : "Git",
                                  .icon = CUI_ICON_GIT_BRANCH, .tone = CUI_TONE_SUCCESS,
                                  .size = CUI_SIZE_SM);
                    } else {
                        if (cui_button(ui, "Init Git", .variant = CUI_BUTTON_OUTLINE,
                                       .size = CUI_SIZE_SM, .icon = CUI_ICON_GIT_BRANCH)) {
                            mcode_ui_init_project_git(app, ui, proj);
                            proj = mcode_store_find_project(&app->store, proj_id);
                        }
                    }
                }

                if (proj) {
                    cui_separator(ui);
                    if (rem_legacy || rem_offline) {
                        const char *wname = proj->remote_worker_name[0] ? proj->remote_worker_name
                                          : (rw && rw->name[0]) ? rw->name : "remote machine";
                        char warn[220];
                        if (rem_offline) {
                            snprintf(warn, sizeof warn,
                                     "%s is offline. Reconnect to edit and save remote project quick actions & overrides.",
                                     wname);
                        } else {
                            snprintf(warn, sizeof warn,
                                     "Update Mcode on %s to edit and save remote project quick actions & overrides.",
                                     wname);
                        }
                        cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                            cui_icon(ui, CUI_ICON_TRIANGLE_ALERT, 14, CUI_COLOR_WARNING);
                            cui_text(ui, warn, .size = 12, .color = CUI_COLOR_TEXT_MUTED,
                                     .width = CUI_FILL);
                        }
                    }

                    cui_push_disabled(ui, rem_legacy || rem_offline);
                    cui_text(ui, "Quick Actions", .font = CUI_FONT_MEDIUM);

                    int remove_idx = -1;
                    for (int i = 0; i < proj->action_count; ++i) {
                        cui_push_id_int(ui, i);
                        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                            cui_badge(ui, proj->actions[i].name, .size = CUI_SIZE_SM);
                            cui_text(ui, proj->actions[i].command, .font = CUI_FONT_MONO, .size = 12,
                                     .width = CUI_FILL, .nowrap = true);
                            if (cui_icon_button(ui, CUI_ICON_TRASH_2, .tooltip = "Remove action")) {
                                remove_idx = i;
                            }
                        }
                        cui_pop_id(ui);
                    }
                    if (remove_idx >= 0) {
                        mcode_quick_action removed = proj->actions[remove_idx];
                        if (remove_idx + 1 < proj->action_count) {
                            memmove(&proj->actions[remove_idx], &proj->actions[remove_idx + 1],
                                    (size_t)(proj->action_count - remove_idx - 1) * sizeof proj->actions[0]);
                        }
                        proj->action_count--;
                        if (is_remote) {
                            if (mcode_ui_flush_remote_project_config(app, ui, proj)) {
                                mcode_ui_promote_project(app, proj_id);
                                proj = mcode_store_find_project(&app->store, proj_id);
                            } else {
                                if (remove_idx < proj->action_count) {
                                    memmove(&proj->actions[remove_idx + 1], &proj->actions[remove_idx],
                                            (size_t)(proj->action_count - remove_idx) * sizeof proj->actions[0]);
                                }
                                proj->actions[remove_idx] = removed;
                                proj->action_count++;
                            }
                        } else {
                            mcode_ui_promote_project(app, proj_id);
                            proj = mcode_store_find_project(&app->store, proj_id);
                            mcode_ui_mark_dirty(app);
                        }
                    }

                    if (proj && proj->action_count < MCODE_MAX_QUICK_ACTIONS) {
                        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_END) {
                            cui_input(ui, "qa-name", app->qa_new_name, sizeof app->qa_new_name,
                                      .label = "Label", .placeholder = "Lint", .width = CUI_PX(120));
                            cui_input(ui, "qa-cmd", app->qa_new_cmd, sizeof app->qa_new_cmd,
                                      .label = "Shell command", .placeholder = "npm run lint", .width = CUI_FILL);
                            if (cui_button(ui, "Add", .variant = CUI_BUTTON_SECONDARY,
                                           .disabled = !app->qa_new_name[0] || !app->qa_new_cmd[0])) {
                                mcode_quick_action *a = &proj->actions[proj->action_count++];
                                snprintf(a->name, sizeof a->name, "%s", app->qa_new_name);
                                snprintf(a->command, sizeof a->command, "%s", app->qa_new_cmd);
                                if (is_remote) {
                                    if (mcode_ui_flush_remote_project_config(app, ui, proj)) {
                                        app->qa_new_name[0] = '\0';
                                        app->qa_new_cmd[0] = '\0';
                                        mcode_ui_promote_project(app, proj_id);
                                        proj = mcode_store_find_project(&app->store, proj_id);
                                    } else {
                                        proj->action_count--;
                                    }
                                } else {
                                    app->qa_new_name[0] = '\0';
                                    app->qa_new_cmd[0] = '\0';
                                    mcode_ui_promote_project(app, proj_id);
                                    proj = mcode_store_find_project(&app->store, proj_id);
                                    mcode_ui_mark_dirty(app);
                                }
                            }
                        }
                    }

                    if (proj) {
                        cui_separator(ui);
                        cui_text(ui, "Project Agent Overrides", .font = CUI_FONT_MEDIUM);
                        bool overrides_changed = false;
                        if (cui_textarea(ui, "proj-inst", proj->custom_instructions,
                                         sizeof proj->custom_instructions,
                                         .label = "Custom Instructions (appended to global)",
                                         .placeholder = "Project-specific coding conventions or context...",
                                         .height = 68, .width = CUI_FILL) & CUI_CHANGED) {
                            overrides_changed = true;
                        }
                        if (cui_textarea(ui, "proj-env", proj->env_vars,
                                         sizeof proj->env_vars,
                                         .label = "Environment Variables (KEY=VALUE per line)",
                                         .placeholder = "API_BASE_URL=...\nNODE_ENV=development",
                                         .height = 60, .width = CUI_FILL) & CUI_CHANGED) {
                            overrides_changed = true;
                        }
                        cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_END) {
                            if (cui_input(ui, "proj-mcp", proj->mcp_config_path,
                                          sizeof proj->mcp_config_path,
                                          .label = "MCP Config File (optional)",
                                          .placeholder = "/path/to/mcp.json",
                                          .width = CUI_FILL) & CUI_CHANGED) {
                                overrides_changed = true;
                            }
                            if (!is_remote && cui_button(ui, "Browse", .variant = CUI_BUTTON_SECONDARY,
                                                         .size = CUI_SIZE_SM)) {
                                char picked[MCODE_PATH_MAX] = "";
                                cui_file_dialog_opts opts = {
                                    .kind = CUI_FILE_OPEN,
                                    .title = "Select MCP Config File",
                                };
                                if (cui_app_file_dialog(NULL, &opts, picked, sizeof picked) && picked[0]) {
                                    snprintf(proj->mcp_config_path, sizeof proj->mcp_config_path, "%s", picked);
                                    overrides_changed = true;
                                }
                            }
                        }
                        if (overrides_changed) {
                            if (is_remote) {
                                proj->remote_config_dirty = true;
                                app->remote_config_dirty = true;
                                app->remote_config_dirty_since = mcode_now_mono();
                                app->store.revision++;
                            } else {
                                mcode_ui_mark_dirty(app);
                            }
                        }
                    }
                    cui_pop_disabled(ui);
                }
            }
        }

        cui_dialog_footer(ui) {
            if (cui_button(ui, "Done", .variant = CUI_BUTTON_PRIMARY)) {
                app->actions_dialog_open = false;
            }
        }
    }

    if (was_open && !app->actions_dialog_open && proj_id[0]) {
        mcode_project *closed_proj = mcode_store_find_project(&app->store, proj_id);
        if (closed_proj && mcode_project_is_remote(closed_proj) && closed_proj->remote_config_dirty) {
            (void)mcode_ui_flush_remote_project_config(app, ui, closed_proj);
        }
    }
}

static void draw_discard_dialog(mcode_app *app, cui_ctx *ui) {
    const char *title = "Discard All Changes?###discard-confirm";
    const char *btn_lbl = "Discard All Changes";
    const char *btn_icon = CUI_ICON_UNDO_2;
    char desc[640] = "";
    const char *warn_desc = "";

    if (app->discard_dialog_kind == MCODE_DISCARD_FILE) {
        if (app->discard_dialog_untracked) {
            title = "Delete Untracked File?###discard-confirm";
            btn_lbl = "Delete File";
            btn_icon = CUI_ICON_TRASH_2;
            warn_desc = "This untracked file will be permanently deleted from disk.";
        } else {
            title = "Discard File Changes?###discard-confirm";
            btn_lbl = "Discard Changes";
            warn_desc = "All uncommitted changes in this file will be permanently lost.";
        }
        snprintf(desc, sizeof desc, "%s", app->discard_dialog_target);
    } else if (app->discard_dialog_kind == MCODE_DISCARD_STASH) {
        title = "Drop Stash?###discard-confirm";
        btn_lbl = "Drop Stash";
        btn_icon = CUI_ICON_TRASH_2;
        snprintf(desc, sizeof desc, "Permanently remove %s from the stash list.",
                 app->discard_dialog_target);
        warn_desc = "The stashed changes cannot be recovered after dropping.";
    } else {
        int tracked = app->discard_dialog_tracked_count;
        int untracked = app->discard_dialog_untracked_count;
        int total = tracked + untracked;
        int staged = app->discard_dialog_staged_count;

        if (tracked > 0 && untracked > 0) {
            snprintf(desc, sizeof desc,
                     "Revert %d modified %s and permanently delete %d untracked %s.",
                     tracked, tracked == 1 ? "file" : "files",
                     untracked, untracked == 1 ? "file" : "files");
        } else if (untracked > 0) {
            snprintf(desc, sizeof desc,
                     "Permanently delete %d untracked %s.",
                     untracked, untracked == 1 ? "file" : "files");
        } else {
            snprintf(desc, sizeof desc,
                     "Revert uncommitted changes in %d %s.",
                     total, total == 1 ? "file" : "files");
        }

        warn_desc = staged > 0
            ? "Staged changes will remain intact in the index."
            : (tracked > 0 && untracked > 0)
                  ? "All unstaged edits and untracked files will be permanently lost."
                  : (untracked > 0)
                        ? "These untracked files will be permanently deleted from disk."
                        : "All unstaged working tree edits will be permanently lost.";
    }

    cui_dialog(ui, title, &app->discard_dialog_open,
               .description = desc[0] ? desc : NULL,
               .width = 430) {
        dlg_handle_escape(ui, &app->discard_dialog_open);
        cui_alert(ui, "This action cannot be undone.",
                  .description = warn_desc,
                  .tone = CUI_TONE_DANGER);

        cui_dialog_footer(ui) {
            if (cui_button(ui, "Cancel")) {
                app->discard_dialog_open = false;
            }
            if (cui_button(ui, btn_lbl,
                           .variant = CUI_BUTTON_DANGER,
                           .icon = btn_icon)) {
                mcode_ui_perform_discard(app, ui);
            }
        }
    }
}

static void draw_unsaved_changes_dialog(mcode_app *app, cui_ctx *ui) {
    bool is_quit = (app->unsaved_action == MCODE_UNSAVED_QUIT);
    char desc[256] = "You have unsaved changes.";
    const char *alert_msg = "Your changes will be lost if you don't save them.";
    int dirty_count = 0;
    int running_count = 0;

    if (app->unsaved_dialog_open) {
        if (is_quit) {
            const char *first_title = NULL;
            for (int i = 0; i < app->tab_count; ++i) {
                if (app->tabs[i].kind == MCODE_TAB_FILE && app->tabs[i].dirty) {
                    if (!first_title) first_title = app->tabs[i].title;
                    ++dirty_count;
                }
            }
            for (int w = 0; w < app->saved_workspace_count; ++w) {
                const mcode_workspace_state *ws = &app->saved_workspaces[w];
                for (int i = 0; i < ws->tab_count; ++i) {
                    if (ws->tabs[i].kind == MCODE_TAB_FILE && ws->tabs[i].dirty) {
                        if (!first_title) first_title = ws->tabs[i].title;
                        ++dirty_count;
                    }
                }
            }
            for (int i = 0; i < app->store.thread_count; ++i) {
                if (app->store.threads[i].active_run) ++running_count;
            }
            if (dirty_count == 0 && running_count == 0) {
                app->unsaved_dialog_open = false;
                app->unsaved_action = MCODE_UNSAVED_NONE;
            } else if (dirty_count > 0 && running_count > 0) {
                snprintf(desc, sizeof desc, "%d unsaved %s and %d running agent %s.",
                         dirty_count, dirty_count == 1 ? "file" : "files",
                         running_count, running_count == 1 ? "turn" : "turns");
                alert_msg = "Quitting now will stop running agents and discard unsaved editor changes.";
            } else if (running_count > 0) {
                snprintf(desc, sizeof desc, "%d agent %s still running.",
                         running_count, running_count == 1 ? "turn is" : "turns are");
                alert_msg = "Quitting now will stop running agents immediately.";
            } else if (dirty_count == 1) {
                snprintf(desc, sizeof desc, "\"%s\" has unsaved changes.", first_title);
            } else {
                snprintf(desc, sizeof desc, "%d open files have unsaved changes.", dirty_count);
            }
        } else if (app->unsaved_action == MCODE_UNSAVED_CLOSE_TAB) {
            const mcode_inspector_tab *found = NULL;
            for (int i = 0; i < app->tab_count; ++i) {
                if (app->tabs[i].id == app->unsaved_tab_id && app->tabs[i].dirty) {
                    found = &app->tabs[i];
                    break;
                }
            }
            if (!found) {
                app->unsaved_dialog_open = false;
                app->unsaved_action = MCODE_UNSAVED_NONE;
            } else {
                dirty_count = 1;
                snprintf(desc, sizeof desc, "\"%s\" has unsaved changes.", found->title);
            }
        } else if (app->unsaved_action == MCODE_UNSAVED_CLOSE_OTHER_TABS) {
            bool keep_found = false;
            const char *first_title = NULL;
            for (int i = 0; i < app->tab_count; ++i) {
                if (app->tabs[i].id == app->unsaved_tab_id) {
                    keep_found = true;
                } else if (app->tabs[i].kind == MCODE_TAB_FILE && app->tabs[i].dirty) {
                    if (!first_title) first_title = app->tabs[i].title;
                    ++dirty_count;
                }
            }
            if (!keep_found || dirty_count == 0) {
                app->unsaved_dialog_open = false;
                app->unsaved_action = MCODE_UNSAVED_NONE;
            } else if (dirty_count == 1) {
                snprintf(desc, sizeof desc, "\"%s\" has unsaved changes.", first_title);
            } else {
                snprintf(desc, sizeof desc, "%d other open files have unsaved changes.", dirty_count);
            }
        } else {
            const char *first_title = NULL;
            for (int i = 0; i < app->tab_count; ++i) {
                if (app->tabs[i].kind == MCODE_TAB_FILE && app->tabs[i].dirty) {
                    if (!first_title) first_title = app->tabs[i].title;
                    ++dirty_count;
                }
            }
            if (dirty_count == 0) {
                app->unsaved_dialog_open = false;
                app->unsaved_action = MCODE_UNSAVED_NONE;
            } else if (dirty_count == 1) {
                snprintf(desc, sizeof desc, "\"%s\" has unsaved changes.", first_title);
            } else {
                snprintf(desc, sizeof desc, "%d open files have unsaved changes.", dirty_count);
            }
        }
    }

    const char *dlg_title = is_quit ? "Quit " APP_NAME "?###unsaved-confirm"
                                    : "Unsaved Changes###unsaved-confirm";
    cui_dialog(ui, dlg_title, &app->unsaved_dialog_open,
               .description = desc, .width = 440) {
        dlg_handle_escape(ui, &app->unsaved_dialog_open);
        cui_alert(ui, alert_msg, .tone = CUI_TONE_WARNING);

        cui_dialog_footer(ui) {
            if (cui_button(ui, "Cancel")) {
                app->unsaved_dialog_open = false;
                app->unsaved_action = MCODE_UNSAVED_NONE;
            }
            const char *danger_lbl = !is_quit ? "Discard"
                                   : (dirty_count > 0 ? "Discard & Quit" : "Stop & Quit");
            if (cui_button(ui, danger_lbl, .variant = CUI_BUTTON_DANGER)) {
                mcode_ui_finish_unsaved_action(app, ui, false);
            }
            if (dirty_count > 0) {
                const char *save_lbl = is_quit
                    ? (dirty_count > 1 ? "Save All & Quit" : "Save & Quit")
                    : (dirty_count > 1 ? "Save All" : "Save");
                if (cui_button(ui, save_lbl, .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_SAVE)) {
                    mcode_ui_finish_unsaved_action(app, ui, true);
                }
            }
        }
    }
    if (!app->unsaved_dialog_open) {
        app->unsaved_action = MCODE_UNSAVED_NONE;
    }
}

static void draw_image_lightbox_dialog(mcode_app *app, cui_ctx *ui) {
    cui_vec2 vp = cui_viewport_size(ui);
    float max_dlg_w = (vp.x > 0.0f) ? (vp.x - 96.0f) : 760.0f;
    if (max_dlg_w > 960.0f) max_dlg_w = 960.0f;
    if (max_dlg_w < 360.0f) max_dlg_w = 360.0f;
    if (vp.x > 0.0f && max_dlg_w > vp.x - 32.0f) max_dlg_w = fmaxf(240.0f, vp.x - 32.0f);
    float max_viewer_w = max_dlg_w - 48.0f; /* cui_dialog horizontal padding (24 * 2) */
    float max_viewer_h = (vp.y > 0.0f) ? (vp.y - 160.0f) : 480.0f;
    if (max_viewer_h > 680.0f) max_viewer_h = 680.0f;
    if (max_viewer_h < 220.0f) max_viewer_h = 220.0f;

    const char *title = app->image_lightbox_title[0] ? app->image_lightbox_title : "Image Preview";
    bool rem_loading = false;
    if (app->image_lightbox_open && !app->image_lightbox_path[0] &&
        app->image_lightbox_remote.worker_id[0] && app->image_lightbox_remote_path[0]) {
        char resolved[MCODE_PATH_MAX] = "";
        if (mcode_ui_resolve_worker_image(app, &app->image_lightbox_remote,
                                          app->image_lightbox_remote_path, NULL,
                                          resolved, sizeof resolved, &rem_loading)) {
            snprintf(app->image_lightbox_path, sizeof app->image_lightbox_path, "%s", resolved);
            memset(&app->image_lightbox_view, 0, sizeof app->image_lightbox_view);
            app->image_lightbox_snap_frames = 2;
        } else if (rem_loading) {
            cui_request_wakeup(ui, 0.05f);
        }
    }
    const mcode_image_cache_entry *img = (app->image_lightbox_open && app->image_lightbox_path[0])
        ? mcode_ui_image_get(app, ui, app->image_lightbox_path)
        : NULL;

    float dlg_w = fminf(max_dlg_w, 460.0f);
    float viewer_h = max_viewer_h;
    float fit_scale = 0.0f;
    if (img && img->tex && img->width > 0 && img->height > 0) {
        float iw = (float)img->width;
        float ih = (float)img->height;
        float scale = fminf(max_viewer_w / iw, max_viewer_h / ih);
        float fit_w = floorf(iw * scale + 0.5f);
        float fit_h = floorf(ih * scale + 0.5f);
        if (fit_w > max_viewer_w) fit_w = max_viewer_w;
        if (fit_h > max_viewer_h) fit_h = max_viewer_h;
        if (fit_w < 272.0f) fit_w = fminf(max_viewer_w, 272.0f);
        if (fit_h < 120.0f) fit_h = 120.0f;
        dlg_w = fit_w + 48.0f;
        if (dlg_w > max_dlg_w) dlg_w = max_dlg_w;
        viewer_h = fit_h;
        fit_scale = fminf((dlg_w - 48.0f) / iw, viewer_h / ih);
    }

    char dlg_title[320];
    if (img) {
        char sz_buf[32];
        mcode_ui_format_file_size(img->file_size, sz_buf, sizeof sz_buf);
        snprintf(dlg_title, sizeof dlg_title, "%s · %d×%d · %s###image-lightbox",
                 title, img->width, img->height, sz_buf);
    } else {
        snprintf(dlg_title, sizeof dlg_title, "%s###image-lightbox", title);
    }

    cui_push_id(ui, "image-lightbox-modal");
    cui_theme *theme = cui_theme_get(ui);
    float saved_h4 = theme->heading[3];
    float saved_sm = theme->control_sm;
    float saved_motion = theme->motion;
    theme->heading[3] = 14.0f;
    theme->control_sm = 24.0f;
    theme->motion = 0.0f;
    bool modal_open = cui_dialog_begin(ui, dlg_title, &app->image_lightbox_open,
                                       &(cui_dialog_opts){ .width = dlg_w });
    theme->heading[3] = saved_h4;
    theme->control_sm = saved_sm;
    theme->motion = saved_motion;
    if (modal_open) {
        if (img && img->tex) {
            cui_push_id(ui, app->image_lightbox_path);
            cui_id vid = cui_make_id(ui, "img-lightbox-viewer");
            bool viewer_unmeasured = (cui_get_rect(ui, vid).w <= 0.0f);
            if (viewer_unmeasured) {
                cui_request_redraw(ui);
            }
            bool snap_open = viewer_unmeasured || app->image_lightbox_snap_frames > 0;
            /* Seed first-frame zoom directly to the fitted scale so CUI's 480px fallback
             * never flashes or springs the image in on first open. */
            cui_image_view init_view = {
                .zoom = fit_scale,
                .cx = (float)img->width * 0.5f,
                .cy = (float)img->height * 0.5f,
            };
            bool use_init_view = viewer_unmeasured && app->image_lightbox_view.zoom <= 0.0f &&
                                 fit_scale > 0.0f;
            if (snap_open) theme->motion = 0.0f;
            cui_image_viewer(ui, "img-lightbox-viewer",
                             img->tex, img->width, img->height,
                             use_init_view ? &init_view : &app->image_lightbox_view,
                             .width = CUI_FILL,
                             .height = CUI_PX(viewer_h),
                             .checkerboard = true,
                             .no_toolbar = viewer_unmeasured);
            if (snap_open) theme->motion = saved_motion;
            if (!viewer_unmeasured && app->image_lightbox_snap_frames > 0) {
                app->image_lightbox_snap_frames--;
            }
            cui_pop_id(ui);
        } else if (rem_loading) {
            cui_column(ui, .width = CUI_FILL, .height = CUI_PX(220),
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER, .gap = 10) {
                cui_spinner(ui, 18.0f);
                cui_muted(ui, "Loading remote image...");
            }
        } else {
            cui_column(ui, .width = CUI_FILL, .height = CUI_PX(220),
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                       .gap = 8) {
                cui_icon(ui, CUI_ICON_IMAGE, 28, CUI_COLOR_TEXT_MUTED);
                cui_muted(ui, "Image could not be loaded.");
            }
        }
        cui_dialog_end(ui);
    }
    cui_pop_id(ui);
}

enum { MCODE_QUICK_PREVIEW_MAX_BYTES = 512 * 1024 };

void mcode_ui_close_quick_preview(mcode_app *app, cui_ctx *ui, bool restore_focus) {
    if (!app) return;
    free(app->quick_preview_text);
    app->quick_preview_text = NULL;
    app->quick_preview_cap = 0;
    app->quick_preview_open = false;
    app->quick_preview_is_binary = false;
    app->quick_preview_truncated = false;
    app->quick_preview_remote_loading = false;
    app->quick_preview_find_focused = false;
    app->quick_preview_remote_req[0] = '\0';
    app->quick_preview_err[0] = '\0';
    cui_id restore = app->quick_preview_restore_focus;
    app->quick_preview_restore_focus = 0;
    if (restore_focus && ui && restore != 0) {
        cui_set_focus(ui, restore);
    }
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_open_quick_preview(mcode_app *app, cui_ctx *ui, const char *workdir,
                                 const char *rel_path, cui_id restore_focus) {
    if (!app || !workdir || !workdir[0] || !rel_path || !rel_path[0]) return;
    free(app->quick_preview_text);
    app->quick_preview_text = NULL;
    app->quick_preview_cap = 0;
    app->quick_preview_is_binary = false;
    app->quick_preview_truncated = false;
    app->quick_preview_remote_loading = false;
    app->quick_preview_find_focused = false;
    app->quick_preview_remote_req[0] = '\0';
    app->quick_preview_img_path[0] = '\0';
    memset(&app->quick_preview_img_view, 0, sizeof app->quick_preview_img_view);
    app->quick_preview_file_size = 0;
    app->quick_preview_err[0] = '\0';
    memset(&app->quick_preview_remote, 0, sizeof app->quick_preview_remote);
    if (mcode_remote_ws_is_set(&app->git_remote) && strcmp(app->git_workdir, workdir) == 0) {
        app->quick_preview_remote = app->git_remote;
    }

    snprintf(app->quick_preview_workdir, sizeof app->quick_preview_workdir, "%s", workdir);
    snprintf(app->quick_preview_rel_path, sizeof app->quick_preview_rel_path, "%s", rel_path);
    app->quick_preview_restore_focus = restore_focus;
    app->quick_preview_opened_frame = ui ? cui_frame_count(ui) : 0;
    app->quick_preview_snap_frames = 2;
    app->quick_preview_gen++;
    app->quick_preview_open = true;

    bool is_rem = mcode_remote_ws_is_set(&app->quick_preview_remote);
    bool is_img = mcode_image_has_supported_ext(rel_path);
    if (is_rem) {
        if (is_img) {
            app->quick_preview_is_binary = true;
        } else if (!mcode_ui_remote_ws_is_ready(app, &app->quick_preview_remote)) {
            snprintf(app->quick_preview_err, sizeof app->quick_preview_err,
                     "Remote machine is not connected.");
        } else if (mcode_remote_fs_read(app->remote, &app->quick_preview_remote, rel_path,
                                        MCODE_QUICK_PREVIEW_MAX_BYTES,
                                        app->quick_preview_remote_req,
                                        sizeof app->quick_preview_remote_req)) {
            app->quick_preview_remote_loading = true;
        } else {
            snprintf(app->quick_preview_err, sizeof app->quick_preview_err,
                     "Could not request remote file.");
        }
    } else if (is_img) {
        if (!mcode_file_stat(workdir, rel_path, &app->quick_preview_file_size, NULL, NULL)) {
            snprintf(app->quick_preview_err, sizeof app->quick_preview_err,
                     "Could not load file preview.");
        } else {
            app->quick_preview_is_binary = true;
            int n = snprintf(app->quick_preview_img_path, sizeof app->quick_preview_img_path,
                             "%s/%s", workdir, rel_path);
            if (n <= 0 || (size_t)n >= sizeof app->quick_preview_img_path) {
                app->quick_preview_img_path[0] = '\0';
                snprintf(app->quick_preview_err, sizeof app->quick_preview_err, "Path is too long.");
            }
        }
    } else {
        if (!mcode_file_read_preview_ex(workdir, rel_path, MCODE_QUICK_PREVIEW_MAX_BYTES,
                                        &app->quick_preview_text, &app->quick_preview_cap,
                                        &app->quick_preview_is_binary, &app->quick_preview_truncated,
                                        &app->quick_preview_file_size)) {
            snprintf(app->quick_preview_err, sizeof app->quick_preview_err,
                     "Could not load file preview.");
        } else if (app->quick_preview_is_binary) {
            free(app->quick_preview_text);
            app->quick_preview_text = NULL;
            app->quick_preview_cap = 0;
        }
    }
    if (ui) cui_request_redraw(ui);
}

static void draw_quick_preview_dialog(mcode_app *app, cui_ctx *ui) {
    /* Space or Escape dismisses immediately unless the code viewer's find/goto input has focus. */
    bool other_modal = app->chrome && (app->chrome->settings_open || app->chrome->palette_open);
    if (app->quick_preview_open && !other_modal && !app->quick_preview_find_focused &&
        app->quick_preview_opened_frame != cui_frame_count(ui)) {
        if (cui_shortcut(ui, 0, CUI_KEY_SPACE)) {
            cui_key_consume(ui, CUI_KEY_SPACE);
            cui_input_text_consume(ui);
            mcode_ui_close_quick_preview(app, ui, true);
        } else if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
            cui_key_consume(ui, CUI_KEY_ESCAPE);
            mcode_ui_close_quick_preview(app, ui, true);
        }
    }

    bool was_open = app->quick_preview_open;
    cui_vec2 vp = cui_viewport_size(ui);
    float max_dlg_w = (vp.x > 0.0f) ? (vp.x - 96.0f) : 820.0f;
    if (max_dlg_w > 920.0f) max_dlg_w = 920.0f;
    if (max_dlg_w < 360.0f) max_dlg_w = 360.0f;
    if (vp.x > 0.0f && max_dlg_w > vp.x - 32.0f) max_dlg_w = fmaxf(240.0f, vp.x - 32.0f);
    float max_body_w = max_dlg_w - 48.0f;
    float max_body_h = (vp.y > 0.0f) ? (vp.y - 240.0f) : 460.0f;
    if (max_body_h > 520.0f) max_body_h = 520.0f;
    if (max_body_h < 200.0f) max_body_h = 200.0f;

    bool is_rem = mcode_remote_ws_is_set(&app->quick_preview_remote);
    bool is_img = mcode_image_has_supported_ext(app->quick_preview_rel_path);
    bool rem_img_loading = false;
    if (app->quick_preview_open && is_img && !app->quick_preview_err[0] &&
        !app->quick_preview_img_path[0] && is_rem && app->quick_preview_rel_path[0]) {
        char resolved[MCODE_PATH_MAX] = "";
        if (mcode_ui_resolve_worker_image(app, &app->quick_preview_remote,
                                          app->quick_preview_rel_path, NULL,
                                          resolved, sizeof resolved, &rem_img_loading)) {
            snprintf(app->quick_preview_img_path, sizeof app->quick_preview_img_path, "%s", resolved);
            memset(&app->quick_preview_img_view, 0, sizeof app->quick_preview_img_view);
            app->quick_preview_snap_frames = 2;
        } else if (rem_img_loading) {
            cui_request_wakeup(ui, 0.05f);
        }
    }
    const mcode_image_cache_entry *img =
        (app->quick_preview_open && is_img && app->quick_preview_img_path[0])
            ? mcode_ui_image_get(app, ui, app->quick_preview_img_path)
            : NULL;

    float dlg_w = fminf(max_dlg_w, 840.0f);
    float body_h = max_body_h;
    float fit_scale = 0.0f;
    if (is_img && img && img->tex && img->width > 0 && img->height > 0) {
        float iw = (float)img->width;
        float ih = (float)img->height;
        float scale = fminf(max_body_w / iw, max_body_h / ih);
        float fit_w = floorf(iw * scale + 0.5f);
        float fit_h = floorf(ih * scale + 0.5f);
        if (fit_w > max_body_w) fit_w = max_body_w;
        if (fit_h > max_body_h) fit_h = max_body_h;
        if (fit_w < 380.0f) fit_w = fminf(max_body_w, 380.0f);
        if (fit_h < 180.0f) fit_h = 180.0f;
        dlg_w = fit_w + 48.0f;
        if (dlg_w > max_dlg_w) dlg_w = max_dlg_w;
        body_h = fit_h;
        fit_scale = fminf((dlg_w - 48.0f) / iw, body_h / ih);
    } else if (app->quick_preview_is_binary || app->quick_preview_err[0] ||
               app->quick_preview_remote_loading || rem_img_loading) {
        dlg_w = fminf(max_dlg_w, 520.0f);
        body_h = fminf(max_body_h, 240.0f);
    }

    const char *base = strrchr(app->quick_preview_rel_path, '/');
    base = (base && base[1]) ? base + 1 : app->quick_preview_rel_path;
    if (!base[0]) base = "Quick Preview";
    char base_short[80];
    if (strlen(base) > 72) snprintf(base_short, sizeof base_short, "%.69s...", base);
    else snprintf(base_short, sizeof base_short, "%s", base);

    char dlg_title[200];
    char sz_buf[32];
    if (img && img->tex) {
        int64_t sz = app->quick_preview_file_size > 0 ? app->quick_preview_file_size : img->file_size;
        mcode_ui_format_file_size(sz, sz_buf, sizeof sz_buf);
        snprintf(dlg_title, sizeof dlg_title, "%s \xc2\xb7 %d\xc3\x97%d \xc2\xb7 %s###quick-preview",
                 base_short, img->width, img->height, sz_buf);
    } else if (!app->quick_preview_remote_loading && !rem_img_loading && !app->quick_preview_err[0]) {
        mcode_ui_format_file_size(app->quick_preview_file_size, sz_buf, sizeof sz_buf);
        snprintf(dlg_title, sizeof dlg_title, "%s \xc2\xb7 %s###quick-preview", base_short, sz_buf);
    } else {
        snprintf(dlg_title, sizeof dlg_title, "%s###quick-preview", base_short);
    }

    bool open_in_tab = false;
    cui_push_id(ui, "quick-preview-modal");
    cui_theme *theme = cui_theme_get(ui);
    float saved_h4 = theme->heading[3];
    float saved_sm = theme->control_sm;
    float saved_motion = theme->motion;
    theme->heading[3] = 14.0f;
    theme->control_sm = 24.0f;
    theme->motion = 0.0f;
    bool modal_open = cui_dialog_begin(ui, dlg_title, &app->quick_preview_open,
                                       &(cui_dialog_opts){ .width = dlg_w });
    theme->heading[3] = saved_h4;
    theme->control_sm = saved_sm;
    theme->motion = saved_motion;
    if (modal_open) {
        app->quick_preview_find_focused = false;
        cui_push_id_int(ui, app->quick_preview_gen ? app->quick_preview_gen : 1);
        if (app->quick_preview_remote_loading || rem_img_loading) {
            cui_column(ui, .width = CUI_FILL, .height = CUI_PX(body_h),
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER, .gap = 10) {
                cui_spinner(ui, 18.0f);
                cui_muted(ui, rem_img_loading ? "Loading remote image..." : "Loading remote file...");
            }
        } else if (app->quick_preview_err[0]) {
            cui_column(ui, .width = CUI_FILL, .height = CUI_PX(body_h),
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER, .gap = 8) {
                cui_icon(ui, CUI_ICON_TRIANGLE_ALERT, 24, CUI_COLOR_WARNING);
                cui_muted(ui, app->quick_preview_err);
            }
        } else if (is_img && img && img->tex) {
            cui_id vid = cui_make_id(ui, "qp-img-viewer");
            bool viewer_unmeasured = (cui_get_rect(ui, vid).w <= 0.0f);
            if (viewer_unmeasured) cui_request_redraw(ui);
            bool snap_open = viewer_unmeasured || app->quick_preview_snap_frames > 0;
            cui_image_view init_view = {
                .zoom = fit_scale,
                .cx = (float)img->width * 0.5f,
                .cy = (float)img->height * 0.5f,
            };
            bool use_init_view = viewer_unmeasured && app->quick_preview_img_view.zoom <= 0.0f &&
                                 fit_scale > 0.0f;
            if (snap_open) theme->motion = 0.0f;
            cui_image_viewer(ui, "qp-img-viewer",
                             img->tex, img->width, img->height,
                             use_init_view ? &init_view : &app->quick_preview_img_view,
                             .width = CUI_FILL, .height = CUI_PX(body_h),
                             .checkerboard = true, .no_toolbar = viewer_unmeasured);
            if (snap_open) theme->motion = saved_motion;
            if (!viewer_unmeasured && app->quick_preview_snap_frames > 0) {
                app->quick_preview_snap_frames--;
            }
        } else if (app->quick_preview_is_binary) {
            char desc[160];
            mcode_ui_format_file_size(app->quick_preview_file_size, sz_buf, sizeof sz_buf);
            snprintf(desc, sizeof desc,
                     is_img ? "Image could not be decoded (%s)."
                            : "Binary file (%s) \xe2\x80\x94 preview not available.",
                     sz_buf);
            cui_column(ui, .width = CUI_FILL, .height = CUI_PX(body_h),
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER, .gap = 10) {
                cui_icon(ui, is_img ? CUI_ICON_IMAGE : CUI_ICON_FILE, 28, CUI_COLOR_TEXT_MUTED);
                cui_muted(ui, desc);
                if (!is_rem && app->quick_preview_workdir[0] &&
                    cui_button(ui, "Open Externally", .variant = CUI_BUTTON_SECONDARY,
                               .size = CUI_SIZE_SM, .icon = CUI_ICON_EXTERNAL_LINK)) {
                    char full[MCODE_PATH_MAX + 512];
                    int n = snprintf(full, sizeof full, "%s/%s",
                                     app->quick_preview_workdir, app->quick_preview_rel_path);
                    if (n > 0 && (size_t)n < sizeof full) cui_app_open_url(full);
                }
            }
        } else {
            static char s_empty[2] = "";
            char *buf = app->quick_preview_text ? app->quick_preview_text : s_empty;
            size_t cap = app->quick_preview_text ? app->quick_preview_cap : sizeof s_empty;
            (void)cui_code_editor(ui, "qp-editor", buf, cap,
                                  .lang = mcode_lang_from_path(app->quick_preview_rel_path),
                                  .read_only = true,
                                  .height = body_h,
                                  .size = 12.5f,
                                  .placeholder = "Empty file");
            cui_push_id(ui, "qp-editor");
            app->quick_preview_find_focused =
                cui_is_focused(ui, cui_make_id(ui, "find")) ||
                cui_is_focused(ui, cui_make_id(ui, "goto")) ||
                cui_is_focused(ui, cui_make_id(ui, "replacement"));
            cui_pop_id(ui);
        }
        cui_pop_id(ui);

        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_text(ui, app->quick_preview_rel_path, .font = CUI_FONT_MONO, .size = 11.5f,
                     .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL, .nowrap = true);
            cui_tooltip(ui, app->quick_preview_rel_path);
            if (app->quick_preview_truncated) {
                cui_badge(ui, "First 512 KB", .tone = CUI_TONE_NEUTRAL, .size = CUI_SIZE_SM);
            }
            if (!app->quick_preview_err[0] && (!app->quick_preview_is_binary || (is_img && img && img->tex))) {
                if (cui_button(ui, is_img ? "Open in Tab" : "Open / Edit",
                               .variant = CUI_BUTTON_PRIMARY, .size = CUI_SIZE_SM,
                               .icon = is_img ? CUI_ICON_IMAGE : CUI_ICON_FILE_TEXT)) {
                    open_in_tab = true;
                }
            }
            if (cui_button(ui, "Close", .variant = CUI_BUTTON_SECONDARY, .size = CUI_SIZE_SM)) {
                app->quick_preview_open = false;
            }
        }
        cui_dialog_end(ui);
    }
    cui_pop_id(ui);

    if (open_in_tab) {
        char wd[MCODE_PATH_MAX], rp[512];
        mcode_remote_ws_ref rem = app->quick_preview_remote;
        snprintf(wd, sizeof wd, "%s", app->quick_preview_workdir);
        snprintf(rp, sizeof rp, "%s", app->quick_preview_rel_path);
        mcode_ui_close_quick_preview(app, ui, false);
        mcode_ui_open_file_at_line_ex(app, ui, wd, &rem, rp, 0);
    } else if (was_open && !app->quick_preview_open) {
        mcode_ui_close_quick_preview(app, ui, true);
    }
}

static void git_tools_finish(mcode_app *app, cui_ctx *ui, bool ok,
                             const char *err, const char *fallback,
                             const char *ok_msg, cui_tone ok_tone,
                             bool refresh_tools, bool refresh_ws) {
    if (ok) {
        app->git_tools_err[0] = '\0';
        if (refresh_tools) mcode_ui_refresh_git_tools(app);
        if (refresh_ws) mcode_ui_refresh_workspace_git(app);
        if (ok_msg) app_chrome_notify(app->chrome, ui, ok_msg, ok_tone);
    } else {
        snprintf(app->git_tools_err, sizeof app->git_tools_err, "%s",
                 (err && err[0]) ? err : fallback);
    }
}

static void draw_git_tools_dialog(mcode_app *app, cui_ctx *ui) {
    char short_wd[MCODE_PATH_MAX] = "";
    if (app->git_tools_workdir[0]) {
        mcode_git_shorten_home_path(app->git_tools_workdir, short_wd, sizeof short_wd);
    }

    cui_dialog(ui, "Git Repository Tools", &app->git_tools_open,
               .description = short_wd[0] ? short_wd : NULL, .width = 620) {
        if (!app->discard_dialog_open) dlg_handle_escape(ui, &app->git_tools_open);
        static const char *const tabs[] = { "Branches", "Stashes", "History", "Worktrees" };
        cui_segmented(ui, "git-tools-tabs", tabs, 4, &app->git_tools_tab, .full_width = true);
        if (app->git_tools_err[0]) cui_alert(ui, app->git_tools_err, .tone = CUI_TONE_DANGER);

        const char *wd = app->git_tools_workdir;
        bool gt_rem = mcode_remote_ws_is_set(&app->git_tools_remote);
        char err[256] = "";

        if (app->git_tools_tab == 0) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_END) {
                int fl = cui_input(ui, "gt-new-br", app->new_branch_name, sizeof app->new_branch_name,
                                   .label = "Create & checkout new branch",
                                   .placeholder = "feat/my-branch", .width = CUI_FILL);
                bool br_dis = !app->new_branch_name[0];
                bool do_create = ((fl & CUI_SUBMITTED) && !br_dis) ||
                    cui_button(ui, "Create",
                               .variant = br_dis ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                               .icon = CUI_ICON_PLUS, .disabled = br_dis);
                if (do_create) {
                    if (gt_rem) {
                        (void)mcode_remote_git_action(app->remote, &app->git_tools_remote,
                                                      "branch_create", NULL, app->new_branch_name, NULL,
                                                      false, false, NULL, 0);
                    } else {
                        bool ok = mcode_git_create_branch(wd, app->new_branch_name, NULL, err, sizeof err);
                        if (ok) app->new_branch_name[0] = '\0';
                        git_tools_finish(app, ui, ok, err, "Could not create branch.",
                                         "Created and switched branch.", CUI_TONE_SUCCESS, true, true);
                    }
                }
            }

            char checkout_name[MCODE_BRANCH_MAX] = "", delete_name[MCODE_BRANCH_MAX] = "";
            cui_scroll(ui, .id = "gt-branches-scroll", .width = CUI_FILL, .height = CUI_PX(280), .gap = 4) {
                if (app->git_branch_count == 0) {
                    if (app->git_tools_loading) {
                        cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
                            cui_spinner(ui, 13.0f);
                            cui_muted(ui, "Loading remote branches...");
                        }
                    } else {
                        cui_muted(ui, "No local branches found (repository may have no commits yet).");
                    }
                }
                for (int i = 0; i < app->git_branch_count; ++i) {
                    const mcode_git_branch *b = &app->git_branches[i];
                    cui_push_id_int(ui, i);
                    cui_row(ui, .width = CUI_FILL, .pad_x = 8, .pad_y = 6, .gap = 8,
                            .radius = 6.0f, .bg = CUI_COLOR_SURFACE, .align = CUI_ALIGN_CENTER) {
                        cui_icon(ui, CUI_ICON_GIT_BRANCH, 13,
                                 b->is_current ? CUI_COLOR_ACCENT : CUI_COLOR_TEXT_MUTED);
                        cui_column(ui, .width = CUI_FILL, .gap = 1) {
                            cui_text(ui, b->name, .font = b->is_current ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                                     .size = 13.0f, .nowrap = true);
                            if (b->upstream[0]) {
                                cui_text(ui, b->upstream, .font = CUI_FONT_MONO, .size = 11.0f,
                                         .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                            }
                        }
                        if (b->is_current) {
                            cui_badge(ui, "Current", .tone = CUI_TONE_SUCCESS, .size = CUI_SIZE_SM);
                        } else {
                            if (cui_button(ui, "Checkout", .variant = CUI_BUTTON_SECONDARY, .size = CUI_SIZE_SM)) {
                                snprintf(checkout_name, sizeof checkout_name, "%s", b->name);
                            }
                            if (cui_icon_button(ui, CUI_ICON_TRASH_2, .size = CUI_SIZE_SM, .tooltip = "Delete Branch")) {
                                snprintf(delete_name, sizeof delete_name, "%s", b->name);
                            }
                        }
                    }
                    cui_pop_id(ui);
                }
            }
            if (checkout_name[0]) {
                if (gt_rem) {
                    (void)mcode_remote_git_action(app->remote, &app->git_tools_remote,
                                                  "branch_checkout", NULL, checkout_name, NULL,
                                                  false, false, NULL, 0);
                } else {
                    bool ok = mcode_git_checkout_branch(wd, checkout_name, err, sizeof err);
                    git_tools_finish(app, ui, ok, err, "Checkout failed.", "Switched branch.", CUI_TONE_SUCCESS, true, true);
                }
            } else if (delete_name[0]) {
                if (gt_rem) {
                    (void)mcode_remote_git_action(app->remote, &app->git_tools_remote,
                                                  "branch_delete", NULL, delete_name, NULL,
                                                  false, false, NULL, 0);
                } else {
                    bool ok = mcode_git_delete_branch(wd, delete_name, false, err, sizeof err);
                    git_tools_finish(app, ui, ok, err, "Could not delete branch.", "Branch deleted.", CUI_TONE_INFO, true, false);
                }
            }
        } else if (app->git_tools_tab == 1) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_END) {
                int sfl = cui_input(ui, "gt-stash-msg", app->new_stash_msg, sizeof app->new_stash_msg,
                                    .label = "Stash current changes",
                                    .placeholder = "Optional stash message...", .width = CUI_FILL);
                bool do_stash = ((sfl & CUI_SUBMITTED) != 0) ||
                    cui_button(ui, "Stash Push", .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_ARCHIVE);
                if (do_stash) {
                    if (gt_rem) {
                        (void)mcode_remote_git_action(app->remote, &app->git_tools_remote,
                                                      "stash_push", NULL, app->new_stash_msg, NULL,
                                                      app->new_stash_untracked, false, NULL, 0);
                    } else {
                        bool ok = mcode_git_stash_push(wd, app->new_stash_msg, app->new_stash_untracked, err, sizeof err);
                        if (ok) app->new_stash_msg[0] = '\0';
                        git_tools_finish(app, ui, ok, err, "Nothing to stash.",
                                         "Saved changes to stash.", CUI_TONE_SUCCESS, true, true);
                    }
                }
            }
            cui_checkbox(ui, "Include untracked files (-u)", &app->new_stash_untracked);

            int stash_op = 0; /* 1=pop, 2=apply, 3=drop */
            char stash_ref[32] = "";
            cui_scroll(ui, .id = "gt-stashes-scroll", .width = CUI_FILL, .height = CUI_PX(250), .gap = 4) {
                if (app->git_stash_count == 0) cui_muted(ui, "No stashes in this repository.");
                for (int i = 0; i < app->git_stash_count; ++i) {
                    const mcode_git_stash_entry *st = &app->git_stashes[i];
                    cui_push_id_int(ui, i);
                    cui_row(ui, .width = CUI_FILL, .pad_x = 8, .pad_y = 6, .gap = 8,
                            .radius = 6.0f, .bg = CUI_COLOR_SURFACE, .align = CUI_ALIGN_CENTER) {
                        cui_column(ui, .width = CUI_FILL, .gap = 2) {
                            cui_row(ui, .gap = 6, .align = CUI_ALIGN_CENTER) {
                                cui_badge(ui, st->ref, .size = CUI_SIZE_SM);
                                cui_text(ui, st->date, .size = 11.0f, .color = CUI_COLOR_TEXT_MUTED);
                            }
                            cui_text(ui, st->message, .size = 12.5f, .nowrap = true);
                        }
                        int op = 0;
                        if (cui_button(ui, "Pop", .variant = CUI_BUTTON_SECONDARY, .size = CUI_SIZE_SM)) op = 1;
                        if (cui_button(ui, "Apply", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM)) op = 2;
                        if (cui_icon_button(ui, CUI_ICON_TRASH_2, .size = CUI_SIZE_SM, .tooltip = "Drop Stash")) op = 3;
                        if (op) { stash_op = op; snprintf(stash_ref, sizeof stash_ref, "%s", st->ref); }
                    }
                    cui_pop_id(ui);
                }
            }
            if (stash_op == 1 && stash_ref[0]) {
                if (gt_rem) {
                    (void)mcode_remote_git_action(app->remote, &app->git_tools_remote,
                                                  "stash_pop", NULL, stash_ref, NULL,
                                                  false, false, NULL, 0);
                } else {
                    bool ok = mcode_git_stash_pop(wd, stash_ref, err, sizeof err);
                    git_tools_finish(app, ui, ok, err, "Could not pop stash.", "Popped stash.", CUI_TONE_SUCCESS, true, true);
                }
            } else if (stash_op == 2 && stash_ref[0]) {
                if (gt_rem) {
                    (void)mcode_remote_git_action(app->remote, &app->git_tools_remote,
                                                  "stash_apply", NULL, stash_ref, NULL,
                                                  false, false, NULL, 0);
                } else {
                    bool ok = mcode_git_stash_apply(wd, stash_ref, err, sizeof err);
                    git_tools_finish(app, ui, ok, err, "Could not apply stash.", "Applied stash.", CUI_TONE_SUCCESS, false, true);
                }
            } else if (stash_op == 3 && stash_ref[0]) {
                mcode_ui_open_drop_stash_dialog(app, wd, stash_ref);
            }
        } else if (app->git_tools_tab == 2) {
            char open_hash[64] = "", open_subj[256] = "";
            cui_scroll(ui, .id = "gt-commits-scroll", .width = CUI_FILL, .height = CUI_PX(320), .gap = 4) {
                if (app->git_commit_count == 0) cui_muted(ui, "No commits yet.");
                for (int i = 0; i < app->git_commit_count; ++i) {
                    const mcode_git_commit *c = &app->git_commits[i];
                    cui_push_id_int(ui, i);
                    bool clk = cui_card_begin(ui, &(cui_card_opts){
                        .id = "gt-commit-row", .dir = CUI_ROW, .width = CUI_FILL,
                        .pad_x = 10, .pad_y = 6, .gap = 8, .align = CUI_ALIGN_CENTER,
                        .hoverable = true, .radius = 6.0f, .bg = CUI_COLOR_SURFACE,
                    });
                    cui_badge(ui, c->short_hash, .size = CUI_SIZE_SM);
                    cui_column(ui, .width = CUI_FILL, .gap = 1) {
                        cui_text(ui, c->subject, .font = CUI_FONT_MEDIUM, .size = 12.5f, .nowrap = true);
                        char meta[192];
                        snprintf(meta, sizeof meta, "%s · %s", c->author, c->date);
                        cui_text(ui, meta, .size = 11.0f, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                    }
                    cui_icon(ui, CUI_ICON_CHEVRON_RIGHT, 13, CUI_COLOR_TEXT_MUTED);
                    cui_card_end(ui);
                    if (clk) {
                        snprintf(open_hash, sizeof open_hash, "%s", c->hash);
                        snprintf(open_subj, sizeof open_subj, "%s", c->subject);
                    }
                    cui_pop_id(ui);
                }
            }
            if (open_hash[0]) {
                mcode_ui_open_commit_tab(app, ui, wd, open_hash, open_subj);
                app->git_tools_open = false;
            }
        } else {
            cui_muted(ui, "Use New Thread (Custom Options) with \"Isolate in Git worktree\" to spin up parallel workspaces.");
            char remove_wt_path[MCODE_PATH_MAX] = "";
            cui_scroll(ui, .id = "gt-wt-scroll", .width = CUI_FILL, .height = CUI_PX(280), .gap = 4) {
                if (app->git_worktree_count == 0) cui_muted(ui, "No worktrees found.");
                for (int i = 0; i < app->git_worktree_count; ++i) {
                    const mcode_git_worktree *wt = &app->git_worktrees[i];
                    cui_push_id_int(ui, i);
                    cui_row(ui, .width = CUI_FILL, .pad_x = 8, .pad_y = 6, .gap = 8,
                            .radius = 6.0f, .bg = CUI_COLOR_SURFACE, .align = CUI_ALIGN_CENTER) {
                        cui_column(ui, .width = CUI_FILL, .gap = 2) {
                            cui_row(ui, .gap = 6, .align = CUI_ALIGN_CENTER) {
                                cui_text(ui, wt->branch[0] ? wt->branch : "(detached)",
                                         .font = CUI_FONT_MEDIUM, .size = 12.5f);
                                if (wt->is_main) {
                                    cui_badge(ui, "Main",
                                              .tone = app_theme_has_accent(ui) ? CUI_TONE_ACCENT : CUI_TONE_INFO,
                                              .size = CUI_SIZE_SM);
                                }
                            }
                            char sp[MCODE_PATH_MAX];
                            mcode_git_shorten_home_path(wt->path, sp, sizeof sp);
                            cui_text(ui, sp, .font = CUI_FONT_MONO, .size = 11.0f,
                                     .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                        }
                        if (!wt->is_main &&
                            cui_icon_button(ui, CUI_ICON_TRASH_2, .size = CUI_SIZE_SM, .tooltip = "Remove Worktree")) {
                            snprintf(remove_wt_path, sizeof remove_wt_path, "%s", wt->path);
                        }
                    }
                    cui_pop_id(ui);
                }
            }
            if (remove_wt_path[0]) {
                if (gt_rem) {
                    (void)mcode_remote_git_action(app->remote, &app->git_tools_remote,
                                                  "worktree_remove", NULL, remove_wt_path, NULL,
                                                  false, false, NULL, 0);
                } else {
                    bool ok = mcode_git_worktree_remove(wd, remove_wt_path, false, err, sizeof err);
                    git_tools_finish(app, ui, ok, err, "Could not remove worktree.",
                                     "Worktree removed.", CUI_TONE_INFO, true, false);
                }
            }
        }

        cui_dialog_footer(ui) {
            if (cui_button(ui, "Refresh", .variant = CUI_BUTTON_GHOST, .icon = CUI_ICON_REFRESH_CW)) {
                mcode_ui_refresh_git_tools(app);
            }
            if (cui_button(ui, "Close", .variant = CUI_BUTTON_PRIMARY)) app->git_tools_open = false;
        }
    }
}

static void draw_fs_modal_dialog(mcode_app *app, cui_ctx *ui) {
    const char *title = (app->fs_modal_kind == MCODE_FS_MODAL_NEW_FOLDER) ? "New Folder"
                      : (app->fs_modal_kind == MCODE_FS_MODAL_RENAME)     ? "Rename"
                                                                          : "New File";
    const char *btn_lbl = (app->fs_modal_kind == MCODE_FS_MODAL_RENAME) ? "Rename" : "Create";

    cui_dialog(ui, title, &app->fs_modal_open, .width = 430) {
        dlg_handle_escape(ui, &app->fs_modal_open);
        if (app->fs_modal_err[0]) cui_alert(ui, app->fs_modal_err, .tone = CUI_TONE_DANGER);

        bool submit = false;
        const char *lbl = (app->fs_modal_kind == MCODE_FS_MODAL_NEW_FOLDER) ? "Relative folder path"
                        : (app->fs_modal_kind == MCODE_FS_MODAL_RENAME)     ? "New relative path"
                                                                            : "Relative file path";
        int fl = cui_input(ui, "fs-modal-inp", app->fs_modal_input, sizeof app->fs_modal_input,
                           .label = lbl, .placeholder = "src/example.c", .width = CUI_FILL);
        dlg_focus_last(ui, &app->fs_modal_want_focus);
        if ((fl & CUI_SUBMITTED) && app->fs_modal_input[0]) submit = true;

        cui_dialog_footer(ui) {
            if (cui_button(ui, "Cancel")) app->fs_modal_open = false;
            bool dis = !app->fs_modal_input[0] || app->fs_modal_busy;
            cui_button_variant var = dis ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY;
            if (cui_button(ui, btn_lbl, .variant = var, .disabled = dis, .loading = app->fs_modal_busy)) {
                submit = true;
            }
        }

        if (submit && !app->fs_modal_busy) {
            if (mcode_remote_ws_is_set(&app->fs_modal_remote)) {
                app->fs_modal_err[0] = '\0';
                bool sent = false;
                if (app->fs_modal_kind == MCODE_FS_MODAL_NEW_FILE) {
                    sent = mcode_remote_fs_create(app->remote, &app->fs_modal_remote,
                                                  app->fs_modal_input, false,
                                                  app->fs_modal_req, sizeof app->fs_modal_req);
                } else if (app->fs_modal_kind == MCODE_FS_MODAL_NEW_FOLDER) {
                    sent = mcode_remote_fs_create(app->remote, &app->fs_modal_remote,
                                                  app->fs_modal_input, true,
                                                  app->fs_modal_req, sizeof app->fs_modal_req);
                } else if (app->fs_modal_kind == MCODE_FS_MODAL_RENAME) {
                    sent = mcode_remote_fs_rename(app->remote, &app->fs_modal_remote,
                                                  app->fs_modal_target, app->fs_modal_input,
                                                  app->fs_modal_req, sizeof app->fs_modal_req);
                }
                if (sent) app->fs_modal_busy = true;
                else snprintf(app->fs_modal_err, sizeof app->fs_modal_err, "Remote machine is not connected.");
            } else {
                char err[256] = "";
                bool ok = false;
                if (app->fs_modal_kind == MCODE_FS_MODAL_NEW_FILE) {
                    ok = mcode_file_create(app->fs_modal_workdir, app->fs_modal_input, err, sizeof err);
                    if (ok) {
                        mcode_ui_refresh_workspace_git(app);
                        mcode_ui_open_file_preview(app, ui, app->fs_modal_workdir, app->fs_modal_input);
                    }
                } else if (app->fs_modal_kind == MCODE_FS_MODAL_NEW_FOLDER) {
                    ok = mcode_dir_create(app->fs_modal_workdir, app->fs_modal_input, err, sizeof err);
                    if (ok) mcode_ui_refresh_workspace_git(app);
                } else if (app->fs_modal_kind == MCODE_FS_MODAL_RENAME) {
                    ok = mcode_ui_rename_path(app, app->fs_modal_workdir, app->fs_modal_target,
                                              app->fs_modal_input, err, sizeof err);
                    if (ok) mcode_ui_refresh_workspace_git(app);
                }
                if (ok) app->fs_modal_open = false;
                else snprintf(app->fs_modal_err, sizeof app->fs_modal_err, "%s", err[0] ? err : "Operation failed.");
            }
        }
    }
}

typedef struct { int idx; int score; } qo_match;

static int cmp_qo_match(const void *a, const void *b) {
    const qo_match *ma = (const qo_match *)a, *mb = (const qo_match *)b;
    return (mb->score != ma->score) ? (mb->score - ma->score) : (ma->idx - mb->idx);
}

void mcode_ui_draw_quick_open(mcode_app *app, cui_ctx *ui) {
    const float qo_dlg_width = 620.0f;
    const float qo_pad = 8.0f;
    const float qo_gap = 6.0f;
    cui_vec2 vp = cui_viewport_size(ui);
    float top_y = fmaxf(18.0f, vp.y * 0.12f) - 6.0f;
    float panel_w = (vp.x > 32.0f && vp.x - 32.0f < qo_dlg_width) ? (vp.x - 32.0f) : qo_dlg_width;

    if (app->quick_open_open) {
        cui_box(ui, .id = "qo-scrim-box", .width = CUI_FILL, .height = CUI_FILL,
                .bg = cui_alpha(cui_color_of(ui, CUI_COLOR_SCRIM), 0.7f)) {
            cui_canvas_result scr = cui_canvas(ui, "qo-scrim", CUI_FILL, CUI_FILL, NULL, NULL, 0);
            if (scr.clicked) app->quick_open_open = false;
        }
    }

    /* Always emit a 0-height top-center anchor so first-frame popover placement never jumps. */
    cui_box(ui, .pad_top = top_y, .width = CUI_FILL) {
        (void)cui_canvas(ui, "qo-anchor", CUI_FILL, CUI_PX(0), NULL, NULL, 0);
    }

    bool just_opened = app->quick_open_open && !app->quick_open_pop_synced;
    if (just_opened) {
        cui_popover_open(ui, "Quick Open File");
        app->quick_open_pop_synced = true;
    } else if (!app->quick_open_open && app->quick_open_pop_synced) {
        cui_popover_close(ui, "Quick Open File");
        app->quick_open_pop_synced = false;
        app->quick_open_scroll_pending = false;
        app->quick_open_prev_mcount = -1;
    }

    bool close_after = false;
    bool pop_vis = cui_popover_begin(ui, "Quick Open File", &(cui_popover_opts){
        .placement = CUI_PLACE_BOTTOM,
        .width = panel_w,
        .pad = qo_pad,
        .gap = qo_gap,
    });
    if (pop_vis) {
        bool active = app->quick_open_open && !cui_is_disabled(ui);
        int fl = cui_search(ui, "qo-search", app->quick_open_query, sizeof app->quick_open_query,
                            .placeholder = "Quick open file...",
                            .size = CUI_SIZE_SM, .width = CUI_FILL);
        cui_id search_id = cui_last_id(ui);
        if (active) {
            dlg_focus_last(ui, &app->quick_open_want_focus);
            if (cui_is_focused(ui, search_id)) {
                cui_claim_text_input(ui, search_id, true, (cui_rect){0});
            }
        }
        if (fl & CUI_CHANGED) app->quick_open_selected = 0;

        qo_match matches[64];
        int mcount = 0;
        for (int i = 0; i < app->cached_project_file_count; ++i) {
            int sc = 0;
            if (!mcode_ui_score_path_match(app->cached_project_files[i], app->quick_open_query, &sc)) continue;
            if (mcount < 64) {
                matches[mcount++] = (qo_match){ i, sc };
            } else if (app->quick_open_query[0]) {
                int worst = 0;
                for (int j = 1; j < mcount; ++j) if (matches[j].score < matches[worst].score) worst = j;
                if (sc > matches[worst].score) matches[worst] = (qo_match){ i, sc };
            }
        }
        if (mcount > 1 && app->quick_open_query[0]) {
            qsort(matches, (size_t)mcount, sizeof matches[0], cmp_qo_match);
        }
        if (app->quick_open_selected >= mcount) app->quick_open_selected = mcount > 0 ? mcount - 1 : 0;
        if (app->quick_open_selected < 0) app->quick_open_selected = 0;

        int open_idx = -1;
        bool nav_moved = false;
        if (active && mcount > 0) {
            if (cui_key_pressed(ui, CUI_KEY_DOWN)) {
                app->quick_open_selected = (app->quick_open_selected + 1) % mcount;
                cui_key_consume(ui, CUI_KEY_DOWN);
                nav_moved = true;
            } else if (cui_key_pressed(ui, CUI_KEY_UP)) {
                app->quick_open_selected = (app->quick_open_selected + mcount - 1) % mcount;
                cui_key_consume(ui, CUI_KEY_UP);
                nav_moved = true;
            }
            if ((fl & CUI_SUBMITTED) || cui_key_pressed(ui, CUI_KEY_ENTER)) {
                cui_key_consume(ui, CUI_KEY_ENTER);
                open_idx = matches[app->quick_open_selected].idx;
            }
        }

        bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
        float font_scale = (cui_theme_get(ui)->font_scale > 0.0f)
            ? cui_theme_get(ui)->font_scale : 1.0f;
        cui_color sel_tint = app_theme_has_accent(ui)
            ? cui_color_of(ui, CUI_COLOR_ACCENT) : cui_color_of(ui, CUI_COLOR_FOREGROUND);
        cui_color sel_bg = cui_alpha(sel_tint, dark ? 0.20f : 0.12f);
        cui_color sel_bdr = cui_alpha(sel_tint, dark ? 0.42f : 0.26f);

        cui_rect list_r = cui_get_rect(ui, cui_make_id(ui, "qo-list"));
        float list_w = list_r.w;
        if (list_w <= 0.0f) {
            list_w = panel_w > qo_pad * 2.0f ? panel_w - qo_pad * 2.0f : 0.0f;
        }
        /* pad_x (8*2) + file icon (16) + row gap (7) = 39 */
        float avail_w = list_w > 39.0f ? list_w - 39.0f : 0.0f;

        float row_h = ceilf(fmaxf(16.0f, 13.0f * font_scale * 1.3f) + 8.0f);
        float max_list_h = fminf(340.0f, fmaxf(120.0f, vp.y - top_y - 84.0f));
        float list_h = (mcount > 0)
            ? fminf(max_list_h, (float)mcount * row_h + (float)(mcount - 1) * 1.0f + 2.0f)
            : ceilf(12.0f * font_scale * 1.45f) + 6.0f;

        bool list_layout_ready = !just_opened && !(fl & CUI_CHANGED) &&
                                 app->quick_open_prev_mcount == mcount;
        if (just_opened || (fl & CUI_CHANGED)) {
            cui_scroll_jump(ui, "qo-list", 0.0f);
            app->quick_open_scroll_pending = nav_moved;
            if (nav_moved) cui_request_redraw(ui);
        } else if (active && (nav_moved || app->quick_open_scroll_pending) && mcount > 0) {
            if (!list_layout_ready) {
                app->quick_open_scroll_pending = true;
                cui_request_redraw(ui);
            } else {
                cui_push_id_int(ui, 0);
                cui_rect row0_r = cui_get_rect(ui, cui_make_id(ui, "qo-row"));
                cui_pop_id(ui);
                cui_push_id_int(ui, app->quick_open_selected);
                cui_rect sel_r = cui_get_rect(ui, cui_make_id(ui, "qo-row"));
                cui_pop_id(ui);
                if (list_r.h > 0.0f && row0_r.h > 0.0f && sel_r.h > 0.0f) {
                    float row_top = sel_r.y - row0_r.y;
                    float row_bot = row_top + sel_r.h;
                    if (sel_r.y < list_r.y) {
                        cui_scroll_jump(ui, "qo-list", fmaxf(0.0f, floorf(row_top)));
                    } else if (sel_r.y + sel_r.h > list_r.y + list_r.h) {
                        cui_scroll_jump(ui, "qo-list", fmaxf(0.0f, ceilf(row_bot - list_r.h)));
                    }
                    app->quick_open_scroll_pending = false;
                } else {
                    app->quick_open_scroll_pending = true;
                    cui_request_redraw(ui);
                }
            }
        }
        app->quick_open_prev_mcount = mcount;

        cui_scroll(ui, .id = "qo-list", .width = CUI_FILL, .height = CUI_PX(list_h), .gap = 1) {
            if (mcount == 0) {
                if (app->cached_project_files_loading) {
                    cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
                        cui_spinner(ui, 13.0f);
                        cui_muted(ui, "Loading remote project files...");
                    }
                } else {
                    cui_muted(ui, "No matching files.");
                }
            }
            for (int i = 0; i < mcount; ++i) {
                const char *rel = app->cached_project_files[matches[i].idx];
                char dir_part[512];
                const char *base_name = "";
                mcode_ui_split_path_dir_base(rel, dir_part, sizeof dir_part, &base_name);
                bool sel = (i == app->quick_open_selected);

                float name_w = ceilf(cui_measure_text(ui, CUI_FONT_BODY, 13.0f * font_scale,
                                                      base_name, -1).width * 4.0f) / 4.0f;
                bool show_dir = (dir_part[0] != '\0');
                bool truncated = (avail_w > 0.0f && name_w > avail_w + 0.5f);
                if (show_dir && avail_w > 0.0f) {
                    float dir_pref = ceilf(cui_measure_text(ui, CUI_FONT_BODY, 11.5f * font_scale,
                                                            dir_part, -1).width * 4.0f) / 4.0f;
                    /* Hide dir_part when less than CUI's nowrap minimum remains so it never shrinks base_name. */
                    float dir_min = fminf(dir_pref, ceilf(11.5f * font_scale * 2.5f * 4.0f) / 4.0f);
                    float rem_w = avail_w - name_w - 7.0f;
                    show_dir = (rem_w >= dir_min + 0.5f);
                    if (!show_dir || dir_pref > rem_w + 0.5f) truncated = true;
                }

                cui_push_id_int(ui, i);
                bool clk = cui_card_begin(ui, &(cui_card_opts){
                    .id = "qo-row", .dir = CUI_ROW, .width = CUI_FILL,
                    .pad_x = 8, .pad_y = 4, .gap = 7, .align = CUI_ALIGN_CENTER,
                    .hoverable = true, .radius = 5.0f,
                    .border = sel ? 1.0f : -1.0f, .border_color = sel_bdr,
                    .bg = sel ? sel_bg : CUI_RGBA(0x00000001u),
                });
                mcode_ui_draw_file_type_icon(ui, base_name, false);
                cui_box(ui, .id = "qo-name") {
                    cui_text(ui, base_name, .font = CUI_FONT_BODY, .size = 13.0f,
                             .line_height = 1.3f,
                             .color = sel ? CUI_COLOR_FOREGROUND
                                          : cui_mix(cui_color_of(ui, CUI_COLOR_FOREGROUND),
                                                    cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY),
                                                    0.15f),
                             .nowrap = true);
                }
                if (show_dir) {
                    cui_box(ui, .id = "qo-dir", .width = CUI_FILL) {
                        cui_text(ui, dir_part, .font = CUI_FONT_BODY, .size = 11.5f,
                                 .line_height = 1.3f,
                                 .color = sel ? CUI_COLOR_TEXT_SECONDARY : CUI_COLOR_TEXT_MUTED,
                                 .width = CUI_FILL, .nowrap = true);
                    }
                }
                cui_card_end(ui);
                if (truncated) cui_tooltip(ui, rel);
                if (clk && active) open_idx = matches[i].idx;
                cui_pop_id(ui);
            }
        }

        if (open_idx >= 0 && open_idx < app->cached_project_file_count) {
            mcode_ui_open_file_at_line_ex(app, ui, app->cached_project_files_root,
                                          &app->cached_project_files_remote,
                                          app->cached_project_files[open_idx], 0);
            close_after = true;
        }
        cui_popover_end(ui);
    }

    if (close_after) {
        app->quick_open_open = false;
        cui_popover_close(ui, "Quick Open File");
        app->quick_open_pop_synced = false;
        app->quick_open_scroll_pending = false;
        app->quick_open_prev_mcount = -1;
    } else if (app->quick_open_open && !cui_popover_is_open(ui, "Quick Open File")) {
        app->quick_open_open = false;
        app->quick_open_pop_synced = false;
        app->quick_open_scroll_pending = false;
        app->quick_open_prev_mcount = -1;
    }
}

static void draw_snippets_dialog(mcode_app *app, cui_ctx *ui) {
    mcode_thread *sel = mcode_store_selected_thread(&app->store);
    const mcode_project *proj = sel ? mcode_store_find_project(&app->store, sel->project_id)
                                    : (app->store.selected_project_id[0]
                                           ? mcode_store_find_project(&app->store, app->store.selected_project_id)
                                           : NULL);
    bool has_local_proj = (proj && !mcode_project_is_remote(proj));
    if (app->snippets_scope == 1 && !has_local_proj) app->snippets_scope = 0;

    const char *active_proj_id = (app->snippets_scope == 1 && has_local_proj) ? proj->id : "";

    cui_dialog(ui, "Prompt Snippets", &app->snippets_dialog_open,
               .description = "Save reusable prompts globally or per project. Trigger with / in chat or the bookmark button.",
               .width = 560) {
        cui_column(ui, .width = CUI_FILL, .gap = 10) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                static const char *const k_scope_labels[2] = { "Global", "This Project" };
                int sc = app->snippets_scope;
                cui_push_disabled(ui, !has_local_proj);
                if (cui_segmented(ui, "snip-scope-seg", k_scope_labels, 2, &sc,
                                  .size = CUI_SIZE_SM)) {
                    app->snippets_scope = (sc == 1 && has_local_proj) ? 1 : 0;
                    app->snippets_edit_id[0] = '\0';
                    active_proj_id = (app->snippets_scope == 1 && has_local_proj) ? proj->id : "";
                }
                cui_pop_disabled(ui);
                if (app->snippets_scope == 1 && has_local_proj) {
                    cui_badge(ui, proj->name, .icon = CUI_ICON_FOLDER, .size = CUI_SIZE_SM);
                }
                cui_spacer(ui);
            }

            cui_column(ui, .id = "snippets-list-scroll", .width = CUI_FILL,
                       .max_height = 190.0f, .scroll_y = true, .gap = 6) {
                char delete_id[MCODE_ID_MAX] = "";
                char insert_body[MCODE_SNIPPET_BODY_MAX] = "";
                int listed = 0;
                for (int i = 0; i < app->store.snippet_count; ++i) {
                    const mcode_prompt_snippet *sn = &app->store.snippets[i];
                    if (strcmp(sn->project_id, active_proj_id) != 0) continue;
                    listed++;

                    char trig[MCODE_SNIPPET_NAME_MAX + 4] = "";
                    mcode_snippet_slash_cmd(sn->name, trig, sizeof trig);
                    bool editing = (app->snippets_edit_id[0] &&
                                    strcmp(app->snippets_edit_id, sn->id) == 0);

                    cui_push_id(ui, sn->id);
                    cui_card(ui, .width = CUI_FILL, .muted = !editing, .pad_x = 10, .pad_y = 8,
                             .radius = 8, .gap = 4,
                             .border = editing ? 1.0f : 0.0f,
                             .border_color = editing ? CUI_COLOR_ACCENT : CUI_COLOR_BORDER) {
                        cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                            cui_text(ui, sn->name, .font = CUI_FONT_MEDIUM, .size = 12.5f,
                                     .nowrap = true);
                            if (trig[0]) {
                                cui_text(ui, trig, .font = CUI_FONT_MONO, .size = 11.5f,
                                         .color = CUI_COLOR_ACCENT, .nowrap = true);
                            }
                            cui_spacer(ui);
                            if (sel) {
                                if (cui_button(ui, "Insert", .variant = CUI_BUTTON_GHOST,
                                               .size = CUI_SIZE_SM, .icon = CUI_ICON_ARROW_RIGHT,
                                               .tooltip = "Insert into composer")) {
                                    snprintf(insert_body, sizeof insert_body, "%s", sn->body);
                                }
                            }
                            if (cui_icon_button(ui, CUI_ICON_PENCIL, .size = CUI_SIZE_SM,
                                                .variant = CUI_BUTTON_GHOST,
                                                .tooltip = "Edit snippet")) {
                                snprintf(app->snippets_edit_id, sizeof app->snippets_edit_id,
                                         "%s", sn->id);
                                snprintf(app->snippets_name, sizeof app->snippets_name,
                                         "%s", sn->name);
                                snprintf(app->snippets_body, sizeof app->snippets_body,
                                         "%s", sn->body);
                                app->snippets_want_focus = true;
                            }
                            if (cui_icon_button(ui, CUI_ICON_TRASH_2, .size = CUI_SIZE_SM,
                                                .variant = CUI_BUTTON_GHOST,
                                                .tooltip = "Delete snippet")) {
                                snprintf(delete_id, sizeof delete_id, "%s", sn->id);
                            }
                        }
                        char preview[180];
                        size_t pw = 0;
                        bool prev_sp = true;
                        for (const char *p = sn->body; *p && pw + 1 < sizeof preview; ++p) {
                            unsigned char c = (unsigned char)*p;
                            if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
                                if (!prev_sp) { preview[pw++] = ' '; prev_sp = true; }
                            } else {
                                preview[pw++] = (char)c;
                                prev_sp = false;
                            }
                        }
                        while (pw > 0 && preview[pw - 1] == ' ') --pw;
                        preview[pw] = '\0';
                        cui_text(ui, preview, .size = 11.5f, .color = CUI_COLOR_TEXT_SECONDARY,
                                 .width = CUI_FILL, .nowrap = true);
                    }
                    cui_pop_id(ui);
                }
                if (listed == 0) {
                    cui_box(ui, .width = CUI_FILL, .pad = 16, .align = CUI_ALIGN_CENTER) {
                        cui_text(ui, app->snippets_scope == 1
                                     ? "No project snippets yet. Add one below."
                                     : "No global snippets yet. Add one below.",
                                 .size = 12.0f, .color = CUI_COLOR_TEXT_MUTED,
                                 .align = CUI_TEXT_CENTER);
                    }
                }
                if (delete_id[0]) {
                    if (strcmp(app->snippets_edit_id, delete_id) == 0) {
                        app->snippets_edit_id[0] = '\0';
                        app->snippets_name[0] = '\0';
                        app->snippets_body[0] = '\0';
                    }
                    if (mcode_store_remove_snippet(&app->store, delete_id)) {
                        mcode_ui_mark_dirty(app);
                    }
                }
                if (insert_body[0]) {
                    mcode_ui_insert_snippet_into_composer(app, ui, insert_body, false);
                    app->snippets_dialog_open = false;
                }
            }

            cui_separator(ui);
            bool is_editing = (app->snippets_edit_id[0] != '\0');
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_text(ui, is_editing ? "Edit Snippet" : "New Snippet",
                         .font = CUI_FONT_MEDIUM, .size = 12.5f);
                char live_trig[MCODE_SNIPPET_NAME_MAX + 4] = "";
                if (mcode_snippet_slash_cmd(app->snippets_name, live_trig, sizeof live_trig)) {
                    cui_text(ui, live_trig, .font = CUI_FONT_MONO, .size = 11.5f,
                             .color = CUI_COLOR_ACCENT, .nowrap = true);
                }
                cui_spacer(ui);
                if (is_editing) {
                    if (cui_button(ui, "Cancel Edit", .variant = CUI_BUTTON_GHOST,
                                   .size = CUI_SIZE_SM)) {
                        app->snippets_edit_id[0] = '\0';
                        app->snippets_name[0] = '\0';
                        app->snippets_body[0] = '\0';
                    }
                }
            }

            cui_input(ui, "snip-name-input", app->snippets_name, sizeof app->snippets_name,
                      .label = "Name / Trigger",
                      .placeholder = "Review Staged Diff",
                      .width = CUI_FILL);
            if (app->snippets_want_focus) {
                cui_id nid = cui_last_id(ui);
                if (nid != 0) cui_set_focus(ui, nid);
                app->snippets_want_focus = false;
            }
            cui_textarea(ui, "snip-body-input", app->snippets_body, sizeof app->snippets_body,
                         .label = "Prompt text",
                         .placeholder = "Review my staged diff for bugs, edge cases, and missing tests...",
                         .height = 96, .width = CUI_FILL);

            bool can_save = !mcode_ui_str_is_blank(app->snippets_name) &&
                            !mcode_ui_str_is_blank(app->snippets_body);
            cui_row(ui, .width = CUI_FILL, .justify = CUI_JUSTIFY_END, .gap = 8) {
                if (cui_button(ui, is_editing ? "Save Snippet###snip-save-btn"
                                              : "Add Snippet###snip-save-btn",
                               .variant = CUI_BUTTON_PRIMARY,
                               .icon = is_editing ? CUI_ICON_CHECK : CUI_ICON_PLUS,
                               .disabled = !can_save)) {
                    if (is_editing) {
                        if (mcode_store_update_snippet(&app->store, app->snippets_edit_id,
                                                       active_proj_id,
                                                       app->snippets_name, app->snippets_body)) {
                            mcode_ui_mark_dirty(app);
                            app->snippets_edit_id[0] = '\0';
                            app->snippets_name[0] = '\0';
                            app->snippets_body[0] = '\0';
                        }
                    } else {
                        if (mcode_store_add_snippet(&app->store, active_proj_id,
                                                    app->snippets_name, app->snippets_body)) {
                            mcode_ui_mark_dirty(app);
                            app->snippets_name[0] = '\0';
                            app->snippets_body[0] = '\0';
                        }
                    }
                }
            }
        }

        cui_dialog_footer(ui) {
            if (cui_button(ui, "Done", .variant = CUI_BUTTON_SECONDARY)) {
                app->snippets_dialog_open = false;
            }
        }
    }
}

void mcode_ui_draw_dialogs(mcode_app *app, cui_ctx *ui) {
    draw_project_dialog(app, ui);
    draw_rename_project_dialog(app, ui);
    draw_rename_thread_dialog(app, ui);
    draw_new_thread_dialog(app, ui);
    draw_provider_test_dialog(app, ui);
    draw_git_dialog(app, ui);
    draw_project_actions_dialog(app, ui);
    draw_snippets_dialog(app, ui);
    draw_discard_dialog(app, ui);
    draw_unsaved_changes_dialog(app, ui);
    draw_image_lightbox_dialog(app, ui);
    draw_quick_preview_dialog(app, ui);
    draw_git_tools_dialog(app, ui);
    draw_fs_modal_dialog(app, ui);
    mcode_ui_android_draw_dialogs(app, ui);
    mcode_ui_ios_draw_dialogs(app, ui);
}
