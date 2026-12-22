#include "mcode_ui_internal.h"
#include "mcode_android.h"
#include "platform.h"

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

struct mcode_android_ui {
    mcode_android_mgr *mgr;
    mcode_android_snapshot snap;

    cui_texture tex;
    cui_texture retired_tex;
    uint64_t retired_frame;
    uint64_t tex_gen;
    int tex_w;
    int tex_h;
    int dev_w;
    int dev_h;
    unsigned char *last_rgba;

    bool dragging;
    cui_vec2 drag_start_pt;
    cui_vec2 drag_cur_pt;
    int last_sent_dx;
    int last_sent_dy;

    bool wheel_touch_active;
    cui_vec2 wheel_pt;
    int wheel_dx;
    int wheel_dy;
    double wheel_last_at;
    double last_wheel_at;

    cui_vec2 tap_pt;
    double tap_at;
    bool wakeup_bound;
};

static bool pt_in_rect(cui_rect r, cui_vec2 p) {
    return r.w > 0.0f && r.h > 0.0f &&
           p.x >= r.x && p.x <= r.x + r.w &&
           p.y >= r.y && p.y <= r.y + r.h;
}

static cui_color android_hover_bg(cui_ctx *ui, float alpha) {
    return cui_mix(mcode_ui_chrome_bg(ui), cui_color_of(ui, CUI_COLOR_FOREGROUND), alpha);
}

void mcode_ui_draw_smartphone_icon(cui_ctx *ui, const char *id, float size, cui_color color) {
    (void)id;
    float h = size >= 12.0f ? size : 12.0f;
    float w = floorf(h * 0.68f + 0.5f);
    if (w < 8.0f) w = 8.0f;
    float rad = h >= 18.0f ? 3.2f : 2.0f;
    float bw = h >= 18.0f ? 1.5f : 1.25f;
    float bar_w = floorf(w * 0.44f + 0.5f);
    if (bar_w < 3.0f) bar_w = 3.0f;
    cui_box(ui, .width = CUI_PX(size), .height = CUI_PX(size),
            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        cui_column(ui, .width = CUI_PX(w), .height = CUI_PX(h),
                   .radius = rad, .border = bw, .border_color = color,
                   .bg = CUI_RGBA(0x00000001u),
                   .pad_bottom = h >= 18.0f ? 2.5f : 1.8f,
                   .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_END) {
            cui_box(ui, .width = CUI_PX(bar_w), .height = CUI_PX(bw),
                    .radius = bw * 0.5f, .bg = color) {}
        }
    }
}

static mcode_android_ui *ensure_android_ui(mcode_app *app) {
    if (!app) return NULL;
    if (!app->android_ui) {
        mcode_android_ui *au = (mcode_android_ui *)calloc(1, sizeof *au);
        if (!au) return NULL;
        au->mgr = mcode_android_create();
        if (!au->mgr) {
            free(au);
            return NULL;
        }
        if (cui_app_ui(NULL)) {
            mcode_android_set_wakeup(au->mgr, cui_app_native_window(NULL), cui_app_backend(NULL));
            au->wakeup_bound = true;
        }
        app->android_ui = au;
    }
    return app->android_ui;
}

static void retire_texture(mcode_android_ui *au, cui_ctx *ui, cui_texture tex) {
    if (!au || !tex) return;
    if (au->retired_tex && ui) {
        cui_image_destroy(ui, au->retired_tex);
        au->retired_tex = 0;
    }
    au->retired_tex = tex;
    au->retired_frame = ui ? cui_frame_count(ui) : 0;
}

static void compute_phone_rects(cui_rect canvas_r, int dev_w, int dev_h,
                                cui_rect *out_bezel, cui_rect *out_screen) {
    float pad_x = 12.0f;
    float pad_y = 10.0f;
    float bezel = 6.0f;
    float avail_w = canvas_r.w - 2.0f * (pad_x + bezel);
    float avail_h = canvas_r.h - 2.0f * (pad_y + bezel);
    if (avail_w < 40.0f) avail_w = 40.0f;
    if (avail_h < 60.0f) avail_h = 60.0f;

    float aspect = (dev_w > 0 && dev_h > 0) ? ((float)dev_w / (float)dev_h) : (9.0f / 19.5f);
    float sw = avail_w;
    float sh = sw / aspect;
    if (sh > avail_h) {
        sh = avail_h;
        sw = sh * aspect;
    }
    float sx = floorf(canvas_r.x + (canvas_r.w - sw) * 0.5f);
    float sy = floorf(canvas_r.y + (canvas_r.h - sh) * 0.5f);
    if (out_screen) *out_screen = (cui_rect){ sx, sy, sw, sh };
    if (out_bezel) {
        *out_bezel = (cui_rect){ sx - bezel, sy - bezel, sw + 2.0f * bezel, sh + 2.0f * bezel };
    }
}

static void map_point_to_device(cui_rect screen_r, cui_vec2 pt, int dev_w, int dev_h,
                                int screen_rotation, int *out_x, int *out_y) {
    float u = (screen_r.w > 0.0f) ? (pt.x - screen_r.x) / screen_r.w : 0.5f;
    float v = (screen_r.h > 0.0f) ? (pt.y - screen_r.y) / screen_r.h : 0.5f;
    if (u < 0.0f) u = 0.0f;
    if (u > 1.0f) u = 1.0f;
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;

    /* Transform display-space (u, v) back to natural (unrotated) panel coordinates */
    float nu = u, nv = v;
    if (screen_rotation == 1) {       /* LANDSCAPE (90 deg CCW) */
        nu = 1.0f - v;
        nv = u;
    } else if (screen_rotation == 2) { /* REVERSE_PORTRAIT (180 deg) */
        nu = 1.0f - u;
        nv = 1.0f - v;
    } else if (screen_rotation == 3) { /* REVERSE_LANDSCAPE (270 deg CCW) */
        nu = v;
        nv = 1.0f - u;
    }

    int max_x = dev_w > 1 ? dev_w - 1 : 0;
    int max_y = dev_h > 1 ? dev_h - 1 : 0;
    if (out_x) *out_x = (int)floorf(nu * (float)max_x + 0.5f);
    if (out_y) *out_y = (int)floorf(nv * (float)max_y + 0.5f);
}

