#include "mcode_ui_internal.h"
#include "mcode_ios.h"
#include "platform.h"

#include <ctype.h>
#include <cui/cui_app.h>
#include <cui/cui_render.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

struct mcode_ios_ui {
    mcode_ios_mgr *mgr;
    mcode_ios_snapshot snap;
    uint64_t seen_status_seq;
    uint64_t seen_run_seq;
    uint64_t seen_fallback_seq;

    cui_texture tex;
    cui_texture retired_tex;
    uint64_t retired_frame;
    uint64_t tex_gen;
    int tex_w;
    int tex_h;
    unsigned char *last_rgba;

    bool wakeup_bound;
    bool file_drag_over;

    /* Interactive touch / drag / virtual wheel-scroll state */
    bool dragging;
    cui_vec2 drag_start_pt;
    cui_vec2 drag_cur_pt;
    float last_sent_nx;
    float last_sent_ny;
    bool wheel_touch_active;
    cui_vec2 wheel_pt;
    float wheel_nx;
    float wheel_ny;
    double wheel_last_at;

    /* Live simulator log drawer state */
    bool log_open;
    float log_split_ratio;
    int log_min_level; /* 0=D, 1=I, 2=W, 3=E, 4=F */
    char log_filter[128];
    int log_scroll_frames;
    mcode_ios_log_entry *log_cache;
    int log_cache_count;
    uint64_t log_cache_gen;
    bool test_override;

    /* Open URL / Deep Link dialog */
    bool url_dialog_open;
    bool url_want_focus;
    char url_buf[512];

    /* Pending app run while discovering / booting simulator */
    bool pending_run;
    bool pending_run_booted;
    bool pending_run_force_rebuild;
    bool suppress_boot_toast;
    int pending_run_kind;
    char pending_run_workdir[MCODE_PATH_MAX];
    double pending_run_started_at;
    uint64_t pending_run_wait_gen;
};

static bool ios_pt_in_rect(cui_rect r, cui_vec2 p) {
    return r.w > 0.0f && r.h > 0.0f &&
           p.x >= r.x && p.x <= r.x + r.w &&
           p.y >= r.y && p.y <= r.y + r.h;
}

static cui_color ios_hover_bg(cui_ctx *ui, float alpha) {
    return cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), alpha);
}

static cui_color ios_log_level_color(cui_ctx *ui, char lv) {
    switch (lv) {
    case 'F':
    case 'E': return cui_color_of(ui, CUI_COLOR_DANGER);
    case 'W': return cui_color_of(ui, CUI_COLOR_WARNING);
    case 'I': return cui_color_of(ui, CUI_COLOR_INFO);
    default:  return cui_color_of(ui, CUI_COLOR_TEXT_MUTED);
    }
}

static int ios_log_level_rank(char lv) {
    switch (lv) {
    case 'D': return 0;
    case 'I': return 1;
    case 'W': return 2;
    case 'E': return 3;
    case 'F': return 4;
    default:  return 1;
    }
}

static bool ios_draw_ctrl_icon_btn(cui_ctx *ui, const char *id, const char *icon,
                                   float size, float icon_sz, bool active, bool disabled,
                                   bool danger, bool hover_blocked, const char *tooltip) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_vec2 mp = cui_mouse_pos(ui);
    cui_id cid = cui_make_id(ui, id);
    bool hov = !disabled && !hover_blocked && ios_pt_in_rect(cui_get_rect(ui, cid), mp);

    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    cui_color ic_col = disabled
        ? cui_alpha(fg, dark ? 0.25f : 0.28f)
        : (danger ? cui_color_of(ui, CUI_COLOR_DANGER)
                  : (active ? cui_color_of(ui, CUI_COLOR_ACCENT)
                            : (hov ? fg : cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY))));
    cui_color bg = active
        ? cui_alpha(cui_color_of(ui, CUI_COLOR_ACCENT), dark ? 0.20f : 0.14f)
        : (hov ? (danger ? cui_mix(mcode_ui_chrome_bg(ui), cui_color_of(ui, CUI_COLOR_DANGER),
                                   dark ? 0.20f : 0.12f)
                         : ios_hover_bg(ui, dark ? 0.11f : 0.07f))
               : CUI_RGBA(0x00000001u));

    cui_push_disabled(ui, disabled);
    bool clk = cui_card_begin(ui, &(cui_card_opts){
        .id = id,
        .width = CUI_PX(size),
        .height = CUI_PX(size),
        .pad = 1,
        .hoverable = !disabled,
        .border = -1.0f,
        .radius = 5.0f,
        .bg = bg,
    });
    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        if (!icon) {
            cui_spinner(ui, icon_sz);
        } else {
            cui_icon(ui, icon, icon_sz, ic_col);
        }
    }
    cui_card_end(ui);
    cui_pop_disabled(ui);
    if (tooltip && !hover_blocked) cui_tooltip(ui, tooltip);
    return !disabled && !hover_blocked && clk;
}

static mcode_ios_ui *ensure_ios_ui(mcode_app *app) {
    if (!app) return NULL;
    if (!app->ios_ui) {
        mcode_ios_ui *iu = (mcode_ios_ui *)calloc(1, sizeof *iu);
        if (!iu) return NULL;
        iu->log_split_ratio = 0.58f;
        iu->mgr = mcode_ios_create();
        if (!iu->mgr) {
            free(iu);
            return NULL;
        }
        if (cui_app_ui(NULL)) {
            mcode_ios_set_wakeup(iu->mgr, cui_app_native_window(NULL), cui_app_backend(NULL));
            iu->wakeup_bound = true;
        }
        app->ios_ui = iu;
    }
    return app->ios_ui;
}

static void ios_retire_texture(mcode_ios_ui *iu, cui_ctx *ui, cui_texture tex) {
    if (!iu || !tex) return;
    if (iu->retired_tex && ui) {
        cui_image_destroy(ui, iu->retired_tex);
        iu->retired_tex = 0;
    }
    iu->retired_tex = tex;
    iu->retired_frame = ui ? cui_frame_count(ui) : 0;
}

static const mcode_ios_device *ios_find_selected(const mcode_ios_snapshot *snap) {
    if (!snap || !snap->selected_udid[0]) return NULL;
    for (int i = 0; i < snap->device_count; ++i) {
        if (strcmp(snap->devices[i].udid, snap->selected_udid) == 0) return &snap->devices[i];
    }
    return NULL;
}

static bool attach_ios_screenshot_to_chat(mcode_app *app, cui_ctx *ui, mcode_ios_ui *iu) {
    if (!app || !iu || !iu->last_rgba || iu->tex_w <= 0 || iu->tex_h <= 0) return false;

    char base_dir[MCODE_PATH_MAX] = "";
    char img_dir[MCODE_PATH_MAX] = "";
    if (app->chrome && app_settings_dir(base_dir, sizeof base_dir,
                                        app->chrome->cli.settings_path, true) && base_dir[0]) {
        snprintf(img_dir, sizeof img_dir, "%s/pasted_images", base_dir);
    } else {
        snprintf(img_dir, sizeof img_dir, "pasted_images");
    }
#ifdef _WIN32
    (void)_mkdir(img_dir);
#else
    (void)mkdir(img_dir, 0755);
#endif

    char id[MCODE_ID_MAX];
    mcode_gen_id(id, sizeof id, "ios");
    char path[MCODE_PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/%s.png", img_dir, id);
    if (n <= 0 || (size_t)n >= sizeof path) return false;

    if (!cui_write_png(path, iu->last_rgba, iu->tex_w, iu->tex_h, iu->tex_w * 4)) {
        if (ui) app_chrome_notify(app->chrome, ui, "Could not save iOS Simulator screenshot.", CUI_TONE_DANGER);
        return false;
    }

    mcode_thread *thread = mcode_store_selected_thread(&app->store);
    if (thread) {
        bool was_img = false;
        if (mcode_ui_attach_composer_path(app, ui, thread, path, &was_img)) {
            if (ui) app_chrome_notify(app->chrome, ui, "iOS Simulator screenshot attached to chat.", CUI_TONE_SUCCESS);
            return true;
        }
    }
    if (ui) app_chrome_notify(app->chrome, ui, "Saved iOS Simulator screenshot.", CUI_TONE_INFO);
    return true;
}

typedef struct {
    cui_texture tex;
    int tex_w;
    int tex_h;
    bool focused;
    bool paused;
    bool drag_over;
    bool dragging;
    cui_vec2 drag_cur;
    bool dark;
} ios_viewport_paint;

static bool ios_compute_screen_rect(cui_rect rect, int tex_w, int tex_h, cui_rect *out_dst) {
    if (tex_w <= 0 || tex_h <= 0) return false;
    float pad = 10.0f;
    float avail_w = rect.w - pad * 2.0f;
    float avail_h = rect.h - pad * 2.0f;
    if (avail_w < 32.0f || avail_h < 32.0f) return false;

    float aspect = (float)tex_w / (float)tex_h;
    float dw = avail_w;
    float dh = dw / aspect;
    if (dh > avail_h) {
        dh = avail_h;
        dw = dh * aspect;
    }
    if (out_dst) {
        *out_dst = (cui_rect){
            rect.x + (rect.w - dw) * 0.5f,
            rect.y + (rect.h - dh) * 0.5f,
            dw,
            dh,
        };
    }
    return true;
}

static void paint_ios_viewport(cui_ctx *ui, cui_rect rect, void *user) {
    const ios_viewport_paint *p = (const ios_viewport_paint *)user;
    if (!p || !p->tex || p->tex_w <= 0 || p->tex_h <= 0) return;

    cui_rect dst = { 0 };
    if (!ios_compute_screen_rect(rect, p->tex_w, p->tex_h, &dst)) return;
    float rad = fminf(dst.w * 0.08f, 22.0f);

    cui_color bezel = (p->drag_over || p->focused)
        ? cui_alpha(cui_color_of(ui, CUI_COLOR_ACCENT), p->drag_over ? 0.85f : 0.45f)
        : cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), p->dark ? 0.14f : 0.12f);
    cui_draw_rect(ui, (cui_rect){ dst.x - 2.0f, dst.y - 2.0f, dst.w + 4.0f, dst.h + 4.0f },
                  CUI_CORNERS(rad + 2.0f), bezel);
    cui_draw_image(ui, p->tex, dst, (cui_rect){ 0.0f, 0.0f, 1.0f, 1.0f },
                   CUI_CORNERS(rad), (cui_color){ 255, 255, 255, 255 });

    if (!p->drag_over && p->dragging) {
        cui_color acc = cui_color_of(ui, CUI_COLOR_ACCENT);
        cui_draw_circle(ui, p->drag_cur, 7.5f, cui_alpha(acc, 0.24f));
        cui_draw_circle(ui, p->drag_cur, 3.5f, cui_alpha(acc, 0.72f));
    }

    if (p->paused) {
        cui_draw_rect(ui, dst, CUI_CORNERS(rad), cui_alpha((cui_color){ 0, 0, 0, 255 }, 0.35f));
        const char *plbl = "Paused";
        cui_text_metrics pm = cui_measure_text(ui, CUI_FONT_MEDIUM, 12.0f, plbl, -1);
        float bw = pm.width + 20.0f;
        float bh = pm.height + 10.0f;
        cui_rect pill = {
            dst.x + (dst.w - bw) * 0.5f,
            dst.y + (dst.h - bh) * 0.5f,
            bw, bh
        };
        cui_draw_rect(ui, pill, CUI_CORNERS(bh * 0.5f), (cui_color){ 18, 20, 24, 220 });
        cui_draw_text(ui, CUI_FONT_MEDIUM, 12.0f,
                      (cui_vec2){ pill.x + 10.0f, pill.y + 5.0f },
                      (cui_color){ 245, 247, 250, 255 }, plbl, -1);
    }

    if (p->drag_over) {
        cui_color acc = cui_color_of(ui, CUI_COLOR_ACCENT);
        cui_draw_rect_border(ui, dst, CUI_CORNERS(rad), CUI_TRANSPARENT,
                             cui_alpha(acc, 0.9f), 2.0f);
    }
}

