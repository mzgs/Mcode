#include "mcode_ui_internal.h"
#include <stdio.h>
#include <string.h>

static void remote_setting_row_begin(cui_ctx *ui, const char *label, bool compact) {
    cui_box_begin(ui, &(cui_box){
        .dir = compact ? CUI_COLUMN : CUI_ROW,
        .gap = compact ? 6 : 16,
        .align = compact ? CUI_ALIGN_STRETCH : CUI_ALIGN_CENTER,
    });
    cui_text(ui, label, .font = CUI_FONT_MEDIUM, .width = compact ? CUI_FILL : CUI_PX(148));
}

void mcode_ui_open_remote_project_modal(mcode_app *app, const char *worker_id) {
    if (!app || !worker_id || !worker_id[0]) return;
    const mcode_remote_worker *w = mcode_remote_find_worker(app->remote, worker_id);
    if (!w) return;
    snprintf(app->remote_proj_worker_id, sizeof app->remote_proj_worker_id, "%s", w->id);
    snprintf(app->remote_proj_worker_name, sizeof app->remote_proj_worker_name, "%s", w->name);
    app->remote_proj_path[0] = '\0';
    app->remote_proj_name[0] = '\0';
    app->remote_proj_focus_path = true;
    app->remote_proj_modal_open = true;
}

void mcode_ui_draw_remote_project_modal(mcode_app *app, cui_ctx *ui) {
    if (!app || !app->remote_proj_modal_open) return;

    char title[160];
    snprintf(title, sizeof title, "Add Project on %s",
             app->remote_proj_worker_name[0] ? app->remote_proj_worker_name : "Remote Machine");

    if (cui_dialog_begin(ui, title, &app->remote_proj_modal_open,
                         &(cui_dialog_opts){ .width = 480 })) {
        const mcode_remote_worker *w = mcode_remote_find_worker(app->remote, app->remote_proj_worker_id);
        const char *placeholder = (w && strcmp(w->os, "windows") == 0)
            ? "C:\\Users\\you\\project"
            : "/home/you/project";

        cui_column(ui, .width = CUI_FILL, .gap = 12) {
            cui_muted(ui, "Enter the folder path on the remote machine.");

            int fp = cui_input(ui, "remote-proj-path", app->remote_proj_path,
                               sizeof app->remote_proj_path,
                               .label = "Remote folder path",
                               .placeholder = placeholder,
                               .autofocus = app->remote_proj_focus_path,
                               .width = CUI_FILL);
            app->remote_proj_focus_path = false;

            int fn = cui_input(ui, "remote-proj-name", app->remote_proj_name,
                               sizeof app->remote_proj_name,
                               .label = "Display name (optional)",
                               .placeholder = "Defaults to folder name",
                               .width = CUI_FILL);

            bool submit = ((fp | fn) & CUI_SUBMITTED) != 0;
            bool can_add = !mcode_ui_str_is_blank(app->remote_proj_path) && w != NULL;

            cui_row(ui, .width = CUI_FILL, .gap = 8, .justify = CUI_JUSTIFY_END) {
                if (cui_button(ui, "Cancel", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM)) {
                    app->remote_proj_modal_open = false;
                }
                if (cui_button(ui, "Add Project", .variant = CUI_BUTTON_PRIMARY,
                               .size = CUI_SIZE_SM, .disabled = !can_add) ||
                    (submit && can_add)) {
                    if (mcode_remote_add_project(app->remote, app->remote_proj_worker_id,
                                                 app->remote_proj_path, app->remote_proj_name)) {
                        app->remote_proj_modal_open = false;
                        app_chrome_notify(app->chrome, ui, "Added remote project.", CUI_TONE_SUCCESS);
                    } else {
                        app_chrome_notify(app->chrome, ui, "Relay is not connected.", CUI_TONE_DANGER);
                    }
                }
            }
        }
        cui_dialog_end(ui);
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
                cui_row(ui, .width = CUI_FILL, .bg = CUI_COLOR_SURFACE_MUTED,
                        .radius = 8, .pad_x = 12, .pad_y = 10, .gap = 10,
                        .align = CUI_ALIGN_CENTER) {
                    cui_box(ui, .width = CUI_PX(8), .height = CUI_PX(8), .radius = 4.0f,
                            .bg = CUI_COLOR_SUCCESS) {}
                    cui_icon(ui, CUI_ICON_MONITOR, 15.0f, CUI_COLOR_TEXT_SECONDARY);
                    cui_column(ui, .width = CUI_FILL, .gap = 2) {
                        cui_row(ui, .gap = 6, .align = CUI_ALIGN_CENTER) {
                            cui_text(ui, w->name, .font = CUI_FONT_MEDIUM, .size = 13.5f);
                            if (w->os[0]) {
                                cui_badge(ui, w->os, .tone = CUI_TONE_NEUTRAL, .size = CUI_SIZE_SM);
                            }
                        }
                        char clis_buf[128] = "";
                        size_t pos = 0;
                        for (int ci = 0; ci < APP_AGENT_COUNT; ++ci) {
                            if (!w->clis[ci]) continue;
                            pos += (size_t)snprintf(clis_buf + pos, sizeof clis_buf - pos, "%s%s",
                                                    pos ? ", " : "CLIs: ",
                                                    mcode_agent_short_label((app_agent_kind)ci));
                        }
                        cui_muted(ui, clis_buf[0] ? clis_buf : "Connected");
                    }
                    if (cui_button(ui, "Add Project", .variant = CUI_BUTTON_SECONDARY,
                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_PLUS)) {
                        mcode_ui_open_remote_project_modal(app, w->id);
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