static bool draw_ctrl_icon_btn(cui_ctx *ui, const char *id, const char *icon,
                               float size, float icon_sz, bool active, bool disabled,
                               bool danger_hover, bool hover_blocked, const char *tooltip) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_id cid = cui_make_id(ui, id);
    cui_rect r = cui_get_rect(ui, cid);
    bool hov = !disabled && !hover_blocked && pt_in_rect(r, cui_mouse_pos(ui));

    cui_color bg = CUI_RGBA(0x00000001u);
    cui_color fg = disabled
        ? cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.30f)
        : (active ? cui_color_of(ui, CUI_COLOR_ACCENT)
                  : (hov ? (danger_hover ? cui_color_of(ui, CUI_COLOR_DANGER)
                                         : cui_color_of(ui, CUI_COLOR_FOREGROUND))
                         : cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY)));
    if (active) {
        cui_color acc = cui_color_of(ui, CUI_COLOR_ACCENT);
        bg = cui_mix(mcode_ui_chrome_bg(ui), acc, hov ? (dark ? 0.28f : 0.20f)
                                                      : (dark ? 0.20f : 0.13f));
    } else if (hov) {
        bg = danger_hover
            ? cui_mix(mcode_ui_chrome_bg(ui), cui_color_of(ui, CUI_COLOR_DANGER),
                      dark ? 0.20f : 0.12f)
            : android_hover_bg(ui, dark ? 0.11f : 0.07f);
    }

    bool clk = cui_card_begin(ui, &(cui_card_opts){
        .id = id,
        .width = CUI_PX(size),
        .height = CUI_PX(size),
        .pad = 1,
        .hoverable = !disabled,
        .border = -1.0f,
        .radius = 6.0f,
        .bg = bg,
    });
    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        cui_icon(ui, icon, icon_sz, fg);
    }
    cui_card_end(ui);
    if (tooltip && !hover_blocked) cui_tooltip(ui, tooltip);
    return !disabled && !hover_blocked && clk;
}

typedef struct {
    cui_texture tex;
    int tex_w;
    int tex_h;
    int dev_w;
    int dev_h;
    int screen_rotation;
    int corner_radii[4]; /* TL, TR, BR, BL in natural display pixels */
    bool focused;
    bool paused;
    bool using_grpc;
    bool dragging;
    cui_vec2 drag_start;
    cui_vec2 drag_cur;
    bool show_tap;
    cui_vec2 tap_pt;
    float tap_alpha;
} viewport_paint_data;

static void compute_device_corners(const viewport_paint_data *p, cui_rect screen_r,
                                   float bezel_w, cui_corners *out_screen,
                                   cui_corners *out_bezel) {
    float short_screen = screen_r.w < screen_r.h ? screen_r.w : screen_r.h;
    int short_dev = (p->dev_w > 0 && p->dev_h > 0)
        ? (p->dev_w < p->dev_h ? p->dev_w : p->dev_h)
        : 0;
    float scale = (short_dev > 0) ? (short_screen / (float)short_dev) : 0.0f;
    float max_r = short_screen * 0.5f;

    /* Rotate natural (TL, TR, BR, BL) corner radii into current display orientation */
    int r[4] = { p->corner_radii[0], p->corner_radii[1],
                 p->corner_radii[2], p->corner_radii[3] };
    int rot_r[4];
    if (p->screen_rotation == 1) {       /* 90 deg CCW: TR->TL, BR->TR, BL->BR, TL->BL */
        rot_r[0] = r[1]; rot_r[1] = r[2]; rot_r[2] = r[3]; rot_r[3] = r[0];
    } else if (p->screen_rotation == 2) { /* 180 deg */
        rot_r[0] = r[2]; rot_r[1] = r[3]; rot_r[2] = r[0]; rot_r[3] = r[1];
    } else if (p->screen_rotation == 3) { /* 270 deg CCW */
        rot_r[0] = r[3]; rot_r[1] = r[0]; rot_r[2] = r[1]; rot_r[3] = r[2];
    } else {
        rot_r[0] = r[0]; rot_r[1] = r[1]; rot_r[2] = r[2]; rot_r[3] = r[3];
    }

    float sr[4], br[4];
    for (int i = 0; i < 4; ++i) {
        if (rot_r[i] > 0 && scale > 0.0f) {
            float v = (float)rot_r[i] * scale;
            if (v < 2.0f) v = 2.0f;
            if (v > max_r) v = max_r;
            sr[i] = v;
        } else {
            /* Square-cornered or unknown device: avoid clipping status bar or corner UI */
            sr[i] = 2.0f;
        }
        br[i] = sr[i] + bezel_w;
    }
    *out_screen = (cui_corners){ sr[0], sr[1], sr[2], sr[3] };
    *out_bezel  = (cui_corners){ br[0], br[1], br[2], br[3] };
}

static void paint_android_viewport(cui_ctx *ui, cui_rect rect, void *user) {
    const viewport_paint_data *p = (const viewport_paint_data *)user;
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);

    cui_rect bezel_r, screen_r;
    compute_phone_rects(rect, p->tex_w, p->tex_h, &bezel_r, &screen_r);

    float bezel_w = (bezel_r.w - screen_r.w) * 0.5f;
    cui_corners screen_c, bezel_c;
    compute_device_corners(p, screen_r, bezel_w, &screen_c, &bezel_c);

    cui_color shadow_col = (cui_color){ 0, 0, 0, dark ? 110 : 48 };
    cui_draw_shadow(ui, bezel_r, bezel_c, 14.0f, 0.0f,
                    (cui_vec2){ 0.0f, 4.0f }, shadow_col);

    /* Pure black OLED bezel blends seamlessly with Android's per-device corner mask */
    cui_color bezel_fill = (cui_color){ 0, 0, 0, 255 };
    cui_color bezel_bdr = p->focused
        ? cui_color_of(ui, CUI_COLOR_ACCENT)
        : (dark ? (cui_color){ 255, 255, 255, 42 } : (cui_color){ 15, 18, 24, 64 });
    cui_draw_rect_border(ui, bezel_r, bezel_c, bezel_fill, bezel_bdr,
                         p->focused ? 1.5f : 1.0f);

    /* Screen background & live texture */
    cui_draw_rect(ui, screen_r, screen_c, (cui_color){ 0, 0, 0, 255 });
    if (p->tex) {
        cui_color tint = p->paused
            ? (cui_color){ 200, 205, 215, 255 }
            : (cui_color){ 255, 255, 255, 255 };
        cui_draw_image(ui, p->tex, screen_r, (cui_rect){ 0.0f, 0.0f, 1.0f, 1.0f },
                       screen_c, tint);
    }

    /* Visual touch feedback */
    cui_color acc = cui_color_of(ui, CUI_COLOR_ACCENT);
    if (p->dragging) {
        if (!p->using_grpc) {
            float dx = p->drag_cur.x - p->drag_start.x;
            float dy = p->drag_cur.y - p->drag_start.y;
            if (dx * dx + dy * dy >= 36.0f) {
                cui_draw_line(ui, p->drag_start, p->drag_cur, 2.5f, cui_alpha(acc, 0.72f));
                cui_draw_circle(ui, p->drag_start, 4.0f, cui_alpha(acc, 0.55f));
            }
        }
        cui_draw_circle(ui, p->drag_cur, 7.5f, cui_alpha(acc, 0.24f));
        cui_draw_circle(ui, p->drag_cur, 3.5f, cui_alpha(acc, 0.72f));
    } else if (!p->using_grpc && p->show_tap && p->tap_alpha > 0.02f) {
        cui_draw_circle(ui, p->tap_pt, 10.0f, cui_alpha(acc, 0.30f * p->tap_alpha));
        cui_draw_circle(ui, p->tap_pt, 4.5f, cui_alpha(acc, 0.75f * p->tap_alpha));
    }

    /* Subtle "Paused" pill when stream is paused */
    if (p->paused) {
        float pw = 66.0f, ph = 22.0f;
        cui_rect pill = {
            screen_r.x + (screen_r.w - pw) * 0.5f,
            screen_r.y + 10.0f,
            pw, ph
        };
        cui_draw_rect_border(ui, pill, CUI_CORNERS(11.0f),
                             (cui_color){ 14, 16, 20, 210 },
                             (cui_color){ 255, 255, 255, 45 }, 1.0f);
        cui_draw_text(ui, CUI_FONT_MEDIUM, 11.0f,
                      (cui_vec2){ pill.x + 14.0f, pill.y + 5.0f },
                      (cui_color){ 245, 247, 250, 255 }, "Paused", 6);
    }
}