static void handle_ios_viewport_input(mcode_ios_ui *iu, cui_ctx *ui,
                                      const cui_canvas_state *cs, cui_rect screen_r,
                                      bool hover_blocked) {
    if (!iu || !iu->mgr || !cs) return;
    bool interactive = iu->snap.connected && iu->snap.has_hid && !iu->snap.paused &&
                       !cs->covered && !hover_blocked && !iu->file_drag_over;
    cui_vec2 mp = cui_mouse_pos(ui);

    if (interactive && cs->hovered && ios_pt_in_rect(screen_r, mp)) {
        cui_set_cursor(ui, CUI_CURSOR_HAND);
    }

    /* Release virtual wheel-scroll finger when idle or interrupted */
    if (iu->wheel_touch_active &&
        (!interactive || iu->dragging || (cui_time(ui) - iu->wheel_last_at) >= 0.09)) {
        mcode_ios_touch_up(iu->mgr, iu->wheel_nx, iu->wheel_ny);
        iu->wheel_touch_active = false;
    }

    if (interactive && cs->hovered && cui_mouse_clicked(ui, CUI_MOUSE_LEFT) &&
        ios_pt_in_rect(screen_r, mp)) {
        if (iu->wheel_touch_active) {
            mcode_ios_touch_up(iu->mgr, iu->wheel_nx, iu->wheel_ny);
            iu->wheel_touch_active = false;
        }
        float nx = 0.5f, ny = 0.5f;
        mcode_ios_map_point(screen_r.x, screen_r.y, screen_r.w, screen_r.h, mp.x, mp.y, &nx, &ny);
        iu->dragging = true;
        iu->drag_start_pt = mp;
        iu->drag_cur_pt = mp;
        iu->last_sent_nx = nx;
        iu->last_sent_ny = ny;
        mcode_ios_touch_down(iu->mgr, nx, ny);
        cui_set_focus(ui, cs->id);
        cui_request_redraw(ui);
    }

    if (iu->dragging) {
        cui_vec2 clamped = mp;
        if (clamped.x < screen_r.x) clamped.x = screen_r.x;
        if (clamped.x > screen_r.x + screen_r.w) clamped.x = screen_r.x + screen_r.w;
        if (clamped.y < screen_r.y) clamped.y = screen_r.y;
        if (clamped.y > screen_r.y + screen_r.h) clamped.y = screen_r.y + screen_r.h;
        iu->drag_cur_pt = clamped;

        float nx = iu->last_sent_nx, ny = iu->last_sent_ny;
        mcode_ios_map_point(screen_r.x, screen_r.y, screen_r.w, screen_r.h,
                            clamped.x, clamped.y, &nx, &ny);
        if (interactive && (fabsf(nx - iu->last_sent_nx) > 0.0005f ||
                            fabsf(ny - iu->last_sent_ny) > 0.0005f)) {
            iu->last_sent_nx = nx;
            iu->last_sent_ny = ny;
            mcode_ios_touch_move(iu->mgr, nx, ny);
            cui_request_redraw(ui);
        }

        if (!cui_mouse_down(ui, CUI_MOUSE_LEFT) || !interactive) {
            mcode_ios_touch_up(iu->mgr, iu->last_sent_nx, iu->last_sent_ny);
            iu->dragging = false;
            cui_request_redraw(ui);
        }
    }

    /* Smooth trackpad / mouse-wheel scrolling via virtual touch drag */
    if (interactive && cs->wheel_hovered && !iu->dragging) {
        cui_vec2 sd = cui_scroll_delta(ui);
        if (fabsf(sd.y) > 0.02f || fabsf(sd.x) > 0.02f) {
            cui_scroll_consume(ui);
            double now = cui_time(ui);
            if (!iu->wheel_touch_active) {
                cui_vec2 anchor = ios_pt_in_rect(screen_r, mp)
                    ? mp
                    : (cui_vec2){ screen_r.x + screen_r.w * 0.5f,
                                  screen_r.y + screen_r.h * 0.5f };
                float min_y = screen_r.y + screen_r.h * 0.22f;
                float max_y = screen_r.y + screen_r.h * 0.78f;
                if (anchor.y < min_y) anchor.y = min_y;
                if (anchor.y > max_y) anchor.y = max_y;
                iu->wheel_pt = anchor;
                mcode_ios_map_point(screen_r.x, screen_r.y, screen_r.w, screen_r.h,
                                    anchor.x, anchor.y, &iu->wheel_nx, &iu->wheel_ny);
                mcode_ios_touch_down(iu->mgr, iu->wheel_nx, iu->wheel_ny);
                iu->wheel_touch_active = true;
            }
            float step_y = sd.y * screen_r.h * 0.055f;
            float step_x = sd.x * screen_r.w * 0.055f;
            iu->wheel_pt.y += step_y;
            iu->wheel_pt.x += step_x;
            float edge_top = screen_r.y + screen_r.h * 0.10f;
            float edge_bot = screen_r.y + screen_r.h * 0.90f;
            if (iu->wheel_pt.y < edge_top || iu->wheel_pt.y > edge_bot) {
                mcode_ios_touch_up(iu->mgr, iu->wheel_nx, iu->wheel_ny);
                iu->wheel_pt.y = screen_r.y + screen_r.h * 0.5f;
                mcode_ios_map_point(screen_r.x, screen_r.y, screen_r.w, screen_r.h,
                                    iu->wheel_pt.x, iu->wheel_pt.y, &iu->wheel_nx, &iu->wheel_ny);
                mcode_ios_touch_down(iu->mgr, iu->wheel_nx, iu->wheel_ny);
                iu->wheel_pt.y += step_y;
            }
            if (iu->wheel_pt.x < screen_r.x + 8.0f) iu->wheel_pt.x = screen_r.x + 8.0f;
            if (iu->wheel_pt.x > screen_r.x + screen_r.w - 8.0f) iu->wheel_pt.x = screen_r.x + screen_r.w - 8.0f;
            mcode_ios_map_point(screen_r.x, screen_r.y, screen_r.w, screen_r.h,
                                iu->wheel_pt.x, iu->wheel_pt.y, &iu->wheel_nx, &iu->wheel_ny);
            mcode_ios_touch_move(iu->mgr, iu->wheel_nx, iu->wheel_ny);
            iu->wheel_last_at = now;
        }
    }
    if (iu->wheel_touch_active) {
        cui_request_wakeup(ui, 0.03f);
    }

    /* Hardware keyboard forwarding when focused (never swallows Cmd/Primary shortcuts) */
    if (interactive && cs->focused) {
        cui_claim_text_input(ui, cs->id, false, (cui_rect){ 0 });
        int mods = cui_key_mods(ui);
        bool primary = (mods & CUI_MOD_PRIMARY) != 0;
        if (!primary) {
            int tlen = 0;
            const char *txt = cui_input_text_get(ui, &tlen);
            if (txt && tlen > 0) {
                char copy[256];
                size_t take = (size_t)tlen < sizeof(copy) - 1 ? (size_t)tlen : sizeof(copy) - 1;
                memcpy(copy, txt, take);
                copy[take] = '\0';
                mcode_ios_send_text(iu->mgr, copy);
                cui_input_text_consume(ui);
            }

            static const struct { cui_key key; uint32_t usage; } k_keys[] = {
                { CUI_KEY_ENTER,     0x28u },
                { CUI_KEY_BACKSPACE, 0x2Au },
                { CUI_KEY_TAB,       0x2Bu },
                { CUI_KEY_DELETE,    0x4Cu },
                { CUI_KEY_RIGHT,     0x4Fu },
                { CUI_KEY_LEFT,      0x50u },
                { CUI_KEY_DOWN,      0x51u },
                { CUI_KEY_UP,        0x52u },
            };
            for (size_t i = 0; i < sizeof k_keys / sizeof k_keys[0]; ++i) {
                if (cui_key_pressed(ui, k_keys[i].key)) {
                    cui_key_consume(ui, k_keys[i].key);
                    mcode_ios_send_key(iu->mgr, k_keys[i].usage, (mods & CUI_MOD_SHIFT) != 0);
                }
            }
            if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
                cui_key_consume(ui, CUI_KEY_ESCAPE);
                cui_set_focus(ui, 0);
            }
        }
    }
}

static void draw_ios_viewport_body(mcode_ios_ui *iu, cui_ctx *ui,
                                   bool dark, bool file_drag_over, bool hover_blocked) {
    cui_id vp_id = cui_make_id(ui, "ios-viewport");
    cui_rect prev_vp = cui_get_rect(ui, vp_id);
    bool vp_focused = cui_is_focused(ui, vp_id);
    if (prev_vp.w > 60.0f && prev_vp.h > 100.0f && iu->mgr) {
        mcode_ios_set_viewport_hint(iu->mgr, (int)(prev_vp.w * 2.0f), (int)(prev_vp.h * 2.0f));
    }

    ios_viewport_paint vp = {
        .tex = iu->tex,
        .tex_w = iu->tex_w,
        .tex_h = iu->tex_h,
        .focused = vp_focused,
        .paused = iu->snap.paused,
        .drag_over = file_drag_over,
        .dragging = iu->dragging,
        .drag_cur = iu->drag_cur_pt,
        .dark = dark,
    };
    cui_canvas_opts copts = {
        .focusable = true,
        .text_input = true,
        .capture_wheel = true,
    };
    cui_canvas_state cs = cui_canvas_ex(ui, "ios-viewport", CUI_FILL, CUI_FILL,
                                        paint_ios_viewport, &vp, sizeof vp, &copts);
    cui_rect screen_r = { 0 };
    if (prev_vp.w > 0.0f && prev_vp.h > 0.0f &&
        ios_compute_screen_rect(prev_vp, iu->tex_w, iu->tex_h, &screen_r)) {
        handle_ios_viewport_input(iu, ui, &cs, screen_r, hover_blocked);
    }
}

static bool ios_log_entry_matches(const mcode_ios_ui *iu, const mcode_ios_log_entry *e) {
    if (!iu || !e) return false;
    if (ios_log_level_rank(e->level) < iu->log_min_level) return false;
    if (!iu->log_filter[0]) return true;
    return mcode_ui_contains_icase(e->process, iu->log_filter) ||
           mcode_ui_contains_icase(e->msg, iu->log_filter);
}

static bool ios_has_error_or_crash(const mcode_ios_ui *iu) {
    if (!iu || !iu->log_cache || iu->log_cache_count <= 0) return false;
    for (int i = iu->log_cache_count - 1; i >= 0; --i) {
        if (iu->log_cache[i].level == 'E' || iu->log_cache[i].level == 'F') return true;
    }
    return false;
}

