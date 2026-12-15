#include "mcode_ui_internal.h"
#include "mcode_git.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

enum {
    REMOTE_PROJ_MODE_CREATE = 0,
    REMOTE_PROJ_MODE_OPEN = 1,
    REMOTE_PROJ_MODE_CLONE = 2,
    REMOTE_PROJ_MODE_GITHUB = 3,
};

static void remote_setting_row_begin(cui_ctx *ui, const char *label, bool compact) {
    cui_box_begin(ui, &(cui_box){
        .dir = compact ? CUI_COLUMN : CUI_ROW,
        .gap = compact ? 6.0f : 16.0f,
        .align = compact ? CUI_ALIGN_STRETCH : CUI_ALIGN_CENTER,
    });
    cui_text(ui, label, .font = CUI_FONT_MEDIUM, .width = compact ? CUI_FILL : CUI_PX(148));
}

static void remote_trim_copy(const char *src, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!src) return;
    while (*src && isspace((unsigned char)*src)) ++src;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) --len;
    if (len >= cap) len = cap - 1;
    memcpy(out, src, len);
    out[len] = '\0';
}

static void remote_join_preview(const char *parent, const char *leaf, bool is_win,
                                char *out, size_t cap) {
    if (!out || cap == 0) return;
    char pbuf[MCODE_PATH_MAX];
    char lbuf[MCODE_NAME_MAX];
    remote_trim_copy(parent, pbuf, sizeof pbuf);
    remote_trim_copy(leaf, lbuf, sizeof lbuf);
    size_t plen = strlen(pbuf);
    while (plen > 1 && !(plen == 3 && pbuf[1] == ':') &&
           (pbuf[plen - 1] == '/' || pbuf[plen - 1] == '\\')) {
        pbuf[--plen] = '\0';
    }
    const char *name = lbuf[0] ? lbuf : "<project-name>";
    if (!pbuf[0]) {
        snprintf(out, cap, "%s", name);
        return;
    }
    bool use_backslash = is_win || (strchr(pbuf, '\\') != NULL && strchr(pbuf, '/') == NULL);
    bool ends_sep = (plen > 0 && (pbuf[plen - 1] == '/' || pbuf[plen - 1] == '\\'));
    const char *sep = ends_sep ? "" : (use_backslash ? "\\" : "/");
    snprintf(out, cap, "%s%s%s", pbuf, sep, name);
}

static void remote_focus_last(cui_ctx *ui, bool *want_focus) {
    cui_id id = cui_last_id(ui);
    if (*want_focus && id != 0) {
        cui_set_focus(ui, id);
        cui_request_redraw(ui);
        *want_focus = false;
    }
}

static const mcode_project *find_remote_project_by_github_slug(const mcode_app *app,
                                                               const char *worker_id,
                                                               const char *full_name) {
    if (!app || !worker_id || !worker_id[0] || !full_name || !full_name[0]) return NULL;
    char target[192] = "";
    for (size_t i = 0; full_name[i] && i + 1 < sizeof target; ++i) {
        target[i] = (char)tolower((unsigned char)full_name[i]);
        target[i + 1] = '\0';
    }
    for (int i = 0; i < app->store.project_count; ++i) {
        const mcode_project *p = &app->store.projects[i];
        if (!mcode_project_is_remote(p) || strcmp(p->remote_worker_id, worker_id) != 0) continue;
        char slug[192] = "";
        if (p->remote_url[0] &&
            mcode_github_extract_owner_repo(p->remote_url, slug, sizeof slug) &&
            strcmp(slug, target) == 0) {
            return p;
        }
    }
    return NULL;
}

static void try_create_remote_project(mcode_app *app, const mcode_remote_worker *w) {
    if (!w) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err,
                 "Remote machine is offline.");
        return;
    }
    char clean_name[MCODE_NAME_MAX];
    char clean_parent[MCODE_PATH_MAX];
    remote_trim_copy(app->remote_proj_new_name, clean_name, sizeof clean_name);
    remote_trim_copy(app->remote_proj_parent, clean_parent, sizeof clean_parent);
    if (!clean_name[0]) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err, "Enter a project name.");
        return;
    }
    if (!clean_parent[0]) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err, "Choose a location folder.");
        return;
    }
    if (strcmp(clean_name, ".") == 0 || strcmp(clean_name, "..") == 0 ||
        strchr(clean_name, '/') != NULL || strchr(clean_name, '\\') != NULL) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err,
                 "Project name cannot contain path separators.");
        return;
    }
    if (!mcode_remote_create_project(app->remote, app->remote_proj_worker_id,
                                     clean_parent, clean_name, app->remote_proj_init_git)) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err, "Relay is not connected.");
        return;
    }
    app->remote_proj_err[0] = '\0';
    app->remote_proj_modal_open = false;
}

static void try_add_remote_project(mcode_app *app, cui_ctx *ui, const mcode_remote_worker *w) {
    if (!w) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err,
                 "Remote machine is offline.");
        return;
    }
    char clean_path[MCODE_PATH_MAX];
    char clean_name[MCODE_NAME_MAX];
    remote_trim_copy(app->remote_proj_path, clean_path, sizeof clean_path);
    remote_trim_copy(app->remote_proj_name, clean_name, sizeof clean_name);
    if (!clean_path[0]) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err, "Enter a remote folder path.");
        return;
    }
    if (!mcode_remote_add_project(app->remote, app->remote_proj_worker_id,
                                  clean_path, clean_name)) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err, "Relay is not connected.");
        return;
    }
    app->remote_proj_err[0] = '\0';
    app->remote_proj_modal_open = false;
    app_chrome_notify(app->chrome, ui, "Added remote project.", CUI_TONE_SUCCESS);
}

static void try_clone_remote_project(mcode_app *app, const mcode_remote_worker *w,
                                     const char *url, const char *full_name,
                                     const char *parent_dir, const char *folder_name) {
    if (!w) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err,
                 "Remote machine is offline.");
        return;
    }
    char clean_url[384], clean_full[192], clean_parent[MCODE_PATH_MAX], clean_folder[MCODE_NAME_MAX];
    remote_trim_copy(url, clean_url, sizeof clean_url);
    remote_trim_copy(full_name, clean_full, sizeof clean_full);
    remote_trim_copy(parent_dir, clean_parent, sizeof clean_parent);
    remote_trim_copy(folder_name, clean_folder, sizeof clean_folder);
    if ((!clean_url[0] && !clean_full[0]) || clean_url[0] == '-' || clean_full[0] == '-') {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err,
                 "Enter a valid Git repository URL.");
        return;
    }
    if (!clean_parent[0]) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err, "Choose a location folder.");
        return;
    }
    if (!clean_folder[0] || strcmp(clean_folder, ".") == 0 || strcmp(clean_folder, "..") == 0 ||
        strchr(clean_folder, '/') != NULL || strchr(clean_folder, '\\') != NULL) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err,
                 "Folder name cannot contain path separators.");
        return;
    }
    if (!mcode_remote_clone_project(app->remote, app->remote_proj_worker_id,
                                    clean_url, clean_full, clean_parent, clean_folder)) {
        snprintf(app->remote_proj_err, sizeof app->remote_proj_err, "Relay is not connected.");
        return;
    }
    app->remote_proj_err[0] = '\0';
}