static bool attach_emulator_screenshot_to_chat(mcode_app *app, cui_ctx *ui, mcode_android_ui *au) {
    if (!app || !au || !au->last_rgba || au->tex_w <= 0 || au->tex_h <= 0) return false;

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
    mcode_gen_id(id, sizeof id, "android");
    char path[MCODE_PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/%s.png", img_dir, id);
    if (n <= 0 || (size_t)n >= sizeof path) return false;

    if (!cui_write_png(path, au->last_rgba, au->tex_w, au->tex_h, au->tex_w * 4)) {
        if (ui) {
            app_chrome_notify(app->chrome, ui, "Could not save emulator screenshot.", CUI_TONE_DANGER);
        }
        return false;
    }

    mcode_thread *thread = mcode_store_selected_thread(&app->store);
    if (thread) {
        bool was_img = false;
        if (mcode_ui_attach_composer_path(app, ui, thread, path, &was_img)) {
            if (ui) {
                app_chrome_notify(app->chrome, ui,
                                  "Emulator screenshot attached to chat.", CUI_TONE_SUCCESS);
            }
            return true;
        }
    }
    if (ui) {
        app_chrome_notify(app->chrome, ui, "Saved emulator screenshot.", CUI_TONE_INFO);
    }
    return true;
}

static const mcode_android_device *find_selected_device(const mcode_android_snapshot *snap) {
    if (!snap || !snap->selected_serial[0]) return NULL;
    for (int i = 0; i < snap->device_count; ++i) {
        if (strcmp(snap->devices[i].serial, snap->selected_serial) == 0) {
            return &snap->devices[i];
        }
    }
    return NULL;
}

static void draw_device_picker_popover(mcode_app *app, cui_ctx *ui, mcode_android_ui *au) {
    const mcode_android_snapshot *snap = &au->snap;
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_vec2 mp = cui_mouse_pos(ui);
    bool close_pop = false;

    cui_popover(ui, "an-dev-pop", .placement = CUI_PLACE_BOTTOM_START,
                .width = 250, .pad = 6, .gap = 4) {
        cui_column(ui, .width = CUI_FILL, .gap = 2) {
            if (snap->device_count > 0) {
                cui_box(ui, .pad_x = 8, .pad_top = 3, .pad_bottom = 2) {
                    cui_text(ui, "Connected Devices", .font = CUI_FONT_MEDIUM, .size = 11.0f,
                             .color = CUI_COLOR_TEXT_MUTED);
                }
                for (int i = 0; i < snap->device_count; ++i) {
                    const mcode_android_device *d = &snap->devices[i];
                    bool is_sel = (strcmp(d->serial, snap->selected_serial) == 0);
                    cui_push_id_int(ui, i);
                    cui_id row_id = cui_make_id(ui, "an-pop-dev");
                    bool hov = pt_in_rect(cui_get_rect(ui, row_id), mp);
                    cui_color row_bg = is_sel
                        ? cui_mix(cui_color_of(ui, CUI_COLOR_SURFACE),
                                  cui_color_of(ui, CUI_COLOR_ACCENT), dark ? 0.20f : 0.12f)
                        : (hov ? cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.07f)
                               : CUI_RGBA(0x00000001u));
                    bool clk = cui_card_begin(ui, &(cui_card_opts){
                        .id = "an-pop-dev",
                        .dir = CUI_ROW,
                        .align = CUI_ALIGN_CENTER,
                        .width = CUI_FILL,
                        .pad_x = 8,
                        .pad_y = 6,
                        .gap = 7,
                        .hoverable = true,
                        .border = -1.0f,
                        .radius = 6.0f,
                        .bg = row_bg,
                    });
                    cui_color dot_col = (d->state == MCODE_ANDROID_DEV_ONLINE)
                        ? cui_color_of(ui, CUI_COLOR_SUCCESS)
                        : cui_color_of(ui, CUI_COLOR_WARNING);
                    cui_icon(ui, CUI_ICON_CIRCLE_DOT, 10.0f, dot_col);
                    cui_column(ui, .width = CUI_FILL, .gap = 1) {
                        cui_text(ui, d->model[0] ? d->model : d->serial,
                                 .font = is_sel ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                                 .size = 12.0f, .color = CUI_COLOR_FOREGROUND, .nowrap = true);
                        const char *st_str = (d->state == MCODE_ANDROID_DEV_ONLINE) ? "Online"
                                           : (d->state == MCODE_ANDROID_DEV_UNAUTHORIZED) ? "Unauthorized"
                                           : "Offline";
                        char sub[128];
                        snprintf(sub, sizeof sub, "%s  \xc2\xb7  %s", d->serial, st_str);
                        cui_text(ui, sub, .size = 10.5f, .color = CUI_COLOR_TEXT_MUTED,
                                 .nowrap = true);
                    }
                    if (is_sel) {
                        cui_icon(ui, CUI_ICON_CHECK, 12.0f, CUI_COLOR_ACCENT);
                    }
                    cui_card_end(ui);
                    if (clk) {
                        mcode_android_select_device(au->mgr, d->serial);
                        close_pop = true;
                    }
                    cui_pop_id(ui);
                }
            }

            if (snap->avd_count > 0) {
                if (snap->device_count > 0) cui_separator(ui);
                cui_box(ui, .pad_x = 8, .pad_top = 3, .pad_bottom = 2) {
                    cui_text(ui, "Launch Virtual Device (AVD)", .font = CUI_FONT_MEDIUM,
                             .size = 11.0f, .color = CUI_COLOR_TEXT_MUTED);
                }
                for (int i = 0; i < snap->avd_count; ++i) {
                    const mcode_android_avd *a = &snap->avds[i];
                    bool is_running = false;
                    for (int di = 0; di < snap->device_count; ++di) {
                        if (snap->devices[di].is_emulator &&
                            snap->devices[di].avd_name[0] &&
                            strcmp(snap->devices[di].avd_name, a->name) == 0) {
                            is_running = true;
                            break;
                        }
                    }
                    cui_push_id_int(ui, i);
                    cui_id row_id = cui_make_id(ui, "an-pop-avd");
                    bool hov = pt_in_rect(cui_get_rect(ui, row_id), mp);
                    bool clk = cui_card_begin(ui, &(cui_card_opts){
                        .id = "an-pop-avd",
                        .dir = CUI_ROW,
                        .align = CUI_ALIGN_CENTER,
                        .width = CUI_FILL,
                        .pad_x = 8,
                        .pad_y = 6,
                        .gap = 7,
                        .hoverable = true,
                        .border = -1.0f,
                        .radius = 6.0f,
                        .bg = hov ? cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.07f)
                                  : CUI_RGBA(0x00000001u),
                    });
                    cui_icon(ui, is_running ? CUI_ICON_CIRCLE_DOT : CUI_ICON_PLAY, 11.0f,
                             is_running ? CUI_COLOR_SUCCESS : CUI_COLOR_TEXT_SECONDARY);
                    cui_text(ui, a->display_name[0] ? a->display_name : a->name,
                             .size = 12.0f, .color = CUI_COLOR_FOREGROUND,
                             .width = CUI_FILL, .nowrap = true);
                    if (is_running) {
                        cui_text(ui, "Running", .size = 10.5f, .color = CUI_COLOR_TEXT_MUTED,
                                 .nowrap = true);
                    }
                    cui_card_end(ui);
                    if (clk) {
                        mcode_android_launch_avd(au->mgr, a->name);
                        close_pop = true;
                    }
                    cui_pop_id(ui);
                }
            }

            if (snap->device_count == 0 && snap->avd_count == 0) {
                cui_box(ui, .pad_x = 8, .pad_y = 8) {
                    cui_text(ui, snap->has_adb
                                 ? "No running devices or AVDs found."
                                 : "Android SDK (adb) was not found.",
                             .size = 12.0f, .color = CUI_COLOR_TEXT_MUTED);
                }
            }

            cui_separator(ui);
            cui_id ref_id = cui_make_id(ui, "an-pop-refresh");
            bool rhov = pt_in_rect(cui_get_rect(ui, ref_id), mp);
            bool rclk = cui_card_begin(ui, &(cui_card_opts){
                .id = "an-pop-refresh",
                .dir = CUI_ROW,
                .align = CUI_ALIGN_CENTER,
                .width = CUI_FILL,
                .pad_x = 8,
                .pad_y = 6,
                .gap = 7,
                .hoverable = true,
                .border = -1.0f,
                .radius = 6.0f,
                .bg = rhov ? cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.07f)
                           : CUI_RGBA(0x00000001u),
            });
            cui_icon(ui, CUI_ICON_REFRESH_CW, 12.0f, CUI_COLOR_TEXT_SECONDARY);
            cui_text(ui, "Rescan Devices & AVDs", .size = 12.0f, .color = CUI_COLOR_FOREGROUND,
                     .width = CUI_FILL, .nowrap = true);
            cui_card_end(ui);
            if (rclk) {
                mcode_android_refresh(au->mgr);
                close_pop = true;
            }
        }
    }
    if (close_pop) cui_popover_close(ui, "an-dev-pop");
    (void)app;
}