static void draw_ios_log_pane(mcode_app *app, cui_ctx *ui, mcode_ios_ui *iu, bool hover_blocked) {
    const mcode_ios_snapshot *snap = &iu->snap;
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color bg = mcode_ui_chrome_bg(ui);
    cui_color inp_bg = mcode_ui_chrome_input_bg(ui);
    cui_color bdr = cui_color_of(ui, CUI_COLOR_BORDER);
    cui_vec2 mp = cui_mouse_pos(ui);

    int matched = 0;
    for (int i = 0; i < iu->log_cache_count; ++i) {
        if (ios_log_entry_matches(iu, &iu->log_cache[i])) matched++;
    }
    bool has_crash = ios_has_error_or_crash(iu);

    cui_column(ui, .id = "ios-log-pane", .width = CUI_FILL, .height = CUI_FILL,
               .bg = bg, .gap = 0) {
        cui_row(ui, .id = "ios-log-header", .width = CUI_FILL, .pad_left = 8, .pad_right = 6,
                .pad_top = 5, .pad_bottom = 4, .gap = 5, .align = CUI_ALIGN_CENTER) {
            cui_icon(ui, CUI_ICON_TERMINAL, 12.0f, CUI_COLOR_TEXT_SECONDARY);
            cui_text(ui, "Simulator Logs", .font = CUI_FONT_MEDIUM, .size = 11.5f,
                     .color = CUI_COLOR_FOREGROUND, .nowrap = true);
            char cnt[24];
            snprintf(cnt, sizeof cnt, "%d", matched);
            cui_box(ui, .pad_x = 5, .pad_y = 1, .radius = 8.0f,
                    .bg = cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), dark ? 0.10f : 0.07f)) {
                cui_text(ui, cnt, .size = 10.0f, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
            }
            cui_spacer(ui);
            if (ios_draw_ctrl_icon_btn(ui, "ios-log-pause",
                                       snap->log_paused ? CUI_ICON_PLAY : CUI_ICON_PAUSE,
                                       20.0f, 10.5f, snap->log_paused, false, false, hover_blocked,
                                       snap->log_paused ? "Resume Logs" : "Pause Logs")) {
                mcode_ios_set_log_paused(iu->mgr, !snap->log_paused);
            }
            if (ios_draw_ctrl_icon_btn(ui, "ios-log-send-chat", CUI_ICON_MESSAGE_SQUARE,
                                       20.0f, 10.5f, false, matched == 0, false, hover_blocked,
                                       "Send Visible Logs to Chat")) {
                mcode_str text;
                mcode_str_init(&text);
                int skipped = matched > 60 ? (matched - 60) : 0;
                int seen = 0;
                for (int i = 0; i < iu->log_cache_count; ++i) {
                    const mcode_ios_log_entry *e = &iu->log_cache[i];
                    if (!ios_log_entry_matches(iu, e)) continue;
                    if (seen++ < skipped) continue;
                    char row[384];
                    int rn = snprintf(row, sizeof row, "%s%s%c/%s: %s\n",
                                      e->time_str, e->time_str[0] ? " " : "",
                                      e->level, e->process[0] ? e->process : "-", e->msg);
                    if (rn > 0) mcode_str_append(&text, row, (size_t)rn);
                }
                if (text.data && text.len > 0) {
                    if (text.data[text.len - 1] == '\n') text.data[--text.len] = '\0';
                    (void)mcode_ui_send_snippet_to_chat(app, ui, "iOS Simulator logs:", "log",
                                                        text.data, text.len, "Sent iOS Simulator logs to chat.");
                }
                mcode_str_free(&text);
            }
            if (ios_draw_ctrl_icon_btn(ui, "ios-log-send-crash", CUI_ICON_BUG,
                                       20.0f, 10.5f, false, !has_crash, has_crash, hover_blocked,
                                       has_crash ? "Send Last Crash / Error to Chat"
                                                 : "No Errors or Crashes in Logs")) {
                enum { CRASH_CAP = 16384 };
                char *buf = (char *)malloc(CRASH_CAP);
                if (buf) {
                    if (mcode_ios_extract_last_crash(iu->log_cache, iu->log_cache_count,
                                                     buf, CRASH_CAP)) {
                        (void)mcode_ui_send_snippet_to_chat(app, ui, "iOS Simulator crash / error:",
                                                            "log", buf, strlen(buf), "Sent iOS crash logs to chat.");
                    }
                    free(buf);
                }
            }
            if (ios_draw_ctrl_icon_btn(ui, "ios-log-copy", CUI_ICON_COPY,
                                       20.0f, 10.5f, false, matched == 0, false, hover_blocked,
                                       "Copy Visible Logs")) {
                mcode_str clip;
                mcode_str_init(&clip);
                for (int i = 0; i < iu->log_cache_count; ++i) {
                    const mcode_ios_log_entry *e = &iu->log_cache[i];
                    if (!ios_log_entry_matches(iu, e)) continue;
                    char row[384];
                    int rn = snprintf(row, sizeof row, "%s%s%c/%s: %s\n",
                                      e->time_str, e->time_str[0] ? " " : "",
                                      e->level, e->process[0] ? e->process : "-", e->msg);
                    if (rn > 0) mcode_str_append(&clip, row, (size_t)rn);
                }
                if (clip.data && clip.len > 0) {
                    cui_clipboard_set(ui, clip.data);
                    if (app->chrome) app_chrome_notify(app->chrome, ui, "Copied iOS Simulator logs.", CUI_TONE_SUCCESS);
                }
                mcode_str_free(&clip);
            }
            if (ios_draw_ctrl_icon_btn(ui, "ios-log-clear", CUI_ICON_TRASH_2,
                                       20.0f, 10.5f, false, iu->log_cache_count == 0, false, hover_blocked,
                                       "Clear Logs")) {
                mcode_ios_clear_log(iu->mgr);
                iu->log_cache_count = 0;
            }
            if (ios_draw_ctrl_icon_btn(ui, "ios-log-close", CUI_ICON_X,
                                       20.0f, 10.5f, false, false, false, hover_blocked,
                                       "Hide Logs")) {
                iu->log_open = false;
                mcode_ios_set_log_enabled(iu->mgr, false);
            }
        }

        const char *app_lbl = snap->log_app_name[0] ? snap->log_app_name : snap->log_bundle_id;
        if (app_lbl[0]) {
            cui_row(ui, .id = "ios-log-app-bar", .width = CUI_FILL, .pad_left = 8, .pad_right = 8,
                    .pad_bottom = 4, .align = CUI_ALIGN_CENTER) {
                cui_color acc = cui_color_of(ui, CUI_COLOR_ACCENT);
                cui_row(ui, .width = CUI_FILL, .pad_left = 7, .pad_right = 4, .pad_y = 2,
                        .gap = 5, .radius = 5.0f,
                        .bg = cui_alpha(acc, dark ? 0.14f : 0.09f),
                        .border = 1.0f, .border_color = cui_alpha(acc, dark ? 0.30f : 0.22f),
                        .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, CUI_ICON_FILTER, 10.5f, acc);
                    char flbl[192];
                    snprintf(flbl, sizeof flbl, "App: %s", app_lbl);
                    cui_text(ui, flbl, .font = CUI_FONT_MEDIUM, .size = 10.5f,
                             .color = CUI_COLOR_FOREGROUND, .width = CUI_FILL, .nowrap = true);
                    if (ios_draw_ctrl_icon_btn(ui, "ios-log-app-clear", CUI_ICON_X,
                                               16.0f, 9.5f, false, false, false, hover_blocked,
                                               "Show All Simulator Logs")) {
                        if (!iu->test_override && iu->mgr) {
                            mcode_ios_set_log_app(iu->mgr, "", "");
                        } else {
                            iu->snap.log_app_name[0] = '\0';
                            iu->snap.log_bundle_id[0] = '\0';
                        }
                        iu->log_cache_count = 0;
                        cui_request_redraw(ui);
                    }
                }
            }
        }

        cui_row(ui, .id = "ios-log-filters", .width = CUI_FILL, .pad_left = 8, .pad_right = 8,
                .pad_bottom = 5, .gap = 4, .align = CUI_ALIGN_CENTER) {
            cui_input(ui, "ios-log-filter", iu->log_filter, sizeof iu->log_filter,
                      .placeholder = "Filter process / text...",
                      .size = CUI_SIZE_SM, .font_size = 11.0f,
                      .clearable = true, .bg = inp_bg, .border_color = bdr, .width = CUI_FILL);

            static const char k_lvls[5] = { 'D', 'I', 'W', 'E', 'F' };
            static const char *const k_tips[5] = {
                "Level: Debug+", "Level: Info+", "Level: Warn+", "Level: Error+", "Level: Fault+"
            };
            static const char *const k_ids[5] = {
                "ios-lvl-0", "ios-lvl-1", "ios-lvl-2", "ios-lvl-3", "ios-lvl-4"
            };
            cui_row(ui, .gap = 2, .align = CUI_ALIGN_CENTER) {
                for (int li = 0; li < 5; ++li) {
                    bool sel = (iu->log_min_level == li);
                    cui_id lid = cui_make_id(ui, k_ids[li]);
                    bool lhov = !hover_blocked && ios_pt_in_rect(cui_get_rect(ui, lid), mp);
                    cui_color lcol = ios_log_level_color(ui, k_lvls[li]);
                    cui_color lbg = sel
                        ? cui_mix(bg, lcol, dark ? 0.26f : 0.16f)
                        : (lhov ? ios_hover_bg(ui, dark ? 0.10f : 0.06f) : CUI_RGBA(0x00000001u));
                    bool lclk = cui_card_begin(ui, &(cui_card_opts){
                        .id = k_ids[li], .width = CUI_PX(18), .height = CUI_PX(22), .pad = 1,
                        .hoverable = true, .radius = 4.0f,
                        .border = sel ? 1.0f : -1.0f,
                        .border_color = sel ? cui_alpha(lcol, 0.55f) : bdr,
                        .bg = lbg,
                    });
                    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
                            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                        char ch[2] = { k_lvls[li], '\0' };
                        cui_text(ui, ch, .font = CUI_FONT_MONO, .size = 10.0f,
                                 .color = sel ? lcol : CUI_COLOR_TEXT_MUTED, .nowrap = true);
                    }
                    cui_card_end(ui);
                    if (!hover_blocked) cui_tooltip(ui, k_tips[li]);
                    if (lclk && !hover_blocked) {
                        iu->log_min_level = li;
                        iu->log_scroll_frames = 2;
                    }
                }
            }
        }

        cui_separator(ui);

        cui_scroll(ui, .id = "ios-log-scroll", .width = CUI_FILL, .height = CUI_FILL,
                   .horizontal = true, .fade_edges = true, .fade_color = bg) {
            if (matched == 0) {
                cui_box(ui, .width = CUI_FILL, .pad_x = 10, .pad_y = 14, .align = CUI_ALIGN_CENTER) {
                    char empty_msg[224];
                    if (iu->log_cache_count == 0) {
                        if (app_lbl[0]) {
                            snprintf(empty_msg, sizeof empty_msg,
                                     "Waiting for logs from %.160s...", app_lbl);
                        } else {
                            snprintf(empty_msg, sizeof empty_msg,
                                     "Waiting for iOS Simulator log output...");
                        }
                    } else {
                        snprintf(empty_msg, sizeof empty_msg,
                                 "No log entries match the current filter.");
                    }
                    cui_text(ui, empty_msg,
                             .size = 11.0f, .color = CUI_COLOR_TEXT_MUTED, .align = CUI_TEXT_CENTER);
                }
            } else {
                cui_column(ui, .width = CUI_FIT, .pad_x = 8, .pad_y = 5, .gap = 1) {
                    for (int i = 0; i < iu->log_cache_count; ++i) {
                        const mcode_ios_log_entry *e = &iu->log_cache[i];
                        if (!ios_log_entry_matches(iu, e)) continue;
                        char line[336];
                        if (e->process[0]) {
                            snprintf(line, sizeof line, "%c %s: %s", e->level, e->process, e->msg);
                        } else {
                            snprintf(line, sizeof line, "%c %s", e->level, e->msg);
                        }
                        cui_color col = (e->level == 'E' || e->level == 'F')
                            ? ios_log_level_color(ui, e->level)
                            : (e->level == 'W'
                               ? cui_mix(cui_color_of(ui, CUI_COLOR_FOREGROUND),
                                         cui_color_of(ui, CUI_COLOR_WARNING), 0.45f)
                               : cui_color_of(ui, CUI_COLOR_FOREGROUND));
                        cui_text(ui, line, .font = CUI_FONT_MONO, .size = 10.5f,
                                 .color = col, .nowrap = true);
                    }
                }
            }
        }
        if (iu->log_scroll_frames > 0) {
            cui_scroll_to(ui, "ios-log-scroll", 1e9f);
            iu->log_scroll_frames--;
        }
    }
}