static void draw_remote_project_github(mcode_app *app, cui_ctx *ui,
                                       const mcode_remote_worker *w,
                                       bool cloning, const mcode_remote_clone_state *cs,
                                       const mcode_remote_auth_prompt *ap) {
    const char *wname = app->remote_proj_worker_name[0] ? app->remote_proj_worker_name : "Remote Machine";
    bool is_win = (w && strcmp(w->os, "windows") == 0);
    bool rem_gh_login = (ap && ap->active && ap->is_github &&
                         strcmp(ap->worker_id, app->remote_proj_worker_id) == 0);

    /* Remote host GitHub CLI & auth readiness banner */
    if (w) {
        cui_card(ui, .width = CUI_FILL, .pad_x = 12, .pad_y = 9, .gap = 8, .muted = true, .radius = 8) {
            if (rem_gh_login) {
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_spinner(ui, 14);
                    char wlbl[160];
                    snprintf(wlbl, sizeof wlbl, "Signing in to GitHub on %s...", wname);
                    cui_text(ui, wlbl, .font = CUI_FONT_MEDIUM, .size = 12.5f, .width = CUI_FILL);
                }
                if (ap->code[0]) {
                    cui_text(ui, "Enter this one-time code in your browser to authorize the remote machine:",
                             .size = 12.0f, .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL);
                    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                        cui_box(ui, .pad_x = 10, .pad_y = 5, .bg = CUI_COLOR_SURFACE,
                                .border = 1, .border_color = CUI_COLOR_BORDER, .radius = 6) {
                            cui_text(ui, ap->code, .font = CUI_FONT_MONO, .size = 15.0f);
                        }
                        bool copied = app->remote_gh_code_copied_at > 0.0 &&
                                      (mcode_now_mono() - app->remote_gh_code_copied_at) < 2.0;
                        if (cui_button(ui, copied ? "Copied##rem-gh-copy" : "Copy Code##rem-gh-copy",
                                       .variant = CUI_BUTTON_OUTLINE,
                                       .icon = copied ? CUI_ICON_CHECK : CUI_ICON_COPY,
                                       .size = CUI_SIZE_SM)) {
                            cui_clipboard_set(ui, ap->code);
                            app->remote_gh_code_copied_at = mcode_now_mono();
                        }
                        if (cui_button(ui, "Open Browser##rem-gh-open", .variant = CUI_BUTTON_PRIMARY,
                                       .icon = CUI_ICON_EXTERNAL_LINK, .size = CUI_SIZE_SM)) {
                            cui_app_open_url(ap->url[0] ? ap->url : "https://github.com/login/device");
                        }
                    }
                } else {
                    cui_text(ui, "Requesting one-time device code from GitHub...",
                             .size = 12.0f, .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL);
                }
            } else if (w->gh_installing) {
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_spinner(ui, 14);
                    char ilbl[160];
                    snprintf(ilbl, sizeof ilbl, "Installing GitHub CLI on %s...", wname);
                    cui_text(ui, ilbl, .font = CUI_FONT_MEDIUM, .size = 12.5f);
                }
            } else if (!w->gh_installed) {
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 14, CUI_COLOR_WARNING);
                    char nlbl[160];
                    snprintf(nlbl, sizeof nlbl, "GitHub CLI not installed on %s", wname);
                    cui_text(ui, nlbl, .font = CUI_FONT_MEDIUM, .size = 12.5f,
                             .width = CUI_FILL, .nowrap = true);
                    if (cui_button(ui, "Install gh", .variant = CUI_BUTTON_SECONDARY,
                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_DOWNLOAD,
                                   .disabled = cloning)) {
                        if (!mcode_remote_install_gh(app->remote, app->remote_proj_worker_id)) {
                            snprintf(app->remote_proj_err, sizeof app->remote_proj_err,
                                     "Relay is not connected.");
                        }
                    }
                }
                cui_text(ui, "Public repos still clone via git; install gh to clone private repos and push.",
                         .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL);
            } else if (w->gh_auth == 1) {
                cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, CUI_ICON_MONITOR, 13.5f, CUI_COLOR_TEXT_SECONDARY);
                    cui_text(ui, wname, .font = CUI_FONT_MEDIUM, .size = 12.5f);
                    char gh_badge[80];
                    if (w->gh_user[0]) snprintf(gh_badge, sizeof gh_badge, "GitHub @%s", w->gh_user);
                    else snprintf(gh_badge, sizeof gh_badge, "GitHub Signed in");
                    cui_badge(ui, gh_badge, .tone = CUI_TONE_SUCCESS, .size = CUI_SIZE_SM);
                    cui_spacer(ui);
                    if (app->gh_state == MCODE_GH_READY) {
                        if (cui_button(ui, "Re-sync##rem-gh-resync", .variant = CUI_BUTTON_GHOST,
                                       .size = CUI_SIZE_SM, .icon = CUI_ICON_UPLOAD,
                                       .disabled = cloning,
                                       .tooltip = "Re-sync local GitHub CLI token to this remote machine")) {
                            char serr[192] = "";
                            if (!mcode_remote_sync_github_auth(app->remote, app->remote_proj_worker_id,
                                                               NULL, serr, sizeof serr)) {
                                snprintf(app->remote_proj_err, sizeof app->remote_proj_err, "%s",
                                         serr[0] ? serr : "Could not sync GitHub auth.");
                            }
                        }
                    }
                }
            } else {
                cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, CUI_ICON_MONITOR, 13.5f, CUI_COLOR_TEXT_SECONDARY);
                    cui_text(ui, wname, .font = CUI_FONT_MEDIUM, .size = 12.5f);
                    cui_badge(ui, "Not signed in", .tone = CUI_TONE_WARNING, .size = CUI_SIZE_SM);
                    cui_spacer(ui);
                    if (app->gh_state == MCODE_GH_READY) {
                        if (cui_button(ui, "Sync Auth##rem-gh-sync", .variant = CUI_BUTTON_PRIMARY,
                                       .size = CUI_SIZE_SM, .icon = CUI_ICON_UPLOAD,
                                       .disabled = cloning,
                                       .tooltip = "Copy this computer's GitHub CLI auth to the remote machine")) {
                            char serr[192] = "";
                            if (!mcode_remote_sync_github_auth(app->remote, app->remote_proj_worker_id,
                                                               NULL, serr, sizeof serr)) {
                                snprintf(app->remote_proj_err, sizeof app->remote_proj_err, "%s",
                                         serr[0] ? serr : "Could not sync GitHub auth.");
                            }
                        }
                    }
                    if (cui_button(ui, "Sign in##rem-gh-login", .variant = CUI_BUTTON_SECONDARY,
                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_LOG_IN,
                                   .disabled = cloning,
                                   .tooltip = "Sign in to GitHub directly on the remote machine via device code")) {
                        if (!mcode_remote_start_github_login(app->remote, app->remote_proj_worker_id)) {
                            snprintf(app->remote_proj_err, sizeof app->remote_proj_err,
                                     "Relay is not connected.");
                        }
                    }
                }
                cui_text(ui, "Sync your local GitHub login or sign in to clone private repos and push from this machine.",
                         .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL);
            }
        }
    }

    /* Local GitHub repository browser */
    if (app->gh_state == MCODE_GH_IDLE || app->gh_state == MCODE_GH_LOADING) {
        const char *label = app->gh_op == MCODE_GH_OP_LOGOUT      ? "Signing out of GitHub..."
                          : app->gh_op == MCODE_GH_OP_FETCH_REPOS ? "Loading GitHub repositories..."
                                                                  : "Checking GitHub account...";
        cui_box(ui, .pad_y = 22, .width = CUI_FILL, .align = CUI_ALIGN_CENTER) {
            cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_spinner(ui, 15);
                cui_text(ui, label, .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            }
        }
        return;
    }

    if (app->gh_state == MCODE_GH_NO_CLI) {
        if (!app->gh_install_plan.cmd_display[0]) {
            mcode_github_detect_install_plan(&app->gh_install_plan);
        }
        const mcode_github_install_plan *plan = &app->gh_install_plan;
        cui_card(ui, .width = CUI_FILL, .pad = 14, .gap = 8, .muted = true, .radius = 8) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 15, CUI_COLOR_WARNING);
                cui_text(ui, "Install GitHub CLI locally to browse your repos",
                         .font = CUI_FONT_MEDIUM, .size = 13.0f);
            }
            cui_text(ui, "Mcode uses your local gh CLI to list repositories, or you can paste any URL in the Clone URL tab.",
                     .size = 12.0f, .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL);
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                if (plan->can_run_direct || plan->needs_terminal) {
                    if (cui_button(ui, "Install GitHub CLI", .variant = CUI_BUTTON_PRIMARY,
                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_DOWNLOAD)) {
                        mcode_ui_github_start_install(app, ui);
                    }
                }
                if (cui_button(ui, "Check Again", .variant = CUI_BUTTON_OUTLINE,
                               .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW)) {
                    mcode_ui_github_refresh(app);
                }
            }
        }
        return;
    }

    if (app->gh_state == MCODE_GH_INSTALLING_CLI) {
        cui_card(ui, .width = CUI_FILL, .pad = 14, .gap = 8, .muted = true, .radius = 8) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_spinner(ui, 14);
                cui_text(ui, "Installing local GitHub CLI...", .font = CUI_FONT_MEDIUM, .size = 13.0f);
            }
        }
        return;
    }

    if (app->gh_state == MCODE_GH_LOGGED_OUT) {
        cui_card(ui, .width = CUI_FILL, .pad = 14, .gap = 8, .muted = true, .radius = 8) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_icon(ui, CUI_ICON_GIT_BRANCH, 15, CUI_COLOR_ACCENT);
                cui_text(ui, "Sign in to GitHub", .font = CUI_FONT_MEDIUM, .size = 13.5f);
            }
            cui_text(ui, "Sign in locally to browse your repositories and sync GitHub auth to remote machines.",
                     .size = 12.0f, .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL);
            if (cui_button(ui, "Sign in with GitHub", .variant = CUI_BUTTON_PRIMARY,
                           .icon = CUI_ICON_LOG_IN, .full_width = true)) {
                mcode_ui_github_start_login(app);
            }
        }
        return;
    }

    if (app->gh_state == MCODE_GH_LOGGING_IN) {
        char login_code[32] = "";
        char login_url[256] = "";
        mcode_mutex_lock(&app->gh_mu);
        snprintf(login_code, sizeof login_code, "%s", app->gh_login_code);
        snprintf(login_url, sizeof login_url, "%s", app->gh_login_url);
        mcode_mutex_unlock(&app->gh_mu);

        cui_card(ui, .width = CUI_FILL, .pad = 14, .gap = 8, .muted = true, .radius = 8) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_spinner(ui, 14);
                cui_text(ui, "Waiting for GitHub authorization...",
                         .font = CUI_FONT_MEDIUM, .size = 13.0f);
            }
            if (login_code[0]) {
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_box(ui, .pad_x = 10, .pad_y = 5, .bg = CUI_COLOR_SURFACE,
                            .border = 1, .border_color = CUI_COLOR_BORDER, .radius = 6) {
                        cui_text(ui, login_code, .font = CUI_FONT_MONO, .size = 15.0f);
                    }
                    bool copied = app->gh_login_copied_at > 0.0 &&
                                  (mcode_now_mono() - app->gh_login_copied_at) < 2.0;
                    if (cui_button(ui, copied ? "Copied##rgh-copy-local" : "Copy Code##rgh-copy-local",
                                   .variant = CUI_BUTTON_OUTLINE,
                                   .icon = copied ? CUI_ICON_CHECK : CUI_ICON_COPY,
                                   .size = CUI_SIZE_SM)) {
                        cui_clipboard_set(ui, login_code);
                        app->gh_login_copied_at = mcode_now_mono();
                    }
                    if (cui_button(ui, "Open Browser##rgh-open-local", .variant = CUI_BUTTON_PRIMARY,
                                   .icon = CUI_ICON_EXTERNAL_LINK, .size = CUI_SIZE_SM)) {
                        cui_app_open_url(login_url[0] ? login_url : "https://github.com/login/device");
                    }
                }
            }
        }
        return;
    }

    if (app->gh_state == MCODE_GH_ERROR) {
        cui_alert(ui, app->gh_err[0] ? app->gh_err : "Could not load GitHub repositories.",
                  .tone = CUI_TONE_DANGER);
        if (cui_button(ui, "Retry", .variant = CUI_BUTTON_PRIMARY,
                       .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW)) {
            mcode_ui_github_refresh(app);
        }
        return;
    }

    /* MCODE_GH_READY */
    cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
        cui_icon(ui, CUI_ICON_CIRCLE_USER, 14, CUI_COLOR_TEXT_SECONDARY);
        char acct[128];
        snprintf(acct, sizeof acct, "@%s", app->gh_username[0] ? app->gh_username : "github");
        cui_text(ui, acct, .font = CUI_FONT_MEDIUM, .size = 12.5f);
        if (app->gh_repo_count > 0) {
            char cnt[16];
            snprintf(cnt, sizeof cnt, "%d", app->gh_repo_count);
            cui_badge(ui, cnt, .size = CUI_SIZE_SM);
        }
        cui_spacer(ui);
        if (cui_icon_button(ui, CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM,
                            .variant = CUI_BUTTON_GHOST, .disabled = cloning,
                            .tooltip = "Refresh GitHub repositories")) {
            mcode_ui_github_refresh(app);
        }
    }

    cui_search(ui, "remote-gh-filter", app->remote_gh_filter, sizeof app->remote_gh_filter,
               .placeholder = "Search GitHub repositories...",
               .size = CUI_SIZE_SM, .width = CUI_FILL, .disabled = cloning);
    remote_focus_last(ui, &app->remote_proj_want_focus);

    if (app->gh_repo_count == 0) {
        cui_box(ui, .pad_y = 14, .width = CUI_FILL) {
            cui_muted(ui, "No repositories found on this GitHub account.");
        }
    } else {
        float list_h = app->gh_repo_count <= 3 ? (float)app->gh_repo_count * 50.0f + 8.0f : 186.0f;
        cui_scroll(ui, .id = "remote-gh-repo-list", .width = CUI_FILL,
                   .height = CUI_PX(list_h), .gap = 4) {
            int shown = 0;
            for (int i = 0; i < app->gh_repo_count; ++i) {
                const mcode_github_repo *r = &app->gh_repos[i];
                if (app->remote_gh_filter[0] &&
                    !mcode_ui_contains_icase(r->full_name, app->remote_gh_filter) &&
                    !mcode_ui_contains_icase(r->description, app->remote_gh_filter) &&
                    !mcode_ui_contains_icase(r->language, app->remote_gh_filter)) {
                    continue;
                }
                ++shown;
                const mcode_project *existing =
                    find_remote_project_by_github_slug(app, app->remote_proj_worker_id, r->full_name);
                bool cloning_this = cloning && cs && strcmp(cs->target, r->full_name) == 0;

                cui_push_id_int(ui, i);
                bool clicked = cui_card_begin(ui, &(cui_card_opts){
                    .id = "rghrepo",
                    .dir = CUI_ROW,
                    .align = CUI_ALIGN_CENTER,
                    .width = CUI_FILL,
                    .pad_x = 10,
                    .pad_y = 7,
                    .gap = 8,
                    .hoverable = !cloning && w != NULL,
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
                    cui_badge(ui, "Added", .tone = CUI_TONE_SUCCESS, .size = CUI_SIZE_SM);
                } else if (cloning_this) {
                    cui_spinner(ui, 13);
                } else {
                    cui_icon(ui, CUI_ICON_DOWNLOAD, 14, CUI_COLOR_ACCENT);
                }
                cui_card_end(ui);
                cui_pop_id(ui);

                if (clicked && !cloning && w) {
                    if (existing) {
                        app->remote_proj_modal_open = false;
                    } else {
                        try_clone_remote_project(app, w, r->clone_url, r->full_name,
                                                 app->remote_proj_parent, r->name);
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

    const char *loc_ph = is_win ? "C:\\Users\\you\\.mcode\\projects" : "~/.mcode/projects";
    int lf = cui_input(ui, "remote-gh-parent", app->remote_proj_parent,
                       sizeof app->remote_proj_parent,
                       .label = "Clone into",
                       .placeholder = loc_ph,
                       .size = CUI_SIZE_SM,
                       .disabled = cloning,
                       .width = CUI_FILL);
    if (lf & CUI_CHANGED) app->remote_proj_err[0] = '\0';

    if (cloning && cs) {
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_spinner(ui, 14);
            cui_text(ui, cs->status[0] ? cs->status : "Cloning repository...",
                     .font = CUI_FONT_MONO, .size = 12,
                     .color = CUI_COLOR_TEXT_SECONDARY, .width = CUI_FILL, .nowrap = true);
        }
    }
}

void mcode_ui_open_remote_project_modal(mcode_app *app, const char *worker_id) {
    if (!app || !worker_id || !worker_id[0]) return;
    const mcode_remote_worker *w = mcode_remote_find_worker(app->remote, worker_id);
    if (!w) return;
    snprintf(app->remote_proj_worker_id, sizeof app->remote_proj_worker_id, "%s", w->id);
    snprintf(app->remote_proj_worker_name, sizeof app->remote_proj_worker_name, "%s", w->name);
    app->remote_proj_mode = REMOTE_PROJ_MODE_CREATE;
    app->remote_proj_init_git = true;
    app->remote_proj_new_name[0] = '\0';
    if (w->default_project_dir[0]) {
        snprintf(app->remote_proj_parent, sizeof app->remote_proj_parent, "%s",
                 w->default_project_dir);
    } else {
        snprintf(app->remote_proj_parent, sizeof app->remote_proj_parent, "~/.mcode/projects");
    }
    app->remote_proj_path[0] = '\0';
    app->remote_proj_name[0] = '\0';
    app->remote_clone_url[0] = '\0';
    app->remote_clone_folder[0] = '\0';
    app->remote_clone_folder_edited = false;
    app->remote_gh_filter[0] = '\0';
    app->remote_gh_code_copied_at = 0.0;
    app->remote_proj_err[0] = '\0';
    app->remote_proj_want_focus = true;
    if (app->remote) mcode_remote_clone_state_clear(app->remote);
    app->remote_proj_modal_open = true;
}

void mcode_ui_draw_remote_project_modal(mcode_app *app, cui_ctx *ui) {
    if (!app) return;

    const mcode_remote_clone_state *cs = app->remote ? mcode_remote_clone_state_get(app->remote) : NULL;
    if (cs && cs->done) {
        if (cs->ok) {
            app->remote_proj_err[0] = '\0';
            if (strcmp(cs->worker_id, app->remote_proj_worker_id) == 0) {
                app->remote_proj_modal_open = false;
            }
        } else if (cs->error[0]) {
            if (app->remote_proj_modal_open && strcmp(cs->worker_id, app->remote_proj_worker_id) == 0) {
                snprintf(app->remote_proj_err, sizeof app->remote_proj_err, "%s", cs->error);
            } else {
                app_chrome_notify(app->chrome, ui, cs->error, CUI_TONE_DANGER);
            }
        }
        mcode_remote_clone_state_clear(app->remote);
        cs = mcode_remote_clone_state_get(app->remote);
    }

    const mcode_remote_auth_prompt *ap = app->remote ? mcode_remote_auth_prompt_get(app->remote) : NULL;
    bool was_open = app->remote_proj_modal_open;
    bool cloning = (cs && cs->active && strcmp(cs->worker_id, app->remote_proj_worker_id) == 0);
    bool rem_gh_logging_in = (ap && ap->active && ap->is_github &&
                              strcmp(ap->worker_id, app->remote_proj_worker_id) == 0);

    char title[192];
    snprintf(title, sizeof title, "Add Project on %s###remote-proj-dialog",
             app->remote_proj_worker_name[0] ? app->remote_proj_worker_name : "Remote Machine");

    if (cui_dialog_begin(ui, title, &app->remote_proj_modal_open,
                         &(cui_dialog_opts){
                             .description = "Create a new project, open a folder, clone a URL, or browse GitHub on the remote machine.",
                             .width = 560,
                         })) {
        if (app->remote_proj_modal_open && cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
            app->remote_proj_modal_open = false;
            cui_key_consume(ui, CUI_KEY_ESCAPE);
        }

        const mcode_remote_worker *w = mcode_remote_find_worker(app->remote, app->remote_proj_worker_id);
        bool is_win = (w && strcmp(w->os, "windows") == 0);

        static const char *const mode_labels[4] = {
            "New Project", "Open Folder", "Clone URL", "GitHub"
        };
        static const char *const mode_icons[4] = {
            CUI_ICON_PLUS, CUI_ICON_FOLDER_OPEN, CUI_ICON_DOWNLOAD, CUI_ICON_GIT_BRANCH
        };
        int seg_mode = app->remote_proj_mode;
        if (cui_segmented(ui, "remote-proj-mode", mode_labels, 4, &seg_mode,
                          .icons = mode_icons, .full_width = true)) {
            if (!cloning && seg_mode != app->remote_proj_mode) {
                if (rem_gh_logging_in) {
                    (void)mcode_remote_cancel_github_login(app->remote, app->remote_proj_worker_id);
                }
                if (app->gh_state == MCODE_GH_LOGGING_IN) {
                    mcode_ui_github_cancel_login(app);
                } else if (app->gh_state == MCODE_GH_INSTALLING_CLI) {
                    mcode_ui_github_cancel_install(app);
                }
                app->remote_proj_mode = seg_mode;
                app->remote_proj_err[0] = '\0';
                if (app->remote_proj_mode == REMOTE_PROJ_MODE_GITHUB) {
                    if (app->gh_state == MCODE_GH_IDLE &&
                        !(app->chrome && app->chrome->env_screenshot_mode)) {
                        mcode_ui_github_refresh(app);
                    }
                    app->remote_proj_want_focus = (app->gh_state == MCODE_GH_READY);
                } else {
                    app->remote_proj_want_focus = true;
                }
            }
        }

        if (app->remote_proj_mode == REMOTE_PROJ_MODE_CREATE) {
            int nf = cui_input(ui, "remote-new-proj-name", app->remote_proj_new_name,
                               sizeof app->remote_proj_new_name,
                               .label = "Project name",
                               .placeholder = "e.g. my-app",
                               .width = CUI_FILL);
            remote_focus_last(ui, &app->remote_proj_want_focus);
            if (nf & CUI_CHANGED) app->remote_proj_err[0] = '\0';

            const char *loc_ph = is_win ? "C:\\Users\\you\\.mcode\\projects" : "~/.mcode/projects";
            int lf = cui_input(ui, "remote-new-proj-parent", app->remote_proj_parent,
                               sizeof app->remote_proj_parent,
                               .label = "Location",
                               .placeholder = loc_ph,
                               .width = CUI_FILL);
            if (lf & CUI_CHANGED) app->remote_proj_err[0] = '\0';

            char preview[MCODE_PATH_MAX + MCODE_NAME_MAX + 32];
            remote_join_preview(app->remote_proj_parent, app->remote_proj_new_name,
                                is_win, preview, sizeof preview);
            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                cui_icon(ui, CUI_ICON_FOLDER, 13, CUI_COLOR_TEXT_MUTED);
                cui_text(ui, preview, .font = CUI_FONT_MONO, .size = 11.5f,
                         .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL, .nowrap = true);
            }

            cui_switch(ui, "Initialize Git repository", &app->remote_proj_init_git,
                       .description = "Runs git init so diffs and commits work immediately");

            bool can_create = !mcode_ui_str_is_blank(app->remote_proj_new_name) &&
                              !mcode_ui_str_is_blank(app->remote_proj_parent) &&
                              w != NULL;
            if (((nf | lf) & CUI_SUBMITTED) && can_create) {
                try_create_remote_project(app, w);
            }
        } else if (app->remote_proj_mode == REMOTE_PROJ_MODE_OPEN) {
            const char *placeholder = is_win ? "C:\\Users\\you\\project" : "/home/you/project";
            int fp = cui_input(ui, "remote-proj-path", app->remote_proj_path,
                               sizeof app->remote_proj_path,
                               .label = "Remote folder path",
                               .placeholder = placeholder,
                               .width = CUI_FILL);
            remote_focus_last(ui, &app->remote_proj_want_focus);
            if (fp & CUI_CHANGED) app->remote_proj_err[0] = '\0';

            int fn = cui_input(ui, "remote-proj-name", app->remote_proj_name,
                               sizeof app->remote_proj_name,
                               .label = "Display name (optional)",
                               .placeholder = "Defaults to folder name",
                               .width = CUI_FILL);
            if (fn & CUI_CHANGED) app->remote_proj_err[0] = '\0';

            bool can_add = !mcode_ui_str_is_blank(app->remote_proj_path) && w != NULL;
            if (((fp | fn) & CUI_SUBMITTED) && can_add) {
                try_add_remote_project(app, ui, w);
            }
        } else if (app->remote_proj_mode == REMOTE_PROJ_MODE_CLONE) {
            int uf = cui_input(ui, "remote-clone-url", app->remote_clone_url,
                               sizeof app->remote_clone_url,
                               .label = "Git repository URL",
                               .placeholder = "https://github.com/owner/repo.git",
                               .disabled = cloning,
                               .width = CUI_FILL);
            remote_focus_last(ui, &app->remote_proj_want_focus);
            if (uf & CUI_CHANGED) {
                app->remote_proj_err[0] = '\0';
                if (!app->remote_clone_folder_edited) {
                    mcode_git_repo_name_from_url(app->remote_clone_url, app->remote_clone_folder,
                                                 sizeof app->remote_clone_folder);
                }
            }

            int ff = cui_input(ui, "remote-clone-folder", app->remote_clone_folder,
                               sizeof app->remote_clone_folder,
                               .label = "Folder name",
                               .placeholder = "Derived automatically from URL",
                               .disabled = cloning,
                               .width = CUI_FILL);
            if (ff & CUI_CHANGED) {
                app->remote_clone_folder_edited = (app->remote_clone_folder[0] != '\0');
                app->remote_proj_err[0] = '\0';
            }

            const char *loc_ph = is_win ? "C:\\Users\\you\\.mcode\\projects" : "~/.mcode/projects";
            int lf = cui_input(ui, "remote-clone-parent", app->remote_proj_parent,
                               sizeof app->remote_proj_parent,
                               .label = "Location",
                               .placeholder = loc_ph,
                               .disabled = cloning,
                               .width = CUI_FILL);
            if (lf & CUI_CHANGED) app->remote_proj_err[0] = '\0';

            char preview[MCODE_PATH_MAX + MCODE_NAME_MAX + 32];
            remote_join_preview(app->remote_proj_parent, app->remote_clone_folder,
                                is_win, preview, sizeof preview);
            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                cui_icon(ui, CUI_ICON_FOLDER, 13, CUI_COLOR_TEXT_MUTED);
                cui_text(ui, preview, .font = CUI_FONT_MONO, .size = 11.5f,
                         .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL, .nowrap = true);
            }

            if (cloning && cs) {
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_spinner(ui, 14);
                    cui_text(ui, cs->status[0] ? cs->status : "Cloning repository...",
                             .font = CUI_FONT_MONO, .size = 12,
                             .color = CUI_COLOR_TEXT_SECONDARY, .width = CUI_FILL, .nowrap = true);
                }
            }

            bool can_clone = !cloning &&
                             !mcode_ui_str_is_blank(app->remote_clone_url) &&
                             !mcode_ui_str_is_blank(app->remote_proj_parent) &&
                             !mcode_ui_str_is_blank(app->remote_clone_folder) &&
                             w != NULL;
            if (((uf | ff | lf) & CUI_SUBMITTED) && can_clone) {
                try_clone_remote_project(app, w, app->remote_clone_url, NULL,
                                         app->remote_proj_parent, app->remote_clone_folder);
            }
        } else {
            draw_remote_project_github(app, ui, w, cloning, cs, ap);
        }

        if (app->remote_proj_err[0]) {
            cui_alert(ui, app->remote_proj_err, .tone = CUI_TONE_DANGER);
        }

        cui_dialog_footer(ui) {
            if (cloning) {
                if (cui_button(ui, "Stop Clone", .variant = CUI_BUTTON_DANGER,
                               .icon = CUI_ICON_SQUARE)) {
                    (void)mcode_remote_cancel_clone(app->remote, app->remote_proj_worker_id);
                }
            } else if (app->remote_proj_mode == REMOTE_PROJ_MODE_GITHUB && rem_gh_logging_in) {
                if (cui_button(ui, "Cancel Sign-in", .variant = CUI_BUTTON_OUTLINE)) {
                    (void)mcode_remote_cancel_github_login(app->remote, app->remote_proj_worker_id);
                }
            } else if (app->remote_proj_mode == REMOTE_PROJ_MODE_GITHUB &&
                       app->gh_state == MCODE_GH_LOGGING_IN) {
                if (cui_button(ui, "Cancel Sign-in", .variant = CUI_BUTTON_OUTLINE)) {
                    mcode_ui_github_cancel_login(app);
                }
            } else if (app->remote_proj_mode == REMOTE_PROJ_MODE_GITHUB &&
                       app->gh_state == MCODE_GH_INSTALLING_CLI) {
                if (cui_button(ui, "Cancel Install", .variant = CUI_BUTTON_OUTLINE)) {
                    mcode_ui_github_cancel_install(app);
                }
            } else {
                bool is_close = (app->remote_proj_mode == REMOTE_PROJ_MODE_GITHUB);
                if (cui_button(ui, is_close ? "Close" : "Cancel")) {
                    app->remote_proj_modal_open = false;
                }
            }

            if (app->remote_proj_mode == REMOTE_PROJ_MODE_CREATE) {
                bool dis = mcode_ui_str_is_blank(app->remote_proj_new_name) ||
                           mcode_ui_str_is_blank(app->remote_proj_parent) ||
                           w == NULL;
                if (cui_button(ui, "Create Project",
                               .variant = dis ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                               .icon = CUI_ICON_PLUS, .disabled = dis)) {
                    try_create_remote_project(app, w);
                }
            } else if (app->remote_proj_mode == REMOTE_PROJ_MODE_OPEN) {
                bool dis = mcode_ui_str_is_blank(app->remote_proj_path) || w == NULL;
                if (cui_button(ui, "Add Project",
                               .variant = dis ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                               .icon = CUI_ICON_FOLDER_OPEN, .disabled = dis)) {
                    try_add_remote_project(app, ui, w);
                }
            } else if (app->remote_proj_mode == REMOTE_PROJ_MODE_CLONE) {
                bool dis = mcode_ui_str_is_blank(app->remote_clone_url) ||
                           mcode_ui_str_is_blank(app->remote_proj_parent) ||
                           mcode_ui_str_is_blank(app->remote_clone_folder) ||
                           w == NULL;
                if (cui_button(ui, "Clone Project",
                               .variant = dis ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                               .icon = CUI_ICON_DOWNLOAD,
                               .loading = cloning, .disabled = dis)) {
                    try_clone_remote_project(app, w, app->remote_clone_url, NULL,
                                             app->remote_proj_parent, app->remote_clone_folder);
                }
            }
        }
        cui_dialog_end(ui);
    }

    if (was_open && !app->remote_proj_modal_open) {
        if (cloning) (void)mcode_remote_cancel_clone(app->remote, app->remote_proj_worker_id);
        if (rem_gh_logging_in) (void)mcode_remote_cancel_github_login(app->remote, app->remote_proj_worker_id);
        if (app->gh_proc && app->gh_op == MCODE_GH_OP_LOGIN) mcode_ui_github_cancel_login(app);
        if (app->gh_proc && app->gh_op == MCODE_GH_OP_INSTALL_CLI) mcode_ui_github_cancel_install(app);
    }

    /* Remote interactive sign-in modal (e.g. Antigravity `agy login --no-browser` -> Windows Credential Manager).
     * GitHub device sign-in renders inline inside the remote project dialog when it is open. */
    ap = app->remote ? mcode_remote_auth_prompt_get(app->remote) : NULL;
    if (ap && ap->active && !(ap->is_github && app->remote_proj_modal_open)) {
        bool open = true;
        char atitle[160];
        snprintf(atitle, sizeof atitle, "Sign in to %s on %s",
                 ap->is_github ? "GitHub" : mcode_agent_label(ap->agent),
                 ap->worker_name[0] ? ap->worker_name : "Remote Machine");
        if (cui_dialog_begin(ui, atitle, &open, &(cui_dialog_opts){ .width = 500 })) {
            cui_column(ui, .width = CUI_FILL, .gap = 12) {
                if (ap->waiting_url) {
                    cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
                        cui_spinner(ui, 14.0f);
                        cui_text(ui, "Starting headless sign-in on remote machine...",
                                 .size = 13.0f, .color = CUI_COLOR_TEXT_SECONDARY);
                    }
                } else {
                    cui_muted(ui, "1. Open the sign-in link in your browser and approve your account. The remote CLI saves credentials directly to its OS secure storage.");
                    if (ap->url[0]) {
                        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                            if (cui_button(ui, "Open Sign-in Page", .variant = CUI_BUTTON_PRIMARY,
                                           .size = CUI_SIZE_SM, .icon = CUI_ICON_EXTERNAL_LINK)) {
                                if (!cui_app_open_url(ap->url)) {
                                    app_chrome_notify(app->chrome, ui, "Could not open browser.", CUI_TONE_DANGER);
                                }
                            }
                            if (cui_copy_button(ui, "copy-remote-auth-url", ap->url)) {
                                app_chrome_notify(app->chrome, ui, "Sign-in URL copied.", CUI_TONE_INFO);
                            }
                            cui_spacer(ui);
                        }
                        cui_column(ui, .width = CUI_FILL, .bg = CUI_COLOR_SURFACE_MUTED,
                                   .radius = 8, .pad_x = 10, .pad_y = 8) {
                            cui_text(ui, ap->url, .font = CUI_FONT_MONO, .size = 11.5f, .selectable = true);
                        }
                    }
                    if (ap->needs_code) {
                        int fc = cui_input(ui, "remote-auth-code", app->remote_auth_code,
                                           sizeof app->remote_auth_code,
                                           .label = "2. Paste authorization code",
                                           .placeholder = "Paste code from browser...",
                                           .width = CUI_FILL);
                        bool can_sub = !mcode_ui_str_is_blank(app->remote_auth_code);
                        if (((fc & CUI_SUBMITTED) && can_sub) ||
                            cui_button(ui, "Complete Sign-in", .variant = CUI_BUTTON_PRIMARY,
                                       .size = CUI_SIZE_SM, .disabled = !can_sub)) {
                            if (mcode_remote_submit_login_code(app->remote, ap->worker_id,
                                                               app->remote_auth_code)) {
                                app->remote_auth_code[0] = '\0';
                                app_chrome_notify(app->chrome, ui, "Completing sign-in on remote machine...", CUI_TONE_INFO);
                            }
                        }
                    }
                }
                if (ap->done && !ap->ok && ap->message[0]) {
                    cui_text(ui, ap->message, .size = 12.5f, .color = CUI_COLOR_DANGER);
                }
                cui_row(ui, .width = CUI_FILL, .justify = CUI_JUSTIFY_END) {
                    if (cui_button(ui, "Cancel", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM)) {
                        open = false;
                    }
                }
            }
            cui_dialog_end(ui);
        }
        if (!open) {
            app->remote_auth_code[0] = '\0';
            (void)mcode_remote_cancel_login(app->remote, ap->worker_id);
        }
    }

    /* Remote Claude token modal */
    if (app->remote_claude_modal_open) {
        char ctitle[160];
        snprintf(ctitle, sizeof ctitle, "Set Claude Token on %s",
                 app->remote_claude_worker_name[0] ? app->remote_claude_worker_name : "Remote Machine");
        if (cui_dialog_begin(ui, ctitle, &app->remote_claude_modal_open,
                             &(cui_dialog_opts){ .width = 480 })) {
            cui_column(ui, .width = CUI_FILL, .gap = 12) {
                cui_muted(ui, "Run 'claude setup-token' on this computer and paste your Claude subscription OAuth token below.");
                int ft = cui_input(ui, "remote-claude-token", app->remote_claude_token,
                                   sizeof app->remote_claude_token,
                                   .label = "Claude subscription OAuth token",
                                   .placeholder = "sk-ant-oat01-...",
                                   .password = true,
                                   .autofocus = app->remote_claude_focus,
                                   .width = CUI_FILL);
                app->remote_claude_focus = false;
                bool can_save = !mcode_ui_str_is_blank(app->remote_claude_token);
                cui_row(ui, .width = CUI_FILL, .gap = 8, .justify = CUI_JUSTIFY_END) {
                    if (cui_button(ui, "Cancel", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM)) {
                        app->remote_claude_modal_open = false;
                        app->remote_claude_token[0] = '\0';
                    }
                    if (cui_button(ui, "Save Token", .variant = CUI_BUTTON_PRIMARY,
                                   .size = CUI_SIZE_SM, .disabled = !can_save) ||
                        ((ft & CUI_SUBMITTED) && can_save)) {
                        if (mcode_remote_set_claude_token(app->remote, app->remote_claude_worker_id,
                                                          app->remote_claude_token)) {
                            app->remote_claude_modal_open = false;
                            app->remote_claude_token[0] = '\0';
                        } else {
                            app_chrome_notify(app->chrome, ui, "Remote relay is not connected.", CUI_TONE_DANGER);
                        }
                    }
                }
            }
            cui_dialog_end(ui);
        }
    }
}