static void handle_viewport_input(mcode_android_ui *au, cui_ctx *ui,
                                  const cui_canvas_state *cs, cui_rect screen_r,
                                  bool hover_blocked) {
    if (!au || !au->mgr || !cs) return;
    bool interactive = au->snap.connected && au->dev_w > 0 && au->dev_h > 0 &&
                       !cs->covered && !hover_blocked;
    int rot = au->snap.screen_rotation;
    cui_vec2 mp = cui_mouse_pos(ui);

    if (interactive && cs->hovered && pt_in_rect(screen_r, mp)) {
        cui_set_cursor(ui, CUI_CURSOR_HAND);
    }

    /* Release any active virtual wheel-scroll finger when idle or interrupted */
    if (au->wheel_touch_active &&
        (!interactive || au->dragging || (cui_time(ui) - au->wheel_last_at) >= 0.09)) {
        mcode_android_touch_up(au->mgr, au->wheel_dx, au->wheel_dy);
        au->wheel_touch_active = false;
    }

    if (interactive && cs->hovered && cui_mouse_clicked(ui, CUI_MOUSE_LEFT) &&
        pt_in_rect(screen_r, mp)) {
        if (au->wheel_touch_active) {
            mcode_android_touch_up(au->mgr, au->wheel_dx, au->wheel_dy);
            au->wheel_touch_active = false;
        }
        int dx = 0, dy = 0;
        map_point_to_device(screen_r, mp, au->dev_w, au->dev_h, rot, &dx, &dy);
        au->dragging = true;
        au->drag_start_pt = mp;
        au->drag_cur_pt = mp;
        au->last_sent_dx = dx;
        au->last_sent_dy = dy;
        mcode_android_touch_down(au->mgr, dx, dy);
        cui_set_focus(ui, cs->id);
        cui_request_redraw(ui);
    }

    if (au->dragging) {
        cui_vec2 clamped = mp;
        if (clamped.x < screen_r.x) clamped.x = screen_r.x;
        if (clamped.x > screen_r.x + screen_r.w) clamped.x = screen_r.x + screen_r.w;
        if (clamped.y < screen_r.y) clamped.y = screen_r.y;
        if (clamped.y > screen_r.y + screen_r.h) clamped.y = screen_r.y + screen_r.h;
        au->drag_cur_pt = clamped;

        int nx = au->last_sent_dx, ny = au->last_sent_dy;
        map_point_to_device(screen_r, clamped, au->dev_w, au->dev_h, rot, &nx, &ny);
        if (interactive && (nx != au->last_sent_dx || ny != au->last_sent_dy)) {
            au->last_sent_dx = nx;
            au->last_sent_dy = ny;
            mcode_android_touch_move(au->mgr, nx, ny);
            cui_request_redraw(ui);
        }

        if (!cui_mouse_down(ui, CUI_MOUSE_LEFT) || !interactive) {
            mcode_android_touch_up(au->mgr, au->last_sent_dx, au->last_sent_dy);
            float dpx = clamped.x - au->drag_start_pt.x;
            float dpy = clamped.y - au->drag_start_pt.y;
            if (dpx * dpx + dpy * dpy < 36.0f) {
                au->tap_pt = au->drag_start_pt;
                au->tap_at = cui_time(ui);
            }
            au->dragging = false;
            cui_request_redraw(ui);
        }
    }

    /* Smooth mouse wheel / trackpad scrolling */
    if (interactive && cs->wheel_hovered && !au->dragging) {
        cui_vec2 sd = cui_scroll_delta(ui);
        if (fabsf(sd.y) > 0.02f || fabsf(sd.x) > 0.02f) {
            cui_scroll_consume(ui);
            double now = cui_time(ui);
            if (au->snap.using_grpc) {
                if (!au->wheel_touch_active) {
                    cui_vec2 anchor = pt_in_rect(screen_r, mp)
                        ? mp
                        : (cui_vec2){ screen_r.x + screen_r.w * 0.5f,
                                      screen_r.y + screen_r.h * 0.5f };
                    /* Keep anchor comfortably inside middle 60% so scroll has room to travel */
                    float min_y = screen_r.y + screen_r.h * 0.22f;
                    float max_y = screen_r.y + screen_r.h * 0.78f;
                    if (anchor.y < min_y) anchor.y = min_y;
                    if (anchor.y > max_y) anchor.y = max_y;
                    au->wheel_pt = anchor;
                    map_point_to_device(screen_r, anchor, au->dev_w, au->dev_h, rot,
                                        &au->wheel_dx, &au->wheel_dy);
                    mcode_android_touch_down(au->mgr, au->wheel_dx, au->wheel_dy);
                    au->wheel_touch_active = true;
                }
                float step_y = sd.y * screen_r.h * 0.055f;
                float step_x = sd.x * screen_r.w * 0.055f;
                au->wheel_pt.y += step_y;
                au->wheel_pt.x += step_x;
                /* If virtual finger nears screen edge, lift & re-anchor for continuous scrolling */
                float edge_top = screen_r.y + screen_r.h * 0.10f;
                float edge_bot = screen_r.y + screen_r.h * 0.90f;
                if (au->wheel_pt.y < edge_top || au->wheel_pt.y > edge_bot) {
                    mcode_android_touch_up(au->mgr, au->wheel_dx, au->wheel_dy);
                    au->wheel_pt.y = screen_r.y + screen_r.h * 0.5f;
                    map_point_to_device(screen_r, au->wheel_pt, au->dev_w, au->dev_h, rot,
                                        &au->wheel_dx, &au->wheel_dy);
                    mcode_android_touch_down(au->mgr, au->wheel_dx, au->wheel_dy);
                    au->wheel_pt.y += step_y;
                }
                if (au->wheel_pt.x < screen_r.x + 8.0f) au->wheel_pt.x = screen_r.x + 8.0f;
                if (au->wheel_pt.x > screen_r.x + screen_r.w - 8.0f) au->wheel_pt.x = screen_r.x + screen_r.w - 8.0f;
                map_point_to_device(screen_r, au->wheel_pt, au->dev_w, au->dev_h, rot,
                                    &au->wheel_dx, &au->wheel_dy);
                mcode_android_touch_move(au->mgr, au->wheel_dx, au->wheel_dy);
                au->wheel_last_at = now;
            } else if (now - au->last_wheel_at >= 0.14) {
                int cx = au->dev_w / 2;
                int cy = au->dev_h / 2;
                if (pt_in_rect(screen_r, mp)) {
                    map_point_to_device(screen_r, mp, au->dev_w, au->dev_h, rot, &cx, &cy);
                }
                int span = au->dev_h / 5;
                if (span < 60) span = 60;
                int y1 = cy, y2 = cy;
                if (sd.y < 0.0f) {
                    y1 = cy + span / 2;
                    y2 = cy - span / 2;
                } else if (sd.y > 0.0f) {
                    y1 = cy - span / 2;
                    y2 = cy + span / 2;
                }
                if (y1 < 10) y1 = 10;
                if (y1 > au->dev_h - 10) y1 = au->dev_h - 10;
                if (y2 < 10) y2 = 10;
                if (y2 > au->dev_h - 10) y2 = au->dev_h - 10;
                if (y1 != y2) {
                    mcode_android_send_swipe(au->mgr, cx, y1, cx, y2, 160);
                    au->last_wheel_at = now;
                }
            }
        }
    }
    if (au->wheel_touch_active) {
        cui_request_wakeup(ui, 0.03f);
    }

    /* Keyboard forwarding when canvas is focused (never swallows Primary/Cmd shortcuts) */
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
                mcode_android_send_text(au->mgr, copy);
                cui_input_text_consume(ui);
            }

            static const struct { cui_key key; int code; } k_keys[] = {
                { CUI_KEY_ENTER,     66 },
                { CUI_KEY_BACKSPACE, 67 },
                { CUI_KEY_DELETE,   112 },
                { CUI_KEY_UP,        19 },
                { CUI_KEY_DOWN,      20 },
                { CUI_KEY_LEFT,      21 },
                { CUI_KEY_RIGHT,     22 },
            };
            for (size_t i = 0; i < sizeof k_keys / sizeof k_keys[0]; ++i) {
                if (cui_key_pressed(ui, k_keys[i].key)) {
                    cui_key_consume(ui, k_keys[i].key);
                    mcode_android_send_keyevent(au->mgr, k_keys[i].code);
                }
            }
            if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
                cui_key_consume(ui, CUI_KEY_ESCAPE);
                cui_set_focus(ui, 0);
            }
        }
    }
}