/* ---- Public UI Entry Points ---- */

int mcode_ui_active_ios_project_kind(mcode_app *app) {
    if (!app) return MCODE_IOS_PROJ_NONE;
#ifndef __APPLE__
    return MCODE_IOS_PROJ_NONE;
#else
    char workdir[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref rem;
    memset(&rem, 0, sizeof rem);
    (void)mcode_ui_active_workspace(app, workdir, sizeof workdir, NULL, &rem, NULL, NULL);
    if (!workdir[0] || mcode_remote_ws_is_set(&rem)) {
        if (app->ios_project_checked_path[0]) {
            app->ios_project_checked_path[0] = '\0';
            app->ios_project_kind = MCODE_IOS_PROJ_NONE;
        }
        if (app->ios_tab_synced_path[0]) {
            app->ios_tab_synced_path[0] = '\0';
            if (app->ios_auto_opened && !app->ios_active &&
                !mcode_ui_ios_is_starting_run(app) &&
                (!app->ios_ui || !app->ios_ui->snap.connected)) {
                app->ios_open = false;
                app->ios_auto_opened = false;
            }
        }
        return MCODE_IOS_PROJ_NONE;
    }

    if (strcmp(app->ios_project_checked_path, workdir) != 0) {
        snprintf(app->ios_project_checked_path, sizeof app->ios_project_checked_path, "%s", workdir);
        app->ios_project_kind = (int)mcode_ios_detect_project(workdir);
    }

    if (strcmp(app->ios_tab_synced_path, workdir) != 0) {
        snprintf(app->ios_tab_synced_path, sizeof app->ios_tab_synced_path, "%s", workdir);
        if (app->ios_project_kind != MCODE_IOS_PROJ_NONE) {
            if (!app->ios_open) {
                app->ios_open = true;
                app->ios_auto_opened = true;
            }
        } else if (app->ios_auto_opened && !app->ios_active &&
                   !mcode_ui_ios_is_starting_run(app) &&
                   (!app->ios_ui || !app->ios_ui->snap.connected)) {
            app->ios_open = false;
            app->ios_auto_opened = false;
        }
    }
    return app->ios_project_kind;
#endif
}

void mcode_ui_open_ios_simulator(mcode_app *app, cui_ctx *ui) {
    if (!app) return;
    mcode_ios_ui *iu = ensure_ios_ui(app);
    if (!app->store.show_diff_panel) {
        app->store.show_diff_panel = true;
        mcode_ui_mark_dirty(app);
    }
    app->ios_open = true;
    app->ios_active = true;
    app->ios_auto_opened = false;
    app->emulator_active = false;
    app->project_search_active = false;
    app->project_search_restore_focus = 0;
    if (iu && iu->mgr) {
        mcode_ios_set_active(iu->mgr, true);
        mcode_ios_refresh(iu->mgr);
    }
    if (ui) cui_request_redraw(ui);
}

static void ios_clear_pending_run(mcode_ios_ui *iu) {
    if (!iu) return;
    iu->pending_run = false;
    iu->pending_run_booted = false;
    iu->pending_run_force_rebuild = false;
}

void mcode_ui_close_ios_simulator(mcode_app *app, cui_ctx *ui) {
    if (!app) return;
    app->ios_open = false;
    app->ios_active = false;
    app->ios_auto_opened = false;
    if (app->ios_ui) {
        mcode_ios_ui *iu = app->ios_ui;
        if (iu->pending_run) {
            mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_IOS);
        }
        ios_clear_pending_run(iu);
        iu->suppress_boot_toast = false;
        if (!iu->test_override && iu->mgr) {
            mcode_ios_set_active(iu->mgr, false);
            mcode_ios_stop_simulators(iu->mgr);
            mcode_ios_get_snapshot(iu->mgr, &iu->snap);
        }
    }
    if (ui) {
        if (cui_popover_is_open(ui, "ios-dev-pop")) cui_popover_close(ui, "ios-dev-pop");
        if (cui_popover_is_open(ui, "ios-more-pop")) cui_popover_close(ui, "ios-more-pop");
        cui_request_redraw(ui);
    }
}

void mcode_ui_toggle_ios_simulator(mcode_app *app, cui_ctx *ui) {
    if (!app) return;
    if (app->store.show_diff_panel && app->ios_open && app->ios_active) {
        mcode_ui_close_ios_simulator(app, ui);
    } else {
        mcode_ui_open_ios_simulator(app, ui);
    }
}

bool mcode_ui_ios_is_starting_run(const mcode_app *app) {
    return app && app->ios_ui && (app->ios_ui->pending_run || app->ios_ui->snap.launching);
}

bool mcode_ui_ios_is_launching(const mcode_app *app) {
    return app && app->ios_ui && app->ios_ui->snap.launching;
}

static bool ios_ui_udid_safe(const char *s) {
    if (!s || !s[0]) return false;
    size_t len = strlen(s);
    if (len < 4 || len >= MCODE_IOS_UDID_MAX) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '-')) return false;
    }
    return true;
}

static const char *ios_run_error_label(const char *status) {
    if (status &&
        (strstr(status, ".swift:") != NULL || strstr(status, ".m:") != NULL ||
         strstr(status, ".mm:") != NULL || strstr(status, "build failed") != NULL ||
         strstr(status, "Undefined symbols") != NULL ||
         strstr(status, "linker command failed") != NULL)) {
        return "iOS build failed";
    }
    return "iOS run failed";
}

static void dispatch_ios_run(mcode_app *app, cui_ctx *ui, mcode_ios_ui *iu,
                             const char *workdir, mcode_ios_project_kind kind,
                             bool wait_bootstatus, bool already_booted,
                             bool force_rebuild) {
    if (!app || !iu || !workdir || !workdir[0]) return;
    const char *udid = iu->snap.selected_udid;

    /* Filter Simulator Logs to the app being run */
    char app_proc[128] = "";
    char app_bid[256] = "";
    if (iu->mgr && !iu->test_override) {
        if (mcode_ios_detect_app_target(workdir, app_proc, sizeof app_proc,
                                        app_bid, sizeof app_bid)) {
            mcode_ios_set_log_app(iu->mgr, app_proc, app_bid);
        }
    }

    /* Xcode-style fast relaunch: when the simulator is already booted and no project files
     * changed since the last build, skip xcodebuild & -showBuildSettings and relaunch
     * atomically via CoreSimulator SimDevice (terminate_running_process). */
    if (kind == MCODE_IOS_PROJ_XCODE && !force_rebuild && already_booted &&
        udid[0] && iu->mgr && !iu->test_override &&
        mcode_ios_try_fast_relaunch(iu->mgr, workdir, udid)) {
        mcode_ios_get_snapshot(iu->mgr, &iu->snap);
        mcode_ui_mobile_run_set_running(
            app, MCODE_RUN_TARGET_IOS,
            iu->snap.app_run_stage[0] ? iu->snap.app_run_stage : "Launching iOS app...");
        if (ui) cui_request_redraw(ui);
        return;
    }

    char cmd[4096] = "";
    if (!mcode_ios_build_run_cmd_ex(workdir, kind, udid, already_booted, force_rebuild,
                                    cmd, sizeof cmd)) {
        mcode_ui_mobile_run_set_error(app, MCODE_RUN_TARGET_IOS,
                                      "iOS run failed",
                                      "Could not build iOS run command.", NULL);
        if (ui) cui_request_redraw(ui);
        return;
    }
    mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_IOS);
    if (kind == MCODE_IOS_PROJ_XCODE && iu->mgr && !iu->test_override) {
        char pty_path[128] = "";
        if (mcode_ios_get_console_pty(iu->mgr, app_proc, pty_path, sizeof pty_path) &&
            pty_path[0]) {
            char with_pty[4352] = "";
            int n = snprintf(with_pty, sizeof with_pty, "MCODE_IOS_STDIO_PTY='%s' %s",
                             pty_path, cmd);
            if (n > 0 && (size_t)n < sizeof with_pty) {
                mcode_ui_run_terminal_cmd(app, ui, with_pty, workdir);
                return;
            }
        }
    }
    /* Framework CLIs (Flutter/RN/Expo/Capacitor) fail if invoked before SpringBoard finishes booting. */
    if (kind != MCODE_IOS_PROJ_XCODE && wait_bootstatus && ios_ui_udid_safe(udid)) {
        char full[4352] = "";
        int n = snprintf(full, sizeof full, "xcrun simctl bootstatus '%s' -b && %s", udid, cmd);
        if (n > 0 && (size_t)n < sizeof full) {
            mcode_ui_run_terminal_cmd(app, ui, full, workdir);
            return;
        }
    }
    mcode_ui_run_terminal_cmd(app, ui, cmd, workdir);
}

static bool ios_start_boot_for_run(mcode_app *app, cui_ctx *ui, mcode_ios_ui *iu,
                                   const mcode_ios_device *target) {
    if (!iu || !iu->mgr || !target || !target->udid[0]) return false;
    char udid[MCODE_IOS_UDID_MAX];
    char name[MCODE_IOS_NAME_MAX];
    snprintf(udid, sizeof udid, "%s", target->udid);
    snprintf(name, sizeof name, "%s", target->name[0] ? target->name : "iOS Simulator");
    if (!mcode_ios_boot_device(iu->mgr, udid)) {
        mcode_ui_mobile_run_set_error(app, MCODE_RUN_TARGET_IOS,
                                      "iOS run failed",
                                      "Could not boot iOS Simulator.", NULL);
        if (ui) cui_request_redraw(ui);
        return false;
    }
    iu->pending_run_booted = true;
    iu->suppress_boot_toast = true;
    if (!iu->test_override) mcode_ios_get_snapshot(iu->mgr, &iu->snap);
    char msg[128];
    snprintf(msg, sizeof msg, "Booting %.96s...", name);
    mcode_ui_mobile_run_set_running(app, MCODE_RUN_TARGET_IOS, msg);
    if (ui) cui_request_redraw(ui);
    return true;
}