void mcode_ui_draw_remote_settings(cui_ctx *ui, void *user) {
    mcode_app *app = (mcode_app *)user;
    if (!app || !app->chrome) return;
    app_chrome *chrome = app->chrome;
    app_settings *s = &chrome->settings;
    bool compact = cui_viewport_size(ui).x < 640.0f;
    bool save_now = false;

    cui_muted(ui, "Connect to remote machines (Windows, Linux, or macOS) through your self-hosted Mcode Relay server.");

    if (cui_switch(ui, "Connect to remote relay", &s->mcode.remote_enabled,
                   .description = "Automatically connect and sync online remote machines in the sidebar")) {
        save_now = true;
    }

    remote_setting_row_begin(ui, "Relay server", compact);
    int f_url = cui_input(ui, "remote-relay-url", s->mcode.remote_relay_url,
                          sizeof s->mcode.remote_relay_url,
                          .placeholder = "92.6.163.21:7420",
                          .width = CUI_FILL);
    cui_box_end(ui);
    if (f_url & CUI_CHANGED) chrome->settings_dirty = true;
    if (chrome->settings_dirty && (f_url & (CUI_SUBMITTED | CUI_BLURRED))) save_now = true;

    remote_setting_row_begin(ui, "Auth key", compact);
    int f_key = cui_input(ui, "remote-relay-key", s->mcode.remote_relay_key,
                          sizeof s->mcode.remote_relay_key,
                          .placeholder = "mcr_...",
                          .password = true,
                          .width = CUI_FILL);
    cui_box_end(ui);
    if (f_key & CUI_CHANGED) chrome->settings_dirty = true;
    if (chrome->settings_dirty && (f_key & (CUI_SUBMITTED | CUI_BLURRED))) save_now = true;

    if (save_now) {
        (void)app_settings_save(s, chrome->cli.settings_path);
        chrome->settings_dirty = false;
        mcode_remote_configure(app->remote, s->mcode.remote_enabled,
                               s->mcode.remote_relay_url, s->mcode.remote_relay_key);
    }

    /* Live connection status + reconnect button */
    char rem_err[192] = "";
    mcode_remote_status st = mcode_remote_get_status(app->remote, rem_err, sizeof rem_err);
    const char *st_label = "Disabled";
    cui_tone st_tone = CUI_TONE_NEUTRAL;
    if (st == MCODE_REMOTE_CONNECTED) {
        st_label = "Connected";
        st_tone = CUI_TONE_SUCCESS;
    } else if (st == MCODE_REMOTE_CONNECTING) {
        st_label = "Connecting...";
        st_tone = CUI_TONE_WARNING;
    } else if (st == MCODE_REMOTE_ERROR) {
        st_label = "Connection error";
        st_tone = CUI_TONE_DANGER;
    }

    cui_row(ui, .width = CUI_FILL, .gap = 10, .align = CUI_ALIGN_CENTER, .wrap = true) {
        cui_badge(ui, st_label, .tone = st_tone, .size = CUI_SIZE_SM);
        if (rem_err[0]) {
            cui_text(ui, rem_err, .size = 12.5f, .color = CUI_COLOR_DANGER, .width = CUI_FILL);
        } else {
            cui_spacer(ui);
        }
        if (s->mcode.remote_enabled && s->mcode.remote_relay_url[0] && s->mcode.remote_relay_key[0]) {
            if (cui_button(ui, "Reconnect", .variant = CUI_BUTTON_SECONDARY,
                           .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW)) {
                (void)app_settings_save(s, chrome->cli.settings_path);
                chrome->settings_dirty = false;
                mcode_remote_configure(app->remote, s->mcode.remote_enabled,
                                       s->mcode.remote_relay_url, s->mcode.remote_relay_key);
                mcode_remote_reconnect(app->remote);
            }
        }
    }

    cui_separator(ui);
    cui_text(ui, "Connected Machines", .font = CUI_FONT_MEDIUM);

    int wcount = mcode_remote_worker_count(app->remote);
    if (wcount == 0) {
        cui_column(ui, .width = CUI_FILL, .bg = CUI_COLOR_SURFACE_MUTED,
                   .radius = 8, .pad = 12, .gap = 4) {
            cui_text(ui, st == MCODE_REMOTE_CONNECTED
                         ? "No remote machines online yet"
                         : "Enable remote relay to see connected machines",
                     .font = CUI_FONT_MEDIUM, .size = 13.0f);
            cui_muted(ui, "Start mcode --serve on your Windows or Linux computer using the command below.");
        }
    } else {
        cui_column(ui, .width = CUI_FILL, .gap = 8) {
            for (int i = 0; i < wcount; ++i) {
                const mcode_remote_worker *w = mcode_remote_worker_at(app->remote, i);
                if (!w) continue;
                cui_push_id(ui, w->id);
                char wid_copy[MCODE_ID_MAX];
                char wname_copy[96];
                snprintf(wid_copy, sizeof wid_copy, "%s", w->id);
                snprintf(wname_copy, sizeof wname_copy, "%s", w->name);

                cui_column(ui, .width = CUI_FILL, .bg = CUI_COLOR_SURFACE_MUTED,
                           .radius = 8, .pad_x = 12, .pad_y = 10, .gap = 8) {
                    /* Worker header row */
                    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                        cui_box(ui, .width = CUI_PX(8), .height = CUI_PX(8), .radius = 4.0f,
                                .bg = CUI_COLOR_SUCCESS) {}
                        cui_icon(ui, CUI_ICON_MONITOR, 15.0f, CUI_COLOR_TEXT_SECONDARY);
                        cui_text(ui, w->name, .font = CUI_FONT_MEDIUM, .size = 13.5f);
                        if (w->os[0]) {
                            cui_badge(ui, w->os, .tone = CUI_TONE_NEUTRAL, .size = CUI_SIZE_SM);
                        }
                        cui_spacer(ui);
                        if (cui_icon_button(ui, CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM,
                                            .variant = CUI_BUTTON_GHOST,
                                            .tooltip = "Check CLI versions, updates & auth status")) {
                            (void)mcode_remote_check_cli_updates(app->remote, wid_copy);
                        }
                        if (cui_button(ui, "Add Project", .variant = CUI_BUTTON_SECONDARY,
                                       .size = CUI_SIZE_SM, .icon = CUI_ICON_PLUS)) {
                            mcode_ui_open_remote_project_modal(app, wid_copy);
                        }
                    }

                    cui_separator(ui);

                    /* Per-provider CLI installation, update & auth status rows */
                    static const app_agent_kind k_order[APP_AGENT_COUNT] = {
                        APP_AGENT_CODEX, APP_AGENT_CLAUDE, APP_AGENT_AGY
                    };
                    for (int oi = 0; oi < APP_AGENT_COUNT; ++oi) {
                        app_agent_kind ag = k_order[oi];
                        bool installed = w->clis[ag];
                        bool installing = w->cli_installing[ag];
                        bool updating = w->cli_updating[ag];
                        bool upd_avail = w->cli_update_available[ag];
                        int8_t auth = w->cli_auth[ag];

                        cui_push_id_int(ui, (int)ag);
                        cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                            mcode_ui_draw_provider_icon(app, ui, ag, 14.0f, CUI_COLOR_TEXT_SECONDARY);
                            cui_text(ui, mcode_agent_label(ag), .font = CUI_FONT_MEDIUM,
                                     .size = 12.5f, .width = CUI_PX(108), .nowrap = true);
                            if (installing) {
                                cui_badge(ui, "Installing...", .tone = CUI_TONE_WARNING, .size = CUI_SIZE_SM);
                            } else if (updating) {
                                cui_badge(ui, "Updating...", .tone = CUI_TONE_WARNING, .size = CUI_SIZE_SM);
                            } else if (installed) {
                                char ver_lbl[48];
                                if (w->cli_version[ag][0]) {
                                    snprintf(ver_lbl, sizeof ver_lbl, "v%s", w->cli_version[ag]);
                                } else {
                                    snprintf(ver_lbl, sizeof ver_lbl, "Installed");
                                }
                                cui_badge(ui, ver_lbl, .tone = CUI_TONE_SUCCESS, .size = CUI_SIZE_SM);
                                if (upd_avail) {
                                    char upd_lbl[48];
                                    if (w->cli_latest[ag][0]) {
                                        snprintf(upd_lbl, sizeof upd_lbl, "Update v%s", w->cli_latest[ag]);
                                    } else {
                                        snprintf(upd_lbl, sizeof upd_lbl, "Update available");
                                    }
                                    cui_badge(ui, upd_lbl, .tone = CUI_TONE_WARNING, .size = CUI_SIZE_SM);
                                }
                                if (auth == 1) {
                                    cui_badge(ui, "Signed in", .tone = CUI_TONE_INFO, .size = CUI_SIZE_SM);
                                } else if (auth == 0) {
                                    cui_badge(ui, "Not signed in", .tone = CUI_TONE_WARNING, .size = CUI_SIZE_SM);
                                }
                            } else {
                                cui_badge(ui, "Not installed", .tone = CUI_TONE_NEUTRAL, .size = CUI_SIZE_SM);
                            }
                            cui_spacer(ui);

                            if (!installed || installing) {
                                if (cui_button(ui, installing ? "Installing" : "Install",
                                               .variant = CUI_BUTTON_SECONDARY,
                                               .size = CUI_SIZE_SM,
                                               .icon = CUI_ICON_DOWNLOAD,
                                               .loading = installing,
                                               .disabled = installing)) {
                                    if (!mcode_remote_install_cli(app->remote, wid_copy, ag)) {
                                        app_chrome_notify(chrome, ui, "Relay is not connected.", CUI_TONE_DANGER);
                                    }
                                }
                            } else {
                                if (updating || upd_avail) {
                                    char utip[96] = "Update CLI on remote machine";
                                    if (w->cli_latest[ag][0]) {
                                        snprintf(utip, sizeof utip, "Update %s to v%s on %s",
                                                 mcode_agent_label(ag), w->cli_latest[ag], wname_copy);
                                    }
                                    if (cui_button(ui, updating ? "Updating" : "Update",
                                                   .variant = CUI_BUTTON_PRIMARY,
                                                   .size = CUI_SIZE_SM,
                                                   .icon = CUI_ICON_ARROW_UP,
                                                   .loading = updating,
                                                   .disabled = updating,
                                                   .tooltip = utip)) {
                                        if (!mcode_remote_update_cli(app->remote, wid_copy, ag)) {
                                            app_chrome_notify(chrome, ui, "Relay is not connected.", CUI_TONE_DANGER);
                                        }
                                    }
                                }
                                if (ag == APP_AGENT_CODEX) {
                                    if (cui_button(ui, "Sync auth.json",
                                                   .variant = CUI_BUTTON_SECONDARY,
                                                   .size = CUI_SIZE_SM,
                                                   .icon = CUI_ICON_UPLOAD,
                                                   .tooltip = "Copy this computer's ~/.codex/auth.json to the remote machine")) {
                                        char serr[192] = "";
                                        if (!mcode_remote_sync_codex_auth(app->remote, wid_copy, NULL,
                                                                          serr, sizeof serr)) {
                                            app_chrome_notify(chrome, ui,
                                                              serr[0] ? serr : "Could not sync Codex auth.json.",
                                                              CUI_TONE_DANGER);
                                        }
                                    }
                                } else if (ag == APP_AGENT_AGY) {
                                    if (cui_button(ui, "Sync Auth",
                                                   .variant = CUI_BUTTON_SECONDARY,
                                                   .size = CUI_SIZE_SM,
                                                   .icon = CUI_ICON_UPLOAD,
                                                   .tooltip = "Copy this computer's Antigravity keyring credential to the remote machine's OS secure storage")) {
                                        char aerr[192] = "";
                                        if (!mcode_remote_sync_agy_auth(app->remote, wid_copy, NULL,
                                                                        aerr, sizeof aerr)) {
                                            app_chrome_notify(chrome, ui,
                                                              aerr[0] ? aerr : "Could not sync Antigravity auth.",
                                                              CUI_TONE_DANGER);
                                        }
                                    }
                                    if (cui_button(ui, "Sign in",
                                                   .variant = CUI_BUTTON_GHOST,
                                                   .size = CUI_SIZE_SM,
                                                   .icon = CUI_ICON_LOG_IN,
                                                   .tooltip = "Sign in to Antigravity via browser on the remote machine")) {
                                        app->remote_auth_code[0] = '\0';
                                        if (!mcode_remote_start_login(app->remote, wid_copy, APP_AGENT_AGY)) {
                                            app_chrome_notify(chrome, ui, "Relay is not connected.", CUI_TONE_DANGER);
                                        }
                                    }
                                } else if (ag == APP_AGENT_CLAUDE) {
                                    if (cui_button(ui, auth == 1 ? "Update Token" : "Set Token",
                                                   .variant = CUI_BUTTON_SECONDARY,
                                                   .size = CUI_SIZE_SM,
                                                   .icon = CUI_ICON_LOCK,
                                                   .tooltip = "Save a Claude subscription token ('claude setup-token') on the remote machine")) {
                                        snprintf(app->remote_claude_worker_id, sizeof app->remote_claude_worker_id,
                                                 "%s", wid_copy);
                                        snprintf(app->remote_claude_worker_name, sizeof app->remote_claude_worker_name,
                                                 "%s", wname_copy);
                                        app->remote_claude_token[0] = '\0';
                                        app->remote_claude_focus = true;
                                        app->remote_claude_modal_open = true;
                                    }
                                }
                            }
                        }
                        cui_pop_id(ui);
                    }
                }
                cui_pop_id(ui);
            }
        }
    }

    cui_separator(ui);
    cui_text(ui, "Setup Commands", .font = CUI_FONT_MEDIUM);

    const char *install_cmd =
        "curl -fsSL https://raw.githubusercontent.com/mzgs/Mcode/main/install-relay.sh | sudo sh";
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_muted(ui, "1. Install relay server on your VPS (Linux):");
        cui_spacer(ui);
        if (cui_copy_button(ui, "copy-relay-install", install_cmd)) {
            app_chrome_notify(chrome, ui, "Relay install command copied.", CUI_TONE_INFO);
        }
    }
    cui_column(ui, .width = CUI_FILL, .bg = CUI_COLOR_SURFACE_MUTED,
               .radius = 8, .pad_x = 10, .pad_y = 8) {
        cui_text(ui, install_cmd, .font = CUI_FONT_MONO, .size = 12.0f, .selectable = true);
    }

    char win_cmd[640];
    char win_cmd_display[640];
    char unix_cmd[640];
    char unix_cmd_display[640];
    const char *disp_url = s->mcode.remote_relay_url[0] ? s->mcode.remote_relay_url : "<vps-ip>:7420";
    const char *disp_key = s->mcode.remote_relay_key[0] ? s->mcode.remote_relay_key : "<auth-key>";
    const char *masked_key = s->mcode.remote_relay_key[0] ? "mcr_••••••••••••" : "<auth-key>";
    snprintf(win_cmd, sizeof win_cmd,
             "& ([scriptblock]::Create((irm https://raw.githubusercontent.com/mzgs/Mcode/main/install-worker.ps1))) -Relay %s -Key %s -Name win-pc",
             disp_url, disp_key);
    snprintf(win_cmd_display, sizeof win_cmd_display,
             "& ([scriptblock]::Create((irm https://raw.githubusercontent.com/mzgs/Mcode/main/install-worker.ps1))) -Relay %s -Key %s -Name win-pc",
             disp_url, masked_key);
    snprintf(unix_cmd, sizeof unix_cmd,
             "curl -fsSL https://raw.githubusercontent.com/mzgs/Mcode/main/install-worker.sh | sh -s -- --relay %s --key %s --name dev-box",
             disp_url, disp_key);
    snprintf(unix_cmd_display, sizeof unix_cmd_display,
             "curl -fsSL https://raw.githubusercontent.com/mzgs/Mcode/main/install-worker.sh | sh -s -- --relay %s --key %s --name dev-box",
             disp_url, masked_key);

    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_muted(ui, "2. Auto-install & start worker on Windows (PowerShell):");
        cui_spacer(ui);
        if (cui_copy_button(ui, "copy-worker-win", win_cmd)) {
            app_chrome_notify(chrome, ui, "Windows worker command copied (includes auth key).", CUI_TONE_INFO);
        }
    }
    cui_column(ui, .width = CUI_FILL, .bg = CUI_COLOR_SURFACE_MUTED,
               .radius = 8, .pad_x = 10, .pad_y = 8) {
        cui_text(ui, win_cmd_display, .font = CUI_FONT_MONO, .size = 11.5f, .selectable = true);
    }

    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_muted(ui, "3. Auto-install & start worker on macOS / Linux:");
        cui_spacer(ui);
        if (cui_copy_button(ui, "copy-worker-unix", unix_cmd)) {
            app_chrome_notify(chrome, ui, "macOS/Linux worker command copied (includes auth key).", CUI_TONE_INFO);
        }
    }
    cui_column(ui, .width = CUI_FILL, .bg = CUI_COLOR_SURFACE_MUTED,
               .radius = 8, .pad_x = 10, .pad_y = 8) {
        cui_text(ui, unix_cmd_display, .font = CUI_FONT_MONO, .size = 11.5f, .selectable = true);
    }
}