/* ---- Public UI Entry Points ---- */

void mcode_ui_open_android_emulator(mcode_app *app, cui_ctx *ui) {
    if (!app) return;
    mcode_android_ui *au = ensure_android_ui(app);
    if (!app->store.show_diff_panel) {
        app->store.show_diff_panel = true;
        mcode_ui_mark_dirty(app);
    }
    app->emulator_open = true;
    app->emulator_active = true;
    app->project_search_active = false;
    app->project_search_restore_focus = 0;
    if (au && au->mgr) {
        mcode_android_set_active(au->mgr, true);
        mcode_android_refresh(au->mgr);
    }
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_toggle_android_emulator(mcode_app *app, cui_ctx *ui) {
    if (!app) return;
    if (app->store.show_diff_panel && app->emulator_open && app->emulator_active) {
        app->emulator_open = false;
        app->emulator_active = false;
        if (app->android_ui && app->android_ui->mgr) {
            mcode_android_set_active(app->android_ui->mgr, false);
        }
        if (ui) cui_request_redraw(ui);
        return;
    }
    mcode_ui_open_android_emulator(app, ui);
}

bool mcode_ui_android_is_connected(const mcode_app *app) {
    if (!app || !app->android_ui) return false;
    return app->android_ui->snap.connected;
}

void mcode_ui_android_poll(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui || !app->android_ui) return;
    mcode_android_ui *au = app->android_ui;

    if (au->retired_tex && cui_frame_count(ui) != au->retired_frame) {
        cui_image_destroy(ui, au->retired_tex);
        au->retired_tex = 0;
    }

    bool visible = app->store.show_diff_panel && app->emulator_open && app->emulator_active;
    if (au->mgr) {
        if (!au->wakeup_bound && cui_app_ui(NULL)) {
            mcode_android_set_wakeup(au->mgr, cui_app_native_window(NULL), cui_app_backend(NULL));
            au->wakeup_bound = true;
        }
        mcode_android_set_active(au->mgr, visible);
        mcode_android_get_snapshot(au->mgr, &au->snap);

        if (au->snap.frame_gen != au->tex_gen) {
            if (!au->snap.has_frame) {
                if (au->tex) {
                    retire_texture(au, ui, au->tex);
                    au->tex = 0;
                }
                free(au->last_rgba);
                au->last_rgba = NULL;
                au->tex_w = au->tex_h = 0;
                au->dev_w = au->dev_h = 0;
                au->tex_gen = au->snap.frame_gen;
                cui_request_redraw(ui);
            } else {
                unsigned char *rgba = NULL;
                int fw = 0, fh = 0, dw = 0, dh = 0;
                uint64_t gen = 0;
                if (mcode_android_copy_frame(au->mgr, au->tex_gen,
                                             &rgba, &fw, &fh, &dw, &dh, &gen)) {
                    cui_texture ntex = cui_image_create(ui, fw, fh, rgba);
                    if (ntex) {
                        if (au->tex) retire_texture(au, ui, au->tex);
                        au->tex = ntex;
                        free(au->last_rgba);
                        au->last_rgba = rgba;
                        au->tex_w = fw;
                        au->tex_h = fh;
                        au->dev_w = dw;
                        au->dev_h = dh;
                        au->tex_gen = gen;
                        cui_request_redraw(ui);
                    } else {
                        free(rgba);
                    }
                }
            }
        }

        if (visible) {
            if (au->snap.launching || au->snap.refreshing) {
                cui_request_wakeup(ui, 0.12f);
            } else if (au->snap.connected && !au->snap.paused) {
                const char *be = cui_app_ui(NULL) ? cui_app_backend(NULL) : NULL;
                bool needs_poll = (!be || (strcmp(be, "cocoa") != 0 && strcmp(be, "win32") != 0));
                if (needs_poll) {
                    cui_request_wakeup(ui, au->snap.using_grpc ? 0.016f : 0.25f);
                } else if (!au->snap.using_grpc) {
                    cui_request_wakeup(ui, 0.25f);
                }
            }
        }
    }
}