static void ios_run_app_impl(mcode_app *app, cui_ctx *ui, bool force_rebuild) {
    if (!app) return;
    char workdir[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref rem;
    memset(&rem, 0, sizeof rem);
    (void)mcode_ui_active_workspace(app, workdir, sizeof workdir, NULL, &rem, NULL, NULL);
    if (!workdir[0] || mcode_remote_ws_is_set(&rem)) {
        if (ui && app->chrome) {
            app_chrome_notify(app->chrome, ui, "Open a local iOS project to run.", CUI_TONE_WARNING);
        }
        return;
    }
    mcode_ios_project_kind kind = mcode_ios_detect_project(workdir);
    if (kind == MCODE_IOS_PROJ_NONE) {
        if (ui && app->chrome) {
            app_chrome_notify(app->chrome, ui, "No iOS project detected in active workspace.", CUI_TONE_WARNING);
        }
        return;
    }

    bool already_active = app->store.show_diff_panel && app->ios_open && app->ios_active;
    mcode_ios_ui *iu = ensure_ios_ui(app);
    if (!iu || !iu->mgr) return;
    if (!iu->test_override) mcode_ios_get_snapshot(iu->mgr, &iu->snap);

    if (iu->snap.launching) {
        if (!already_active) mcode_ui_open_ios_simulator(app, ui);
        return;
    }

    if (iu->pending_run) {
        if (!already_active) {
            mcode_ui_open_ios_simulator(app, ui);
        } else {
            ios_clear_pending_run(iu);
            iu->suppress_boot_toast = false;
            mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_IOS);
            if (ui) cui_request_redraw(ui);
        }
        return;
    }

    uint64_t prev_gen = iu->snap.discover_gen;
    mcode_ui_open_ios_simulator(app, ui);
    if (!iu->test_override) mcode_ios_get_snapshot(iu->mgr, &iu->snap);

    if (iu->snap.connected && iu->snap.selected_udid[0]) {
        dispatch_ios_run(app, ui, iu, workdir, kind, !iu->snap.has_frame, true, force_rebuild);
        return;
    }

    if (iu->snap.has_simctl && iu->snap.device_count > 0) {
        for (int i = 0; i < iu->snap.device_count; ++i) {
            if (iu->snap.devices[i].state == MCODE_IOS_DEV_BOOTED) {
                if (!iu->test_override) mcode_ios_select_device(iu->mgr, iu->snap.devices[i].udid);
                snprintf(iu->snap.selected_udid, sizeof iu->snap.selected_udid, "%s",
                         iu->snap.devices[i].udid);
                iu->snap.connected = true;
                dispatch_ios_run(app, ui, iu, workdir, kind, true, true, force_rebuild);
                return;
            }
        }
        const mcode_ios_device *target = ios_find_selected(&iu->snap);
        if (!target) target = &iu->snap.devices[0];
        iu->pending_run = true;
        iu->pending_run_booted = iu->snap.booting;
        iu->pending_run_force_rebuild = force_rebuild;
        iu->pending_run_kind = (int)kind;
        snprintf(iu->pending_run_workdir, sizeof iu->pending_run_workdir, "%s", workdir);
        iu->pending_run_started_at = mcode_now_mono();
        iu->pending_run_wait_gen = prev_gen;
        if (!iu->snap.booting && !ios_start_boot_for_run(app, ui, iu, target)) {
            ios_clear_pending_run(iu);
        } else if (iu->snap.booting) {
            char msg[128];
            snprintf(msg, sizeof msg, "Booting %.96s...",
                     iu->snap.booting_name[0] ? iu->snap.booting_name : "iOS Simulator");
            mcode_ui_mobile_run_set_running(app, MCODE_RUN_TARGET_IOS, msg);
        }
        if (ui) cui_request_redraw(ui);
        return;
    }

    iu->pending_run = true;
    iu->pending_run_booted = iu->snap.booting;
    iu->pending_run_force_rebuild = force_rebuild;
    iu->pending_run_kind = (int)kind;
    snprintf(iu->pending_run_workdir, sizeof iu->pending_run_workdir, "%s", workdir);
    iu->pending_run_started_at = mcode_now_mono();
    iu->pending_run_wait_gen = prev_gen;
    if (iu->snap.booting) {
        char msg[128];
        snprintf(msg, sizeof msg, "Booting %.96s...",
                 iu->snap.booting_name[0] ? iu->snap.booting_name : "iOS Simulator");
        mcode_ui_mobile_run_set_running(app, MCODE_RUN_TARGET_IOS, msg);
    } else {
        mcode_ui_mobile_run_set_running(app, MCODE_RUN_TARGET_IOS, "Checking iOS Simulator...");
    }
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_run_ios_app(mcode_app *app, cui_ctx *ui) {
    ios_run_app_impl(app, ui, false);
}

void mcode_ui_rebuild_ios_app(mcode_app *app, cui_ctx *ui) {
    ios_run_app_impl(app, ui, true);
}

bool mcode_ui_ios_is_connected(const mcode_app *app) {
    return app && app->ios_ui && app->ios_ui->snap.connected;
}

bool mcode_ui_ios_is_stopping(const mcode_app *app) {
    return app && app->ios_ui && app->ios_ui->snap.stopping;
}

bool mcode_ui_ios_has_modal_open(const mcode_app *app) {
    return app && app->ios_ui && app->ios_ui->url_dialog_open;
}

void mcode_ui_ios_draw_dialogs(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui || !app->ios_ui) return;
    mcode_ios_ui *iu = app->ios_ui;
    if (!iu->url_dialog_open) return;

    cui_dialog(ui, "Open URL in iOS Simulator", &iu->url_dialog_open,
               .description = "Launch a web URL or custom deep link on the booted simulator.",
               .width = 460) {
        cui_input(ui, "ios-openurl-input", iu->url_buf, sizeof iu->url_buf,
                  .label = "URL / Deep Link",
                  .placeholder = "myapp://home or https://example.com",
                  .width = CUI_FILL);
        if (iu->url_want_focus) {
            cui_id fid = cui_last_id(ui);
            if (fid != 0) cui_set_focus(ui, fid);
            iu->url_want_focus = false;
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "Cancel")) {
                iu->url_dialog_open = false;
            }
            bool blank = mcode_ui_str_is_blank(iu->url_buf);
            if (cui_button(ui, "Open URL", .variant = CUI_BUTTON_PRIMARY,
                           .icon = CUI_ICON_EXTERNAL_LINK, .disabled = blank)) {
                (void)mcode_ios_open_url(iu->mgr, iu->url_buf);
                iu->url_dialog_open = false;
            }
        }
    }
}

void mcode_ui_ios_poll(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui) return;
    (void)mcode_ui_active_ios_project_kind(app);
    if (!app->ios_ui) return;
    mcode_ios_ui *iu = app->ios_ui;

    if (iu->retired_tex && cui_frame_count(ui) != iu->retired_frame) {
        cui_image_destroy(ui, iu->retired_tex);
        iu->retired_tex = 0;
    }

    if (!iu->wakeup_bound && iu->mgr && cui_app_ui(NULL)) {
        mcode_ios_set_wakeup(iu->mgr, cui_app_native_window(NULL), cui_app_backend(NULL));
        iu->wakeup_bound = true;
    }

    if (!app->ios_open) {
        if (iu->pending_run) {
            mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_IOS);
        }
        ios_clear_pending_run(iu);
        iu->suppress_boot_toast = false;
    }

    bool visible = app->store.show_diff_panel && app->ios_open && app->ios_active;
    if (!visible) {
        if (cui_popover_is_open(ui, "ios-dev-pop")) cui_popover_close(ui, "ios-dev-pop");
        if (cui_popover_is_open(ui, "ios-more-pop")) cui_popover_close(ui, "ios-more-pop");
    }

    if (!iu->test_override && iu->mgr) {
        mcode_ios_set_active(iu->mgr, visible || (app->ios_open && iu->pending_run));
        mcode_ios_get_snapshot(iu->mgr, &iu->snap);

        /* Drive pending app run once simulator is discovered and booted */
        if (iu->pending_run) {
            if (iu->snap.connected && iu->snap.selected_udid[0]) {
                char run_dir[MCODE_PATH_MAX];
                snprintf(run_dir, sizeof run_dir, "%s", iu->pending_run_workdir);
                mcode_ios_project_kind run_kind = (mcode_ios_project_kind)iu->pending_run_kind;
                bool wait_boot = iu->pending_run_booted || !iu->snap.has_frame;
                bool already_booted = !iu->pending_run_booted;
                bool force_rebuild = iu->pending_run_force_rebuild;
                ios_clear_pending_run(iu);
                dispatch_ios_run(app, ui, iu, run_dir, run_kind, wait_boot,
                                 already_booted, force_rebuild);
                cui_request_redraw(ui);
            } else if ((mcode_now_mono() - iu->pending_run_started_at) > 120.0) {
                ios_clear_pending_run(iu);
                iu->suppress_boot_toast = false;
                mcode_ui_mobile_run_set_error(app, MCODE_RUN_TARGET_IOS,
                                              "iOS run failed",
                                              "Timed out waiting for iOS Simulator to boot.", NULL);
                cui_request_redraw(ui);
            } else if (iu->snap.discover_gen > iu->pending_run_wait_gen && !iu->snap.refreshing) {
                if (!iu->snap.has_simctl) {
                    ios_clear_pending_run(iu);
                    iu->suppress_boot_toast = false;
                    mcode_ui_mobile_run_set_error(
                        app, MCODE_RUN_TARGET_IOS, "iOS run failed",
                        "Xcode Simulator not detected. Install Xcode and select it with xcode-select.",
                        NULL);
                    cui_request_redraw(ui);
                } else if (!iu->snap.booting) {
                    if (!iu->pending_run_booted && iu->snap.device_count > 0) {
                        const mcode_ios_device *target = ios_find_selected(&iu->snap);
                        if (!target) target = &iu->snap.devices[0];
                        iu->pending_run_wait_gen = iu->snap.discover_gen;
                        if (!ios_start_boot_for_run(app, ui, iu, target)) {
                            ios_clear_pending_run(iu);
                        }
                        cui_request_redraw(ui);
                    } else if (iu->pending_run_booted) {
                        ios_clear_pending_run(iu);
                        if (iu->snap.error[0]) {
                            mcode_ui_mobile_run_set_error(app, MCODE_RUN_TARGET_IOS,
                                                          "iOS run failed", iu->snap.error, NULL);
                            mcode_ios_clear_error(iu->mgr);
                            iu->snap.error[0] = '\0';
                        } else {
                            mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_IOS);
                        }
                        cui_request_redraw(ui);
                    } else {
                        ios_clear_pending_run(iu);
                        iu->suppress_boot_toast = false;
                        mcode_ui_mobile_run_set_error(
                            app, MCODE_RUN_TARGET_IOS, "iOS run failed",
                            "No iOS Simulator available. Download an iOS Simulator runtime in Xcode.",
                            NULL);
                        cui_request_redraw(ui);
                    }
                }
            }
            if (iu->pending_run) {
                cui_request_wakeup(ui, 0.12f);
            }
        }

        if (iu->snap.status_seq != iu->seen_status_seq) {
            iu->seen_status_seq = iu->snap.status_seq;
            if (iu->suppress_boot_toast) {
                iu->suppress_boot_toast = false;
                if (!iu->snap.status_ok && iu->snap.status_msg[0]) {
                    ios_clear_pending_run(iu);
                    mcode_ui_mobile_run_set_error(app, MCODE_RUN_TARGET_IOS,
                                                  "iOS run failed", iu->snap.status_msg, NULL);
                    mcode_ios_clear_error(iu->mgr);
                    iu->snap.error[0] = '\0';
                }
            } else if (iu->snap.status_msg[0] && app->chrome) {
                app_chrome_notify(app->chrome, ui, iu->snap.status_msg,
                                  iu->snap.status_ok ? CUI_TONE_SUCCESS : CUI_TONE_DANGER);
            }
            cui_request_redraw(ui);
        }

        if (iu->snap.app_run_status_seq != iu->seen_run_seq) {
            iu->seen_run_seq = iu->snap.app_run_status_seq;
            if (iu->snap.app_run_status_ok) {
                mcode_ui_mobile_run_set_success(app, ui, MCODE_RUN_TARGET_IOS,
                                                NULL, iu->snap.app_run_status, NULL);
            } else if (iu->snap.app_run_status[0]) {
                char *full_log = mcode_ios_copy_run_error_log(iu->mgr);
                mcode_ui_mobile_run_set_error(app, MCODE_RUN_TARGET_IOS,
                                              ios_run_error_label(iu->snap.app_run_status),
                                              iu->snap.app_run_status, full_log);
                free(full_log);
            }
            cui_request_redraw(ui);
        }

        if (iu->snap.launching) {
            mcode_ui_mobile_run_set_running(
                app, MCODE_RUN_TARGET_IOS,
                iu->snap.app_run_stage[0]
                    ? iu->snap.app_run_stage
                    : (iu->snap.building ? "Building iOS app..." : "Launching iOS app..."));
        }

        if (iu->snap.fallback_seq != iu->seen_fallback_seq) {
            iu->seen_fallback_seq = iu->snap.fallback_seq;
            mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_IOS);
            if (iu->snap.fallback_workdir[0]) {
                char fb_dir[MCODE_PATH_MAX];
                snprintf(fb_dir, sizeof fb_dir, "%s", iu->snap.fallback_workdir);
                dispatch_ios_run(app, ui, iu, fb_dir, MCODE_IOS_PROJ_XCODE,
                                 false, iu->snap.connected, true);
            }
            cui_request_redraw(ui);
        }

        if (iu->log_open && iu->snap.log_gen != iu->log_cache_gen) {
            if (!iu->log_cache) {
                iu->log_cache = (mcode_ios_log_entry *)calloc(MCODE_IOS_LOG_CAP, sizeof *iu->log_cache);
            }
            if (iu->log_cache) {
                iu->log_cache_count = mcode_ios_copy_log(iu->mgr, iu->log_cache,
                                                         MCODE_IOS_LOG_CAP, &iu->log_cache_gen);
                if (!iu->snap.log_paused) iu->log_scroll_frames = 2;
                cui_request_redraw(ui);
            }
        }

        if (iu->snap.frame_gen != iu->tex_gen) {
            if (!iu->snap.has_frame) {
                if (iu->tex) {
                    ios_retire_texture(iu, ui, iu->tex);
                    iu->tex = 0;
                }
                free(iu->last_rgba);
                iu->last_rgba = NULL;
                iu->tex_w = 0;
                iu->tex_h = 0;
                iu->tex_gen = iu->snap.frame_gen;
                cui_request_redraw(ui);
            } else {
                unsigned char *rgba = NULL;
                int fw = 0, fh = 0, dw = 0, dh = 0;
                uint64_t fgen = 0;
                if (mcode_ios_copy_frame(iu->mgr, iu->tex_gen, &rgba, &fw, &fh, &dw, &dh, &fgen) && rgba) {
                    cui_texture nt = cui_image_create(ui, fw, fh, rgba);
                    if (nt) {
                        if (iu->tex) ios_retire_texture(iu, ui, iu->tex);
                        iu->tex = nt;
                        free(iu->last_rgba);
                        iu->last_rgba = rgba;
                        iu->tex_w = fw;
                        iu->tex_h = fh;
                        iu->tex_gen = fgen;
                        cui_request_redraw(ui);
                    } else {
                        free(rgba);
                    }
                }
            }
        }

        if (iu->snap.launching) {
            cui_request_wakeup(ui, 0.08f);
        } else if (visible && (iu->snap.refreshing || iu->snap.booting || iu->snap.stopping ||
                               iu->snap.tool_busy ||
                               (!iu->snap.using_native && iu->snap.connected && !iu->snap.paused))) {
            cui_request_wakeup(ui, 0.25f);
        }
    }
}

void mcode_ui_ios_begin_shutdown(mcode_app *app) {
    if (!app || !app->ios_ui || !app->ios_ui->mgr) return;
    mcode_ios_set_wakeup(app->ios_ui->mgr, NULL, NULL);
    mcode_ios_begin_shutdown(app->ios_ui->mgr);
}

void mcode_ui_ios_shutdown(mcode_app *app) {
    if (!app) return;
    mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_IOS);
    if (!app->ios_ui) return;
    mcode_ios_ui *iu = app->ios_ui;
    app->ios_ui = NULL;
    if (iu->mgr) {
        mcode_ios_destroy(iu->mgr);
        iu->mgr = NULL;
    }
    free(iu->last_rgba);
    free(iu->log_cache);
    free(iu);
}

void mcode_ui_ios_set_test_state(mcode_app *app, const void *snap_ptr,
                                 const void *logs_ptr, int log_count) {
    if (!app) return;
    mcode_ios_ui *iu = ensure_ios_ui(app);
    if (!iu) return;
    if (!snap_ptr) {
        iu->test_override = false;
        iu->log_open = false;
        iu->log_cache_count = 0;
        ios_clear_pending_run(iu);
        memset(&iu->snap, 0, sizeof iu->snap);
        return;
    }
    iu->test_override = true;
    iu->snap = *(const mcode_ios_snapshot *)snap_ptr;
    if (logs_ptr && log_count > 0) {
        if (!iu->log_cache) {
            iu->log_cache = (mcode_ios_log_entry *)calloc(MCODE_IOS_LOG_CAP, sizeof *iu->log_cache);
        }
        if (iu->log_cache) {
            if (log_count > MCODE_IOS_LOG_CAP) log_count = MCODE_IOS_LOG_CAP;
            memcpy(iu->log_cache, logs_ptr, (size_t)log_count * sizeof *iu->log_cache);
            iu->log_cache_count = log_count;
            iu->log_open = true;
            iu->log_min_level = 0;
            iu->log_filter[0] = '\0';
        }
    } else {
        iu->log_open = false;
        iu->log_cache_count = 0;
    }
}