void mcode_ui_android_begin_shutdown(mcode_app *app) {
    if (!app || !app->android_ui || !app->android_ui->mgr) return;
    mcode_android_set_wakeup(app->android_ui->mgr, NULL, NULL);
    mcode_android_begin_shutdown(app->android_ui->mgr);
}

void mcode_ui_android_shutdown(mcode_app *app) {
    if (!app || !app->android_ui) return;
    mcode_android_ui *au = app->android_ui;
    app->android_ui = NULL;
    if (au->mgr) {
        mcode_android_destroy(au->mgr);
        au->mgr = NULL;
    }
    free(au->last_rgba);
    au->last_rgba = NULL;
    free(au);
}

void mcode_ui_draw_android(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui) return;
    mcode_android_ui *au = ensure_android_ui(app);
    if (!au) return;

    const mcode_android_snapshot *snap = &au->snap;
    const mcode_android_device *sel_dev = find_selected_device(snap);
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    bool hover_blocked = mcode_ui_any_modal_open(app) || app->file_ctx_open;
    cui_vec2 mp = cui_mouse_pos(ui);
    cui_color bg = mcode_ui_chrome_bg(ui);
    cui_color inp_bg = mcode_ui_chrome_input_bg(ui);
    cui_color bdr = cui_color_of(ui, CUI_COLOR_BORDER);

    cui_column(ui, .id = "rs-android-panel", .width = CUI_FILL, .height = CUI_FILL,
               .bg = bg, .gap = 0) {
        /* Top toolbar: Device/AVD picker + Refresh + Stop/Start */
        cui_row(ui, .id = "an-toolbar", .width = CUI_FILL, .pad_left = 8, .pad_right = 8,
                .pad_top = 7, .pad_bottom = 7, .gap = 4, .align = CUI_ALIGN_CENTER) {
            cui_id dev_btn_id = cui_make_id(ui, "an-dev-picker");
            bool dev_hov = !hover_blocked && pt_in_rect(cui_get_rect(ui, dev_btn_id), mp);
            bool dev_open = cui_popover_is_open(ui, "an-dev-pop");
            bool dev_clk = cui_card_begin(ui, &(cui_card_opts){
                .id = "an-dev-picker",
                .dir = CUI_ROW,
                .align = CUI_ALIGN_CENTER,
                .width = CUI_FILL,
                .height = CUI_PX(28),
                .pad_x = 8,
                .pad_y = 4,
                .gap = 6,
                .hoverable = true,
                .radius = 6.0f,
                .border = 1.0f,
                .border_color = dev_open ? cui_color_of(ui, CUI_COLOR_ACCENT) : bdr,
                .bg = dev_hov ? cui_mix(inp_bg, cui_color_of(ui, CUI_COLOR_FOREGROUND),
                                        dark ? 0.06f : 0.03f)
                              : inp_bg,
            });
            if (snap->launching) {
                cui_spinner(ui, 11.0f);
            } else {
                cui_color dot_col = snap->connected
                    ? cui_color_of(ui, CUI_COLOR_SUCCESS)
                    : (sel_dev ? cui_color_of(ui, CUI_COLOR_WARNING)
                               : cui_color_of(ui, CUI_COLOR_TEXT_MUTED));
                cui_icon(ui, CUI_ICON_CIRCLE_DOT, 9.5f, dot_col);
            }
            char picker_lbl[140];
            if (snap->launching && snap->launching_avd[0]) {
                snprintf(picker_lbl, sizeof picker_lbl, "Starting %s...", snap->launching_avd);
            } else if (sel_dev) {
                snprintf(picker_lbl, sizeof picker_lbl, "%s",
                         sel_dev->model[0] ? sel_dev->model : sel_dev->serial);
            } else if (snap->avd_count > 0) {
                snprintf(picker_lbl, sizeof picker_lbl, "Select Device / AVD");
            } else if (!snap->has_adb) {
                snprintf(picker_lbl, sizeof picker_lbl, "Android SDK Not Found");
            } else {
                snprintf(picker_lbl, sizeof picker_lbl, "No Devices Running");
            }
            cui_text(ui, picker_lbl, .font = CUI_FONT_MEDIUM, .size = 12.0f,
                     .color = sel_dev ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY,
                     .width = CUI_FILL, .nowrap = true);
            cui_icon(ui, CUI_ICON_CHEVRON_DOWN, 12.0f, CUI_COLOR_TEXT_MUTED);
            cui_card_end(ui);
            if (sel_dev && !hover_blocked && !dev_open) {
                char tip[192];
                if (snap->using_grpc) {
                    if (snap->fps >= 1.0f) {
                        snprintf(tip, sizeof tip, "%s  \xc2\xb7  Direct gRPC stream (%.0f fps)",
                                 sel_dev->model[0] ? sel_dev->model : sel_dev->serial,
                                 snap->fps);
                    } else {
                        snprintf(tip, sizeof tip, "%s  \xc2\xb7  Direct gRPC stream",
                                 sel_dev->model[0] ? sel_dev->model : sel_dev->serial);
                    }
                } else {
                    snprintf(tip, sizeof tip, "%s  \xc2\xb7  ADB fallback",
                             sel_dev->model[0] ? sel_dev->model : sel_dev->serial);
                }
                cui_tooltip(ui, tip);
            }
            if (dev_clk && !hover_blocked) {
                cui_popover_toggle(ui, "an-dev-pop");
            }

            draw_device_picker_popover(app, ui, au);

            if (draw_ctrl_icon_btn(ui, "an-btn-refresh", CUI_ICON_REFRESH_CW, 26.0f, 12.0f,
                                   false, false, false, hover_blocked,
                                   "Refresh Devices & AVDs")) {
                mcode_android_refresh(au->mgr);
            }

            if (sel_dev && sel_dev->is_emulator && sel_dev->state == MCODE_ANDROID_DEV_ONLINE) {
                if (draw_ctrl_icon_btn(ui, "an-btn-stop", CUI_ICON_SQUARE, 26.0f, 11.0f,
                                       false, false, true, hover_blocked,
                                       "Stop Emulator")) {
                    mcode_android_stop_emulator(au->mgr, sel_dev->serial);
                }
            } else if (!snap->launching && !sel_dev && snap->avd_count > 0) {
                if (draw_ctrl_icon_btn(ui, "an-btn-quick-start", CUI_ICON_PLAY, 26.0f, 11.5f,
                                       false, false, false, hover_blocked,
                                       "Start First AVD")) {
                    mcode_android_launch_avd(au->mgr, snap->avds[0].name);
                }
            }
        }

        if (snap->error[0]) {
            cui_box(ui, .width = CUI_FILL, .pad_left = 8, .pad_right = 8, .pad_bottom = 6) {
                cui_row(ui, .width = CUI_FILL, .pad_x = 8, .pad_y = 6, .gap = 6,
                        .radius = 6.0f, .bg = CUI_COLOR_SURFACE,
                        .border = 1.0f, .border_color = CUI_COLOR_DANGER,
                        .align = CUI_ALIGN_START) {
                    cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 13.0f, CUI_COLOR_DANGER);
                    cui_text(ui, snap->error, .size = 11.5f, .color = CUI_COLOR_FOREGROUND,
                             .width = CUI_FILL);
                    if (draw_ctrl_icon_btn(ui, "an-err-close", CUI_ICON_X, 18.0f, 10.5f,
                                           false, false, false, hover_blocked, "Dismiss")) {
                        mcode_android_clear_error(au->mgr);
                    }
                }
            }
        }

        cui_separator(ui);

        /* Main viewport body */
        if (snap->connected && au->tex && au->tex_w > 0 && au->tex_h > 0) {
            double now = cui_time(ui);
            double tap_age = (au->tap_at > 0.0) ? (now - au->tap_at) : 99.0;
            bool show_tap = tap_age >= 0.0 && tap_age < 0.22;
            float tap_alpha = show_tap ? (1.0f - (float)(tap_age / 0.22)) : 0.0f;
            if (show_tap && !snap->using_grpc) cui_request_redraw(ui);

            cui_id vp_id = cui_make_id(ui, "an-viewport");
            cui_rect prev_vp = cui_get_rect(ui, vp_id);
            bool vp_focused = cui_is_focused(ui, vp_id);
            if (prev_vp.w > 60.0f && prev_vp.h > 100.0f) {
                mcode_android_set_viewport_hint(au->mgr,
                                                (int)(prev_vp.w * 2.0f),
                                                (int)(prev_vp.h * 2.0f));
            }

            viewport_paint_data vp = {
                .tex = au->tex,
                .tex_w = au->tex_w,
                .tex_h = au->tex_h,
                .dev_w = au->dev_w,
                .dev_h = au->dev_h,
                .screen_rotation = snap->screen_rotation,
                .corner_radii = { snap->corner_radii[0], snap->corner_radii[1],
                                  snap->corner_radii[2], snap->corner_radii[3] },
                .focused = vp_focused,
                .paused = snap->paused,
                .using_grpc = snap->using_grpc,
                .dragging = au->dragging,
                .drag_start = au->drag_start_pt,
                .drag_cur = au->drag_cur_pt,
                .show_tap = show_tap,
                .tap_pt = au->tap_pt,
                .tap_alpha = tap_alpha,
            };
            cui_canvas_opts copts = {
                .focusable = true,
                .text_input = true,
                .capture_wheel = true,
            };
            cui_canvas_state cs = cui_canvas_ex(ui, "an-viewport", CUI_FILL, CUI_FILL,
                                                paint_android_viewport, &vp, sizeof vp, &copts);
            cui_rect screen_r = { 0 };
            if (prev_vp.w > 0.0f && prev_vp.h > 0.0f) {
                compute_phone_rects(prev_vp, au->tex_w, au->tex_h, NULL, &screen_r);
                handle_viewport_input(au, ui, &cs, screen_r, hover_blocked);
            }
        } else if (snap->launching || (sel_dev && sel_dev->state == MCODE_ANDROID_DEV_ONLINE)) {
            cui_column(ui, .id = "an-booting-state", .width = CUI_FILL, .height = CUI_FILL,
                       .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                       .pad = 20, .gap = 10) {
                cui_spinner(ui, 22.0f);
                char msg[160];
                if (snap->launching && snap->launching_avd[0]) {
                    snprintf(msg, sizeof msg, "Starting %s...", snap->launching_avd);
                } else {
                    snprintf(msg, sizeof msg, "Connecting to %s...",
                             (sel_dev && sel_dev->model[0]) ? sel_dev->model : "emulator");
                }
                cui_text(ui, msg, .font = CUI_FONT_MEDIUM, .size = 13.0f,
                         .color = CUI_COLOR_FOREGROUND, .align = CUI_TEXT_CENTER);
                cui_text(ui, "Waiting for the first frame from Android.",
                         .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                         .align = CUI_TEXT_CENTER);
            }
        } else {
            /* Scrollable empty / AVD quick-launch / missing-SDK view */
            cui_scroll(ui, .id = "an-empty-scroll", .width = CUI_FILL, .height = CUI_FILL,
                       .fade_edges = true, .fade_color = bg) {
                cui_column(ui, .width = CUI_FILL, .pad = 14, .gap = 10) {
                    if (!snap->has_adb) {
                        cui_column(ui, .id = "an-no-sdk", .width = CUI_FILL, .pad = 14, .gap = 8,
                                   .radius = 8.0f, .bg = CUI_COLOR_SURFACE,
                                   .border = 1.0f, .border_color = bdr,
                                   .align = CUI_ALIGN_CENTER) {
                            mcode_ui_draw_smartphone_icon(ui, "an-nosdk-ic", 24.0f, CUI_COLOR_TEXT_MUTED);
                            cui_text(ui, "Android SDK Not Detected", .font = CUI_FONT_MEDIUM,
                                     .size = 13.0f, .color = CUI_COLOR_FOREGROUND,
                                     .align = CUI_TEXT_CENTER);
                            cui_text(ui, "Install Android Platform Tools (adb) or set ANDROID_HOME, then recheck.",
                                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                                     .align = CUI_TEXT_CENTER);
                            if (cui_button(ui, "Recheck SDK", .variant = CUI_BUTTON_SECONDARY,
                                           .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW)) {
                                mcode_android_refresh(au->mgr);
                            }
                        }
                    } else if (sel_dev && sel_dev->state == MCODE_ANDROID_DEV_UNAUTHORIZED) {
                        cui_column(ui, .width = CUI_FILL, .pad = 14, .gap = 8,
                                   .radius = 8.0f, .bg = CUI_COLOR_SURFACE,
                                   .border = 1.0f, .border_color = CUI_COLOR_WARNING,
                                   .align = CUI_ALIGN_CENTER) {
                            cui_icon(ui, CUI_ICON_SHIELD, 20.0f, CUI_COLOR_WARNING);
                            cui_text(ui, "Authorize USB Debugging", .font = CUI_FONT_MEDIUM,
                                     .size = 13.0f, .color = CUI_COLOR_FOREGROUND,
                                     .align = CUI_TEXT_CENTER);
                            cui_text(ui, "Accept the RSA debugging prompt on the Android device, then refresh.",
                                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                                     .align = CUI_TEXT_CENTER);
                            if (cui_button(ui, "Refresh", .variant = CUI_BUTTON_SECONDARY,
                                           .size = CUI_SIZE_SM)) {
                                mcode_android_refresh(au->mgr);
                            }
                        }
                    } else if (snap->avd_count > 0) {
                        cui_column(ui, .width = CUI_FILL, .gap = 4) {
                            cui_text(ui, "Virtual Devices", .font = CUI_FONT_MEDIUM,
                                     .size = 12.5f, .color = CUI_COLOR_FOREGROUND);
                            cui_text(ui, "Start an emulator embedded here, or connect any running emulator / USB device.",
                                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED);
                        }
                        for (int i = 0; i < snap->avd_count; ++i) {
                            const mcode_android_avd *a = &snap->avds[i];
                            cui_push_id_int(ui, i);
                            cui_id aid = cui_make_id(ui, "an-avd-card");
                            bool ahov = !hover_blocked && pt_in_rect(cui_get_rect(ui, aid), mp);
                            bool aclk = cui_card_begin(ui, &(cui_card_opts){
                                .id = "an-avd-card",
                                .dir = CUI_ROW,
                                .align = CUI_ALIGN_CENTER,
                                .width = CUI_FILL,
                                .pad_x = 10,
                                .pad_y = 8,
                                .gap = 8,
                                .hoverable = true,
                                .radius = 7.0f,
                                .border = 1.0f,
                                .border_color = ahov ? cui_color_of(ui, CUI_COLOR_ACCENT) : bdr,
                                .bg = ahov ? cui_mix(cui_color_of(ui, CUI_COLOR_SURFACE),
                                                     cui_color_of(ui, CUI_COLOR_FOREGROUND),
                                                     dark ? 0.05f : 0.03f)
                                           : cui_color_of(ui, CUI_COLOR_SURFACE),
                            });
                            mcode_ui_draw_smartphone_icon(ui, "an-avd-ic", 16.0f, CUI_COLOR_TEXT_SECONDARY);
                            cui_column(ui, .width = CUI_FILL, .gap = 1) {
                                cui_text(ui, a->display_name[0] ? a->display_name : a->name,
                                         .font = CUI_FONT_MEDIUM, .size = 12.5f,
                                         .color = CUI_COLOR_FOREGROUND, .nowrap = true);
                                cui_text(ui, "Start headless emulator", .size = 11.0f,
                                         .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                            }
                            cui_icon(ui, CUI_ICON_PLAY, 13.0f,
                                     ahov ? CUI_COLOR_ACCENT : CUI_COLOR_TEXT_MUTED);
                            cui_card_end(ui);
                            if (aclk && !hover_blocked) {
                                mcode_android_launch_avd(au->mgr, a->name);
                            }
                            cui_pop_id(ui);
                        }
                    } else {
                        cui_column(ui, .id = "an-no-devices", .width = CUI_FILL, .pad = 14, .gap = 8,
                                   .radius = 8.0f, .bg = CUI_COLOR_SURFACE,
                                   .border = 1.0f, .border_color = bdr,
                                   .align = CUI_ALIGN_CENTER) {
                            mcode_ui_draw_smartphone_icon(ui, "an-nodev-ic", 24.0f, CUI_COLOR_TEXT_MUTED);
                            cui_text(ui, "No Android Emulators Found", .font = CUI_FONT_MEDIUM,
                                     .size = 13.0f, .color = CUI_COLOR_FOREGROUND,
                                     .align = CUI_TEXT_CENTER);
                            cui_text(ui, "Create an AVD in Android Studio or connect a device with USB debugging enabled.",
                                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                                     .align = CUI_TEXT_CENTER);
                            if (cui_button(ui, "Refresh", .variant = CUI_BUTTON_SECONDARY,
                                           .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW)) {
                                mcode_android_refresh(au->mgr);
                            }
                        }
                    }
                }
            }
        }

        /* Bottom hardware & preview controls bar when connected */
        if (snap->connected) {
            cui_separator(ui);
            cui_row(ui, .id = "an-controls", .width = CUI_FILL, .height = CUI_PX(38),
                    .pad_left = 8, .pad_right = 8, .gap = 2,
                    .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                if (draw_ctrl_icon_btn(ui, "an-btn-back", CUI_ICON_ARROW_LEFT, 28.0f, 13.0f,
                                       false, false, false, hover_blocked, "Back")) {
                    mcode_android_send_keyevent(au->mgr, 4);
                }
                if (draw_ctrl_icon_btn(ui, "an-btn-home", CUI_ICON_CIRCLE, 28.0f, 12.0f,
                                       false, false, false, hover_blocked, "Home")) {
                    mcode_android_send_keyevent(au->mgr, 3);
                }
                if (draw_ctrl_icon_btn(ui, "an-btn-recents", CUI_ICON_SQUARE, 28.0f, 11.5f,
                                       false, false, false, hover_blocked, "Recents")) {
                    mcode_android_send_keyevent(au->mgr, 187);
                }

                cui_box(ui, .pad_x = 5, .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                    cui_box(ui, .width = CUI_PX(1), .height = CUI_PX(16), .bg = bdr) {}
                }

                if (draw_ctrl_icon_btn(ui, "an-btn-rotate", CUI_ICON_ROTATE_CCW, 28.0f, 12.5f,
                                       snap->rotation != 0, false, false, hover_blocked,
                                       "Rotate Screen")) {
                    mcode_android_toggle_rotation(au->mgr);
                }
                if (draw_ctrl_icon_btn(ui, "an-btn-power", CUI_ICON_LOCK, 28.0f, 12.5f,
                                       false, false, false, hover_blocked, "Power / Wake")) {
                    mcode_android_send_keyevent(au->mgr, 26);
                }
                if (draw_ctrl_icon_btn(ui, "an-btn-shot", CUI_ICON_CAMERA, 28.0f, 12.5f,
                                       false, !au->last_rgba, false, hover_blocked,
                                       "Attach Screenshot to Chat")) {
                    (void)attach_emulator_screenshot_to_chat(app, ui, au);
                }
                if (draw_ctrl_icon_btn(ui, "an-btn-pause",
                                       snap->paused ? CUI_ICON_PLAY : CUI_ICON_PAUSE,
                                       28.0f, 12.5f, snap->paused, false, false, hover_blocked,
                                       snap->paused ? "Resume Live Preview" : "Pause Live Preview")) {
                    mcode_android_set_paused(au->mgr, !snap->paused);
                }
            }
        }
    }
}