void mcode_ui_draw_ios(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui) return;
    mcode_ios_ui *iu = ensure_ios_ui(app);
    if (!iu) return;

    const mcode_ios_snapshot *snap = &iu->snap;
    const mcode_ios_device *sel_dev = ios_find_selected(snap);
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    bool hover_blocked = mcode_ui_any_modal_open(app) || app->file_ctx_open;
    cui_vec2 mp = cui_mouse_pos(ui);
    cui_color bg = mcode_ui_chrome_bg(ui);
    cui_color bdr = cui_color_of(ui, CUI_COLOR_BORDER);

    /* Accept drag-and-drop of .app bundles and media onto the connected simulator */
    bool file_drag_over = false;
    if (!hover_blocked && snap->connected) {
        cui_rect panel_r = cui_get_rect(ui, cui_make_id(ui, "ios-panel"));
        int ndrop = cui_dropped_file_count(ui);
        if (ndrop > 0 && ios_pt_in_rect(panel_r, mp)) {
            const char *media[32];
            int media_n = 0;
            bool handled = false;
            for (int di = 0; di < ndrop; ++di) {
                const char *dp = cui_dropped_file(ui, di);
                if (!dp || !dp[0]) continue;
                if (mcode_ios_is_app_bundle(dp)) {
                    (void)mcode_ios_install_app(iu->mgr, dp);
                    handled = true;
                } else if (mcode_ios_is_media_path(dp) && media_n < 32) {
                    media[media_n++] = dp;
                }
            }
            if (media_n > 0) {
                (void)mcode_ios_add_media(iu->mgr, media, media_n);
                handled = true;
            }
            if (handled) cui_dropped_files_claim(ui);
        }
    }

    cui_column(ui, .id = "ios-panel", .width = CUI_FILL, .height = CUI_FILL,
               .bg = bg, .gap = 0) {
        /* Top toolbar: Device picker pill + Refresh + More menu */
        cui_row(ui, .id = "ios-toolbar", .width = CUI_FILL, .height = CUI_PX(36),
                .pad_left = 8, .pad_right = 8, .gap = 4, .align = CUI_ALIGN_CENTER) {
            bool dev_pop_open = cui_popover_is_open(ui, "ios-dev-pop");
            cui_id dpid = cui_make_id(ui, "ios-dev-picker");
            bool dphov = !hover_blocked && ios_pt_in_rect(cui_get_rect(ui, dpid), mp);

            bool initial_scan = !iu->test_override && snap->discover_gen == 0;
            char dev_lbl[160];
            if (sel_dev) {
                if (sel_dev->runtime[0]) {
                    snprintf(dev_lbl, sizeof dev_lbl, "%s · %s", sel_dev->name, sel_dev->runtime);
                } else {
                    snprintf(dev_lbl, sizeof dev_lbl, "%s", sel_dev->name);
                }
            } else if (initial_scan || snap->refreshing) {
                snprintf(dev_lbl, sizeof dev_lbl, "Scanning simulators...");
            } else if (!snap->has_simctl) {
                snprintf(dev_lbl, sizeof dev_lbl, "Xcode Not Detected");
            } else {
                snprintf(dev_lbl, sizeof dev_lbl, "No Simulator");
            }

            bool dp_clk = cui_card_begin(ui, &(cui_card_opts){
                .id = "ios-dev-picker",
                .dir = CUI_ROW,
                .align = CUI_ALIGN_CENTER,
                .width = CUI_FILL,
                .height = CUI_PX(26),
                .pad_x = 8,
                .pad_y = 0,
                .gap = 6,
                .hoverable = true,
                .radius = 6.0f,
                .border = 1.0f,
                .border_color = (dev_pop_open || dphov) ? cui_color_of(ui, CUI_COLOR_BORDER) : bdr,
                .bg = dev_pop_open ? cui_color_of(ui, CUI_COLOR_SURFACE)
                                   : (dphov ? ios_hover_bg(ui, dark ? 0.08f : 0.05f)
                                            : mcode_ui_chrome_input_bg(ui)),
            });
            cui_color dot = snap->connected ? CUI_COLOR_SUCCESS
                          : (snap->booting ? CUI_COLOR_WARNING : CUI_COLOR_TEXT_MUTED);
            cui_box(ui, .width = CUI_PX(7), .height = CUI_PX(7), .radius = 3.5f, .bg = dot) {}
            cui_text(ui, dev_lbl, .size = 11.5f, .font = CUI_FONT_MEDIUM,
                     .color = CUI_COLOR_FOREGROUND, .width = CUI_FILL, .nowrap = true);
            cui_icon(ui, CUI_ICON_CHEVRON_DOWN, 11.5f, CUI_COLOR_TEXT_MUTED);
            cui_card_end(ui);
            if (dp_clk && !hover_blocked) {
                if (cui_popover_is_open(ui, "ios-more-pop")) {
                    cui_popover_close(ui, "ios-more-pop");
                }
                cui_popover_toggle(ui, "ios-dev-pop");
            }

            bool close_dev_pop = false;
            cui_popover(ui, "ios-dev-pop", .placement = CUI_PLACE_BOTTOM_START,
                        .width = 276, .pad = 6, .gap = 2) {
                cui_column(ui, .id = "ios-dev-list", .width = CUI_FILL,
                           .max_height = 280.0f, .scroll_y = true, .gap = 2) {
                    if (snap->device_count == 0) {
                        cui_box(ui, .width = CUI_FILL, .pad = 10, .align = CUI_ALIGN_CENTER) {
                            cui_text(ui, "No available iOS simulators found.",
                                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED);
                        }
                    } else {
                        for (int i = 0; i < snap->device_count; ++i) {
                            const mcode_ios_device *d = &snap->devices[i];
                            bool is_sel = strcmp(d->udid, snap->selected_udid) == 0;
                            cui_push_id(ui, d->udid);
                            bool rclk = cui_card_begin(ui, &(cui_card_opts){
                                .id = "ios-dev-row",
                                .dir = CUI_ROW, .align = CUI_ALIGN_CENTER,
                                .width = CUI_FILL, .pad_x = 8, .pad_y = 6, .gap = 7,
                                .hoverable = true, .border = -1.0f, .radius = 6.0f,
                                .bg = is_sel ? cui_alpha(cui_color_of(ui, CUI_COLOR_ACCENT), dark ? 0.18f : 0.11f)
                                             : CUI_RGBA(0x00000001u),
                            });
                            cui_color dcol = (d->state == MCODE_IOS_DEV_BOOTED) ? CUI_COLOR_SUCCESS
                                           : (d->state == MCODE_IOS_DEV_BOOTING) ? CUI_COLOR_WARNING
                                                                                 : CUI_COLOR_TEXT_MUTED;
                            cui_box(ui, .width = CUI_PX(7), .height = CUI_PX(7),
                                    .radius = 3.5f, .bg = dcol) {}
                            cui_column(ui, .width = CUI_FILL, .gap = 1) {
                                cui_text(ui, d->name, .font = CUI_FONT_MEDIUM, .size = 12.0f,
                                         .nowrap = true);
                                char sub[96];
                                snprintf(sub, sizeof sub, "%s · %s",
                                         d->runtime[0] ? d->runtime : "iOS",
                                         d->state == MCODE_IOS_DEV_BOOTED ? "Booted"
                                         : (d->state == MCODE_IOS_DEV_BOOTING ? "Booting" : "Shutdown"));
                                cui_text(ui, sub, .size = 10.5f, .color = CUI_COLOR_TEXT_MUTED,
                                         .nowrap = true);
                            }
                            if (d->state != MCODE_IOS_DEV_BOOTED) {
                                cui_icon(ui, CUI_ICON_PLAY, 11.5f, CUI_COLOR_TEXT_MUTED);
                            }
                            cui_card_end(ui);
                            cui_pop_id(ui);
                            if (rclk) {
                                if (d->state == MCODE_IOS_DEV_BOOTED) {
                                    mcode_ios_select_device(iu->mgr, d->udid);
                                } else {
                                    (void)mcode_ios_boot_device(iu->mgr, d->udid);
                                }
                                close_dev_pop = true;
                            }
                        }
                    }
                }
            }
            if (close_dev_pop) cui_popover_close(ui, "ios-dev-pop");

            bool stopping_sel = sel_dev && snap->stopping &&
                                strcmp(snap->stopping_udid, sel_dev->udid) == 0;
            if (sel_dev && (sel_dev->state == MCODE_IOS_DEV_BOOTED || snap->connected || stopping_sel)) {
                bool stop_hov = !stopping_sel && !hover_blocked &&
                                ios_pt_in_rect(cui_get_rect(ui, cui_make_id(ui, "ios-btn-stop")), mp);
                if (ios_draw_ctrl_icon_btn(ui, "ios-btn-stop",
                                           stopping_sel ? NULL : CUI_ICON_SQUARE,
                                           26.0f, stopping_sel ? 12.0f : 11.0f,
                                           false, stopping_sel, stop_hov, hover_blocked,
                                           stopping_sel ? "Stopping Simulator..." : "Shutdown Simulator")) {
                    (void)mcode_ios_shutdown_device(iu->mgr, sel_dev->udid);
                    cui_request_redraw(ui);
                }
            } else if (!snap->booting && snap->has_simctl && snap->device_count > 0) {
                const mcode_ios_device *start_dev = sel_dev ? sel_dev : &snap->devices[0];
                char start_tip[160];
                snprintf(start_tip, sizeof start_tip, "Boot %s",
                         start_dev->name[0] ? start_dev->name : "Simulator");
                if (ios_draw_ctrl_icon_btn(ui, "ios-btn-start", CUI_ICON_PLAY,
                                           26.0f, 11.5f, false, false, false, hover_blocked,
                                           start_tip)) {
                    (void)mcode_ios_boot_device(iu->mgr, start_dev->udid);
                }
            }

            bool more_open = cui_popover_is_open(ui, "ios-more-pop");
            if (ios_draw_ctrl_icon_btn(ui, "ios-more", CUI_ICON_ELLIPSIS_VERTICAL,
                                       26.0f, 12.5f, more_open, false, false, hover_blocked,
                                       more_open ? NULL : "Simulator Tools")) {
                if (cui_popover_is_open(ui, "ios-dev-pop")) {
                    cui_popover_close(ui, "ios-dev-pop");
                }
                cui_popover_toggle(ui, "ios-more-pop");
            }
            bool close_more = false;
            cui_popover(ui, "ios-more-pop", .placement = CUI_PLACE_BOTTOM_END,
                        .width = 216, .pad = 6, .gap = 2) {
                cui_column(ui, .width = CUI_FILL, .gap = 2) {
                    int ios_pk = mcode_ui_active_ios_project_kind(app);
                    if (ios_pk != MCODE_IOS_PROJ_NONE) {
                        if (cui_button(ui, iu->pending_run ? "Cancel iOS Run###ios-m-run"
                                                           : "Run iOS App###ios-m-run",
                                       .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                       .icon = iu->pending_run ? CUI_ICON_SQUARE : CUI_ICON_PLAY,
                                       .disabled = snap->launching, .full_width = true)) {
                            mcode_ui_run_ios_app(app, ui);
                            close_more = true;
                        }
                        if (ios_pk == MCODE_IOS_PROJ_XCODE && !iu->pending_run) {
                            if (cui_button(ui, "Rebuild & Run iOS App###ios-m-rebuild",
                                           .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                           .icon = CUI_ICON_REFRESH_CW,
                                           .disabled = snap->launching, .full_width = true)) {
                                mcode_ui_rebuild_ios_app(app, ui);
                                close_more = true;
                            }
                        }
                    }
                    if (cui_button(ui, "Open Simulator.app###ios-m-app", .variant = CUI_BUTTON_GHOST,
                                   .size = CUI_SIZE_SM, .icon = CUI_ICON_EXTERNAL_LINK,
                                   .disabled = !snap->has_simctl, .full_width = true)) {
                        (void)mcode_ios_open_simulator_app(iu->mgr);
                        close_more = true;
                    }
                    if (cui_button(ui, "Open URL / Deep Link...###ios-m-url",
                                   .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                   .icon = CUI_ICON_LINK, .disabled = !snap->connected,
                                   .full_width = true)) {
                        iu->url_dialog_open = true;
                        iu->url_want_focus = true;
                        close_more = true;
                    }
                    const char *app_lbl = (snap->appearance == MCODE_IOS_APPEARANCE_DARK)
                        ? "Switch to Light Mode###ios-m-theme"
                        : "Switch to Dark Mode###ios-m-theme";
                    if (cui_button(ui, app_lbl, .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                   .icon = (snap->appearance == MCODE_IOS_APPEARANCE_DARK)
                                       ? CUI_ICON_SUN : CUI_ICON_MOON,
                                   .disabled = !snap->connected, .full_width = true)) {
                        (void)mcode_ios_toggle_appearance(iu->mgr);
                        close_more = true;
                    }
                    cui_separator(ui);
                    if (cui_button(ui, "Refresh Simulators###ios-m-refresh",
                                   .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                   .icon = CUI_ICON_REFRESH_CW, .disabled = snap->refreshing,
                                   .full_width = true)) {
                        mcode_ios_refresh(iu->mgr);
                        close_more = true;
                    }
                    if (snap->connected && sel_dev) {
                        if (cui_button(ui, "Shutdown Simulator###ios-m-shut",
                                       .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                       .icon = CUI_ICON_CIRCLE_X, .disabled = stopping_sel,
                                       .full_width = true)) {
                            (void)mcode_ios_shutdown_device(iu->mgr, sel_dev->udid);
                            close_more = true;
                        }
                    }
                }
            }
            if (close_more) cui_popover_close(ui, "ios-more-pop");
        }

        if (snap->error[0]) {
            cui_box(ui, .width = CUI_FILL, .pad_left = 8, .pad_right = 8, .pad_bottom = 6) {
                cui_row(ui, .width = CUI_FILL, .pad_x = 8, .pad_y = 6, .gap = 6,
                        .radius = 6.0f, .bg = cui_alpha(cui_color_of(ui, CUI_COLOR_DANGER), dark ? 0.16f : 0.10f),
                        .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 12.5f, CUI_COLOR_DANGER);
                    cui_text(ui, snap->error, .size = 11.0f, .color = CUI_COLOR_FOREGROUND,
                             .width = CUI_FILL, .selectable = true);
                    if (ios_draw_ctrl_icon_btn(ui, "ios-err-copy", CUI_ICON_COPY, 18.0f, 10.0f,
                                               false, false, false, hover_blocked, "Copy Error")) {
                        cui_clipboard_set(ui, snap->error);
                        if (app->chrome) {
                            app_chrome_notify(app->chrome, ui, "Copied error.", CUI_TONE_SUCCESS);
                        }
                    }
                    if (ios_draw_ctrl_icon_btn(ui, "ios-err-x", CUI_ICON_X, 18.0f, 10.0f,
                                               false, false, false, hover_blocked, "Dismiss")) {
                        mcode_ios_clear_error(iu->mgr);
                    }
                }
            }
        }

        cui_separator(ui);

        /* Main body */
        bool has_live_viewport = snap->connected && iu->tex != 0 && iu->tex_w > 0 && iu->tex_h > 0;
        if (has_live_viewport) {
            if (iu->log_open) {
                cui_split(ui, "ios-log-split", &iu->log_split_ratio,
                          .vertical = true, .min_first = 140, .min_second = 120,
                          .width = CUI_FILL, .height = CUI_FILL) {
                    draw_ios_viewport_body(iu, ui, dark, file_drag_over, hover_blocked);
                    cui_split_next(ui);
                    draw_ios_log_pane(app, ui, iu, hover_blocked);
                }
            } else {
                draw_ios_viewport_body(iu, ui, dark, file_drag_over, hover_blocked);
            }
        } else if (iu->test_override && iu->log_open) {
            draw_ios_log_pane(app, ui, iu, hover_blocked);
        } else if (snap->booting || snap->connected) {
            if (iu->log_open && snap->connected) {
                cui_split(ui, "ios-log-split", &iu->log_split_ratio,
                          .vertical = true, .min_first = 120, .min_second = 120,
                          .width = CUI_FILL, .height = CUI_FILL) {
                    cui_column(ui, .id = "ios-booting-state", .width = CUI_FILL, .height = CUI_FILL,
                               .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                               .pad = 16, .gap = 8) {
                        cui_spinner(ui, 20.0f);
                        cui_text(ui, "Waiting for Simulator frame...", .font = CUI_FONT_MEDIUM,
                                 .size = 12.5f, .color = CUI_COLOR_FOREGROUND,
                                 .align = CUI_TEXT_CENTER);
                    }
                    cui_split_next(ui);
                    draw_ios_log_pane(app, ui, iu, hover_blocked);
                }
            } else {
                cui_column(ui, .id = "ios-booting-state", .width = CUI_FILL, .height = CUI_FILL,
                           .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                           .pad = 20, .gap = 8) {
                    cui_spinner(ui, 22.0f);
                    char msg[160];
                    if (snap->booting && snap->booting_name[0]) {
                        snprintf(msg, sizeof msg, "Booting %s...", snap->booting_name);
                    } else {
                        snprintf(msg, sizeof msg, "Connecting to %s...",
                                 sel_dev ? sel_dev->name : "iOS Simulator");
                    }
                    cui_text(ui, msg, .font = CUI_FONT_MEDIUM, .size = 13.0f,
                             .color = CUI_COLOR_FOREGROUND, .align = CUI_TEXT_CENTER);
                    cui_text(ui, "Waiting for the first frame from CoreSimulator.",
                             .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED, .align = CUI_TEXT_CENTER);
                }
            }
        } else if (!iu->test_override && snap->discover_gen == 0) {
            cui_column(ui, .id = "ios-scanning-state", .width = CUI_FILL, .height = CUI_FILL,
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                       .pad = 20, .gap = 8) {
                cui_spinner(ui, 22.0f);
                cui_text(ui, "Scanning iOS Simulators...", .font = CUI_FONT_MEDIUM, .size = 13.0f,
                         .color = CUI_COLOR_FOREGROUND, .align = CUI_TEXT_CENTER);
                cui_text(ui, "Checking Xcode and available simulator runtimes.",
                         .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED, .align = CUI_TEXT_CENTER);
            }
        } else {
            cui_scroll(ui, .id = "ios-empty-scroll", .width = CUI_FILL, .height = CUI_FILL,
                       .fade_edges = true, .fade_color = bg) {
                cui_column(ui, .width = CUI_FILL, .pad = 14, .gap = 10) {
                    if (!snap->has_simctl) {
                        cui_column(ui, .id = "ios-no-xcode", .width = CUI_FILL, .pad = 14, .gap = 8,
                                   .radius = 8.0f, .bg = CUI_COLOR_SURFACE,
                                   .border = 1.0f, .border_color = bdr,
                                   .align = CUI_ALIGN_CENTER) {
                            mcode_ui_draw_smartphone_icon(ui, "ios-nox-ic", 24.0f, CUI_COLOR_TEXT_MUTED);
                            cui_text(ui, "Xcode Simulator Not Detected", .font = CUI_FONT_MEDIUM,
                                     .size = 13.0f, .color = CUI_COLOR_FOREGROUND,
                                     .align = CUI_TEXT_CENTER);
                            cui_text(ui, "Install Xcode and select it with xcode-select to boot iOS Simulators and capture live frames.",
                                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                                     .align = CUI_TEXT_CENTER);
                            if (cui_button(ui, "Recheck###ios-recheck", .variant = CUI_BUTTON_SECONDARY,
                                           .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW)) {
                                mcode_ios_refresh(iu->mgr);
                            }
                        }
                    } else if (snap->device_count > 0) {
                        cui_column(ui, .width = CUI_FILL, .gap = 4) {
                            cui_text(ui, "iOS Simulators", .font = CUI_FONT_MEDIUM,
                                     .size = 12.5f, .color = CUI_COLOR_FOREGROUND);
                            cui_text(ui, "Boot a simulator to preview live frames, toggle dark mode, stream logs, and send screenshots to chat.",
                                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED);
                        }
                        int limit = snap->device_count < 16 ? snap->device_count : 16;
                        for (int i = 0; i < limit; ++i) {
                            const mcode_ios_device *d = &snap->devices[i];
                            cui_push_id(ui, d->udid);
                            cui_id did = cui_make_id(ui, "ios-sim-card");
                            bool dhov = !hover_blocked && ios_pt_in_rect(cui_get_rect(ui, did), mp);
                            bool dclk = cui_card_begin(ui, &(cui_card_opts){
                                .id = "ios-sim-card",
                                .dir = CUI_ROW, .align = CUI_ALIGN_CENTER,
                                .width = CUI_FILL, .pad_x = 10, .pad_y = 8, .gap = 8,
                                .hoverable = true, .radius = 7.0f, .border = 1.0f,
                                .border_color = dhov ? cui_color_of(ui, CUI_COLOR_ACCENT) : bdr,
                                .bg = dhov ? cui_mix(cui_color_of(ui, CUI_COLOR_SURFACE),
                                                     cui_color_of(ui, CUI_COLOR_FOREGROUND),
                                                     dark ? 0.05f : 0.03f)
                                           : cui_color_of(ui, CUI_COLOR_SURFACE),
                            });
                            mcode_ui_draw_smartphone_icon(ui, "ios-sim-ic", 16.0f, CUI_COLOR_TEXT_SECONDARY);
                            cui_column(ui, .width = CUI_FILL, .gap = 1) {
                                cui_text(ui, d->name, .font = CUI_FONT_MEDIUM, .size = 12.5f,
                                         .color = CUI_COLOR_FOREGROUND, .nowrap = true);
                                cui_text(ui, d->runtime[0] ? d->runtime : "iOS Simulator",
                                         .size = 11.0f, .color = CUI_COLOR_TEXT_MUTED,
                                         .nowrap = true);
                            }
                            cui_icon(ui, CUI_ICON_PLAY, 13.0f,
                                     dhov ? CUI_COLOR_ACCENT : CUI_COLOR_TEXT_MUTED);
                            cui_card_end(ui);
                            if (dclk && !hover_blocked) {
                                (void)mcode_ios_boot_device(iu->mgr, d->udid);
                            }
                            cui_pop_id(ui);
                        }
                    } else {
                        cui_column(ui, .id = "ios-no-devices", .width = CUI_FILL, .pad = 14, .gap = 8,
                                   .radius = 8.0f, .bg = CUI_COLOR_SURFACE,
                                   .border = 1.0f, .border_color = bdr,
                                   .align = CUI_ALIGN_CENTER) {
                            mcode_ui_draw_smartphone_icon(ui, "ios-nodev-ic", 24.0f, CUI_COLOR_TEXT_MUTED);
                            cui_text(ui, "No iOS Simulators Available", .font = CUI_FONT_MEDIUM,
                                     .size = 13.0f, .color = CUI_COLOR_FOREGROUND,
                                     .align = CUI_TEXT_CENTER);
                            cui_text(ui, "Download an iOS Simulator runtime in Xcode → Settings → Platforms.",
                                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                                     .align = CUI_TEXT_CENTER);
                            if (cui_button(ui, "Refresh###ios-refresh-empty", .variant = CUI_BUTTON_SECONDARY,
                                           .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW)) {
                                mcode_ios_refresh(iu->mgr);
                            }
                        }
                    }
                }
            }
        }

        /* Bottom controls bar when connected */
        if (snap->connected) {
            cui_separator(ui);
            cui_row(ui, .id = "ios-controls", .width = CUI_FILL, .height = CUI_PX(38),
                    .pad_left = 8, .pad_right = 8, .gap = 4,
                    .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                if (snap->has_hid) {
                    if (ios_draw_ctrl_icon_btn(ui, "ios-btn-home", CUI_ICON_HOUSE,
                                               28.0f, 12.5f, false, false, false, hover_blocked,
                                               "Home Button")) {
                        mcode_ios_press_home(iu->mgr);
                    }
                    if (ios_draw_ctrl_icon_btn(ui, "ios-btn-lock", CUI_ICON_LOCK,
                                               28.0f, 12.0f, false, false, false, hover_blocked,
                                               "Lock / Wake Button")) {
                        mcode_ios_press_lock(iu->mgr);
                    }
                }
                bool is_dark = (snap->appearance == MCODE_IOS_APPEARANCE_DARK);
                if (ios_draw_ctrl_icon_btn(ui, "ios-btn-theme",
                                           is_dark ? CUI_ICON_SUN : CUI_ICON_MOON,
                                           28.0f, 12.5f, is_dark, false, false, hover_blocked,
                                           is_dark ? "Switch Simulator to Light Mode"
                                                   : "Switch Simulator to Dark Mode")) {
                    (void)mcode_ios_toggle_appearance(iu->mgr);
                }
                if (ios_draw_ctrl_icon_btn(ui, "ios-btn-open-sim", CUI_ICON_EXTERNAL_LINK,
                                           28.0f, 12.5f, false, false, false, hover_blocked,
                                           "Open Simulator.app Window")) {
                    (void)mcode_ios_open_simulator_app(iu->mgr);
                }
                if (ios_draw_ctrl_icon_btn(ui, "ios-btn-pause",
                                           snap->paused ? CUI_ICON_PLAY : CUI_ICON_PAUSE,
                                           28.0f, 12.0f, snap->paused, false, false, hover_blocked,
                                           snap->paused ? "Resume Live Preview" : "Pause Live Preview")) {
                    mcode_ios_set_paused(iu->mgr, !snap->paused);
                }
                if (ios_draw_ctrl_icon_btn(ui, "ios-btn-shot", CUI_ICON_CAMERA,
                                           28.0f, 12.5f, false, !iu->last_rgba, false, hover_blocked,
                                           "Attach Screenshot to Chat")) {
                    (void)attach_ios_screenshot_to_chat(app, ui, iu);
                }
                if (ios_draw_ctrl_icon_btn(ui, "ios-btn-logs", CUI_ICON_TERMINAL,
                                           28.0f, 12.5f, iu->log_open, false, false, hover_blocked,
                                           iu->log_open ? "Hide Simulator Logs" : "Show Simulator Logs")) {
                    iu->log_open = !iu->log_open;
                    mcode_ios_set_log_enabled(iu->mgr, iu->log_open);
                    if (iu->log_open) {
                        iu->log_cache_gen = (uint64_t)-1;
                        iu->log_scroll_frames = 2;
                    }
                }
            }
        }
    }
}
