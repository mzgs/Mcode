#include "mcode_ui_internal.h"
#include "mcode_android.h"
#include "mcode_proc.h"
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

struct mcode_android_ui {
    mcode_android_mgr *mgr;
    mcode_android_snapshot snap;
    char synced_sdk_path[APP_CLI_PATH_MAX];
    uint64_t seen_apk_seq;
    uint64_t seen_run_seq;
    uint64_t seen_aab_seq;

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
    bool file_drag_over;

    /* Live Logcat drawer state */
    bool logcat_open;
    float logcat_split_ratio;
    int logcat_min_level; /* 0=V, 1=D, 2=I, 3=W, 4=E */
    char logcat_filter[128];
    bool logcat_follow;
    bool logcat_scroll_away_seen;
    bool logcat_bar_dragging;
    float logcat_prev_scroll_y;
    float logcat_prev_content_h;
    float logcat_target_y;
    bool logcat_target_valid;
    int logcat_scroll_frames;
    mcode_android_log_entry *logcat_cache;
    int logcat_cache_count;
    uint64_t logcat_cache_gen;
    int *logcat_vis_idx;
    int logcat_vis_count;
    uint64_t logcat_vis_gen;
    int logcat_vis_min_level;
    char logcat_vis_filter[128];
    float logcat_max_line_w;
    bool logcat_has_sel;
    bool logcat_selecting;
    bool logcat_want_focus;
    int logcat_sel_mode; /* 1=char, 2=word, 3=line */
    uint64_t logcat_sel_anchor_seq;
    int logcat_sel_anchor_col;
    uint64_t logcat_sel_focus_seq;
    int logcat_sel_focus_col;
    bool logcat_test_override;
    mcode_android_log_entry *logcat_test_ring;
    int logcat_test_count;
    uint64_t logcat_test_gen;

    /* Create AVD modal state */
    bool create_avd_open;
    bool create_avd_want_focus;
    char create_avd_name[80];
    int create_avd_preset;
    int create_avd_sysimg;
    bool create_avd_autolaunch;
    char create_avd_err[256];
    mcode_android_sysimg sysimgs[MCODE_ANDROID_MAX_SYSIMGS];
    int sysimg_count;

    /* Pending debug run waiting for device discovery / AVD boot */
    bool pending_run;
    bool pending_run_avd_launched;
    int pending_run_kind;
    char pending_run_workdir[MCODE_PATH_MAX];
    double pending_run_started_at;
    uint64_t pending_run_wait_gen;

    /* Cached project package ID refreshed when opening the emulator 3-dot tools menu */
    char menu_app_id[256];

    /* Build Release AAB signing & Create Key Store dialog state */
    bool aab_dialog_open;
    bool aab_create_mode;
    bool aab_want_focus;
    bool ks_want_focus;
    char aab_project_id[MCODE_ID_MAX];
    char aab_workdir[MCODE_PATH_MAX];
    int aab_project_kind;
    char aab_store_path[1024];
    char aab_store_pass[128];
    char aab_key_alias[128];
    char aab_key_pass[128];
    char aab_err[256];
    char aab_aliases[MCODE_ANDROID_MAX_ALIASES][128];
    int aab_alias_count;

    char ks_path[1024];
    char ks_pass[128];
    char ks_confirm[128];
    char ks_alias[128];
    char ks_validity[16];
    char ks_cn[128];
    char ks_org[128];
    char ks_err[256];
};

static mcode_file_dialog_fn s_test_file_dialog_fn = NULL;
static void *s_test_file_dialog_user = NULL;
static mcode_reveal_file_fn s_test_reveal_file_fn = NULL;
static void *s_test_reveal_file_user = NULL;

void mcode_ui_set_test_file_dialog(mcode_file_dialog_fn fn, void *user) {
    s_test_file_dialog_fn = fn;
    s_test_file_dialog_user = user;
}

void mcode_ui_set_test_reveal_file(mcode_reveal_file_fn fn, void *user) {
    s_test_reveal_file_fn = fn;
    s_test_reveal_file_user = user;
}

bool mcode_ui_android_reveal_file(const char *path) {
    if (!path || !path[0]) return false;
    if (s_test_reveal_file_fn) return s_test_reveal_file_fn(path, s_test_reveal_file_user);
    return app_reveal_in_file_manager(path);
}

static bool android_pick_file(cui_ctx *ui, bool save, const char *title,
                              const char *default_dir, const char *default_name,
                              const char *filter_name, const char *filter,
                              char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    bool ok = s_test_file_dialog_fn
        ? s_test_file_dialog_fn(save, title, default_dir, default_name,
                                filter_name, filter, out, cap, s_test_file_dialog_user)
        : app_file_dialog(save, title, default_dir, default_name,
                          filter_name, filter, out, cap);
    if (ui) {
        cui_input_focus(ui, false);
        cui_input_focus(ui, true);
        cui_input_mouse_leave(ui);
        cui_request_redraw(ui);
    }
    return ok && out[0] != '\0';
}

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

static void sync_android_sdk_setting(mcode_app *app, mcode_android_ui *au) {
    if (!app || !app->chrome || !au || !au->mgr) return;
    const char *cfg = app->chrome->settings.mcode.android_sdk_path;
    if (strcmp(au->synced_sdk_path, cfg) != 0) {
        snprintf(au->synced_sdk_path, sizeof au->synced_sdk_path, "%s", cfg);
        mcode_android_set_sdk_path(au->mgr, cfg);
    }
}

static void open_android_sdk_settings(mcode_app *app, cui_ctx *ui) {
    if (!app || !app->chrome) return;
    if (app->android_ui) app->android_ui->create_avd_open = false;
    app->chrome->settings_section = SETTINGS_SECTION_GENERAL;
    app->chrome->focus_android_sdk = true;
    app->chrome->settings_open = true;
    if (ui) cui_request_redraw(ui);
}

static void open_create_avd_dialog(mcode_app *app, cui_ctx *ui, mcode_android_ui *au) {
    if (!app || !au) return;
    const char *sdk = au->snap.sdk_root[0]
        ? au->snap.sdk_root
        : (app->chrome ? app->chrome->settings.mcode.android_sdk_path : "");
    au->sysimg_count = mcode_android_list_sysimgs(sdk, au->sysimgs, MCODE_ANDROID_MAX_SYSIMGS);
    if (au->create_avd_sysimg >= au->sysimg_count) au->create_avd_sysimg = 0;
    au->create_avd_name[0] = '\0';
    au->create_avd_err[0] = '\0';
    au->create_avd_open = true;
    au->create_avd_want_focus = true;
    if (ui) cui_request_redraw(ui);
}

static mcode_android_ui *ensure_android_ui(mcode_app *app) {
    if (!app) return NULL;
    if (!app->android_ui) {
        mcode_android_ui *au = (mcode_android_ui *)calloc(1, sizeof *au);
        if (!au) return NULL;
        au->logcat_split_ratio = 0.58f;
        au->logcat_follow = true;
        au->logcat_vis_gen = (uint64_t)-1;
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
        sync_android_sdk_setting(app, au);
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
        if (icon) {
            cui_icon(ui, icon, icon_sz, fg);
        } else {
            cui_spinner(ui, icon_sz);
        }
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
    bool apk_installing;
    bool media_copying;
    bool file_drag_over;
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
    cui_color acc = cui_color_of(ui, CUI_COLOR_ACCENT);
    cui_color bezel_fill = (cui_color){ 0, 0, 0, 255 };
    cui_color bezel_bdr = (p->file_drag_over || p->focused)
        ? acc
        : (dark ? (cui_color){ 255, 255, 255, 42 } : (cui_color){ 15, 18, 24, 64 });
    float bezel_bw = p->file_drag_over ? 2.0f : (p->focused ? 1.5f : 1.0f);
    cui_draw_rect_border(ui, bezel_r, bezel_c, bezel_fill, bezel_bdr, bezel_bw);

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
    if (!p->file_drag_over && p->dragging) {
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
    } else if (!p->file_drag_over && !p->using_grpc && p->show_tap && p->tap_alpha > 0.02f) {
        cui_draw_circle(ui, p->tap_pt, 10.0f, cui_alpha(acc, 0.30f * p->tap_alpha));
        cui_draw_circle(ui, p->tap_pt, 4.5f, cui_alpha(acc, 0.75f * p->tap_alpha));
    }

    /* Subtle "Paused" pill when stream is paused */
    if (p->paused && !p->file_drag_over) {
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

    /* Subtle status pill during drag-dropped APK install or media copy */
    if ((p->apk_installing || p->media_copying) && !p->file_drag_over) {
        const char *ilbl = p->media_copying ? "Copying..." : "Installing...";
        cui_text_metrics im = cui_measure_text(ui, CUI_FONT_MEDIUM, 11.0f, ilbl, -1);
        float pw = im.width + 24.0f;
        float max_pw = screen_r.w - 16.0f;
        if (max_pw > 40.0f && pw > max_pw) pw = max_pw;
        float ph = 22.0f;
        cui_rect pill = {
            screen_r.x + (screen_r.w - pw) * 0.5f,
            screen_r.y + (p->paused ? 38.0f : 10.0f),
            pw, ph
        };
        cui_draw_rect_border(ui, pill, CUI_CORNERS(11.0f),
                             (cui_color){ 14, 16, 20, 224 },
                             cui_alpha(acc, 0.78f), 1.0f);
        cui_draw_text(ui, CUI_FONT_MEDIUM, 11.0f,
                      (cui_vec2){ pill.x + (pw - im.width) * 0.5f, pill.y + (ph - im.height) * 0.5f },
                      (cui_color){ 245, 247, 250, 255 }, ilbl, -1);
    }

    /* Drag-and-drop overlay when hovering files over the emulator */
    if (p->file_drag_over) {
        cui_draw_rect(ui, screen_r, screen_c,
                      (cui_color){ 8, 12, 20, dark ? 156 : 132 });
        const char *dlbl = (screen_r.w >= 200.0f) ? "Drop APK, XAPK, or media" : "Drop APK / media";
        cui_text_metrics dm = cui_measure_text(ui, CUI_FONT_MEDIUM, 11.5f, dlbl, -1);
        float pw = dm.width + 26.0f;
        float max_pw = screen_r.w - 16.0f;
        if (max_pw > 40.0f && pw > max_pw) pw = max_pw;
        float ph = 30.0f;
        cui_rect pill = {
            screen_r.x + (screen_r.w - pw) * 0.5f,
            screen_r.y + (screen_r.h - ph) * 0.5f,
            pw, ph
        };
        cui_draw_rect_border(ui, pill, CUI_CORNERS(15.0f),
                             (cui_color){ 14, 16, 22, 236 },
                             cui_alpha(acc, 0.88f), 1.25f);
        cui_draw_text(ui, CUI_FONT_MEDIUM, 11.5f,
                      (cui_vec2){ pill.x + (pw - dm.width) * 0.5f, pill.y + (ph - dm.height) * 0.5f },
                      (cui_color){ 245, 247, 250, 255 }, dlbl, -1);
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

static bool draw_popover_action_row_ex(cui_ctx *ui, const char *id, const char *icon,
                                       const char *label, bool disabled, bool danger,
                                       cui_vec2 mp) {
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_id rid = cui_make_id(ui, id);
    bool hov = !disabled && pt_in_rect(cui_get_rect(ui, rid), mp);
    cui_color bg = CUI_RGBA(0x00000001u);
    if (hov) {
        bg = danger
            ? cui_alpha(cui_color_of(ui, CUI_COLOR_DANGER), dark ? 0.16f : 0.10f)
            : cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.07f);
    }
    bool clk = cui_card_begin(ui, &(cui_card_opts){
        .id = id,
        .dir = CUI_ROW,
        .align = CUI_ALIGN_CENTER,
        .width = CUI_FILL,
        .pad_x = 8,
        .pad_y = 6,
        .gap = 7,
        .hoverable = !disabled,
        .border = -1.0f,
        .radius = 6.0f,
        .bg = bg,
    });
    cui_color fg = disabled
        ? cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.35f)
        : (danger ? cui_color_of(ui, CUI_COLOR_DANGER)
                  : cui_color_of(ui, CUI_COLOR_FOREGROUND));
    cui_color ic = disabled
        ? cui_alpha(cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY), 0.35f)
        : (danger ? cui_color_of(ui, CUI_COLOR_DANGER)
                  : cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY));
    cui_icon(ui, icon, 12.0f, ic);
    cui_text(ui, label, .size = 12.0f, .color = fg, .width = CUI_FILL, .nowrap = true);
    cui_card_end(ui);
    return !disabled && clk;
}

static bool draw_popover_action_row(cui_ctx *ui, const char *id, const char *icon,
                                    const char *label, bool disabled, cui_vec2 mp) {
    return draw_popover_action_row_ex(ui, id, icon, label, disabled, false, mp);
}

static void refresh_android_more_menu_context(mcode_app *app, mcode_android_ui *au) {
    if (!app || !au) return;
    au->menu_app_id[0] = '\0';
    app->android_release_aab_path[0] = '\0';
    if (mcode_ui_active_android_project_kind(app) == MCODE_ANDROID_PROJ_NONE) return;
    char workdir[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref rem;
    memset(&rem, 0, sizeof rem);
    mcode_project *proj = NULL;
    if (mcode_ui_active_workspace(app, workdir, sizeof workdir, NULL, &rem, &proj, NULL) &&
        proj && workdir[0] && !mcode_remote_ws_is_set(&rem) && !mcode_project_is_remote(proj)) {
        (void)mcode_android_find_release_aab(workdir, app->android_release_aab_path,
                                             sizeof app->android_release_aab_path);
        (void)mcode_android_detect_app_id(workdir, au->menu_app_id, sizeof au->menu_app_id);
    }
}

static void trigger_android_adb_tool(mcode_app *app, cui_ctx *ui, mcode_android_ui *au,
                                     mcode_android_adb_tool tool, const char *app_id) {
    if (!app || !au || !au->mgr) return;
    if (mcode_android_run_adb_tool(au->mgr, tool, app_id)) {
        mcode_android_get_snapshot(au->mgr, &au->snap);
        if (ui) cui_request_redraw(ui);
        return;
    }
    if (ui && app->chrome) {
        if (au->snap.apk_installing || au->snap.media_copying || au->snap.adb_tool_busy) {
            app_chrome_notify(app->chrome, ui, "Another ADB operation is already running.",
                              CUI_TONE_INFO);
        } else if (tool == MCODE_ANDROID_TOOL_RESTART_ADB) {
            app_chrome_notify(app->chrome, ui, "Android SDK (adb) was not found.",
                              CUI_TONE_WARNING);
        } else {
            app_chrome_notify(app->chrome, ui, "Connect an Android device first.",
                              CUI_TONE_WARNING);
        }
    }
}

static bool project_has_android_signing(const mcode_project *p) {
    return p && p->android_sign_store_path[0] && p->android_sign_store_pass[0] &&
           p->android_sign_key_alias[0] && p->android_sign_key_pass[0];
}

static bool android_file_exists(const char *path) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static void open_aab_signing_dialog(mcode_app *app, cui_ctx *ui, mcode_android_ui *au,
                                    const mcode_project *proj, const char *workdir,
                                    mcode_android_project_kind kind, const char *initial_err) {
    if (!app || !au || !proj || !workdir || !workdir[0]) return;
    bool same_proj = (strcmp(au->aab_project_id, proj->id) == 0);
    snprintf(au->aab_project_id, sizeof au->aab_project_id, "%s", proj->id);
    snprintf(au->aab_workdir, sizeof au->aab_workdir, "%s", workdir);
    au->aab_project_kind = (int)kind;
    if (!initial_err || !same_proj || !au->aab_store_path[0]) {
        snprintf(au->aab_store_path, sizeof au->aab_store_path, "%s", proj->android_sign_store_path);
        snprintf(au->aab_store_pass, sizeof au->aab_store_pass, "%s", proj->android_sign_store_pass);
        snprintf(au->aab_key_alias, sizeof au->aab_key_alias, "%s", proj->android_sign_key_alias);
        snprintf(au->aab_key_pass, sizeof au->aab_key_pass, "%s", proj->android_sign_key_pass);
    }
    memset(au->ks_pass, 0, sizeof au->ks_pass);
    memset(au->ks_confirm, 0, sizeof au->ks_confirm);
    snprintf(au->aab_err, sizeof au->aab_err, "%s", initial_err ? initial_err : "");
    au->aab_alias_count = 0;
    au->ks_err[0] = '\0';
    au->aab_create_mode = false;
    au->aab_dialog_open = true;
    au->aab_want_focus = true;
    if (ui) cui_request_redraw(ui);
}

static void open_aab_signing_dialog_for_active(mcode_app *app, cui_ctx *ui) {
    if (!app) return;
    char workdir[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref rem;
    memset(&rem, 0, sizeof rem);
    mcode_project *proj = NULL;
    bool has_ws = mcode_ui_active_workspace(app, workdir, sizeof workdir, NULL, &rem, &proj, NULL);
    mcode_android_project_kind kind =
        (mcode_android_project_kind)mcode_ui_active_android_project_kind(app);
    if (!has_ws || !proj || !workdir[0] || kind == MCODE_ANDROID_PROJ_NONE) return;
    mcode_android_ui *au = ensure_android_ui(app);
    if (!au) return;
    open_aab_signing_dialog(app, ui, au, proj, workdir, kind, NULL);
}

static bool start_signed_aab_build(mcode_app *app, cui_ctx *ui, mcode_android_ui *au,
                                   const char *project_id, const char *workdir,
                                   mcode_android_project_kind kind,
                                   const mcode_android_signing *signing) {
    if (!app || !au || !au->mgr || !workdir || !workdir[0] || !signing) return false;
    sync_android_sdk_setting(app, au);
    bool started = mcode_android_build_aab(au->mgr, project_id, workdir, kind, signing);
    if (started) {
        mcode_android_get_snapshot(au->mgr, &au->snap);
        mcode_ui_mobile_run_set_running(
            app, MCODE_RUN_TARGET_ANDROID,
            au->snap.aab_build_stage[0] ? au->snap.aab_build_stage : "Building signed release AAB...");
        if (ui) cui_request_redraw(ui);
    } else {
        mcode_ui_mobile_run_set_error(
            app, MCODE_RUN_TARGET_ANDROID, "AAB build failed",
            au->snap.aab_building ? "A release AAB build is already running."
                                  : "Could not start release AAB build.",
            NULL);
        if (ui) cui_request_redraw(ui);
    }
    return started;
}

static void draw_android_more_popover(mcode_app *app, cui_ctx *ui, mcode_android_ui *au) {
    const mcode_android_snapshot *snap = &au->snap;
    cui_vec2 mp = cui_mouse_pos(ui);
    bool is_android_proj = (mcode_ui_active_android_project_kind(app) != MCODE_ANDROID_PROJ_NONE);
    bool run_busy = mcode_ui_android_is_starting_run(app);
    bool aab_busy = snap->aab_building;
    bool worker_busy = snap->apk_installing || snap->media_copying || snap->adb_tool_busy;
    bool dev_ready = snap->connected && !worker_busy;
    bool has_app_id = is_android_proj && au->menu_app_id[0] != '\0';
    mcode_project *active_proj = NULL;
    if (is_android_proj) {
        (void)mcode_ui_active_workspace(app, NULL, 0, NULL, NULL, &active_proj, NULL);
    }
    bool has_saved_signing = project_has_android_signing(active_proj);
    bool close_pop = false;

    cui_popover(ui, "an-more-pop", .placement = CUI_PLACE_BOTTOM_END,
                .width = 236, .pad = 6, .gap = 2) {
        cui_column(ui, .width = CUI_FILL, .gap = 2) {
            if (is_android_proj) {
                if (draw_popover_action_row(ui, "an-more-run",
                                            run_busy ? CUI_ICON_SQUARE : CUI_ICON_PLAY,
                                            run_busy ? "Cancel Android Run" : "Run Debug App",
                                            false, mp)) {
                    mcode_ui_run_android_debug(app, ui);
                    close_pop = true;
                }
                if (draw_popover_action_row(ui, "an-more-aab",
                                            aab_busy ? CUI_ICON_SQUARE : CUI_ICON_PACKAGE,
                                            aab_busy ? "Cancel AAB Build" : "Build Release AAB",
                                            false, mp)) {
                    mcode_ui_build_android_aab(app, ui);
                    close_pop = true;
                }
                if (has_saved_signing) {
                    if (draw_popover_action_row(ui, "an-more-signing", CUI_ICON_KEY_ROUND,
                                                "Release Signing…", aab_busy, mp)) {
                        open_aab_signing_dialog_for_active(app, ui);
                        close_pop = true;
                    }
                }
                if (app->android_release_aab_path[0]) {
                    const char *p = app->android_release_aab_path;
                    const char *s1 = strrchr(p, '/');
                    const char *s2 = strrchr(p, '\\');
                    const char *sep = (s2 && (!s1 || s2 > s1)) ? s2 : s1;
                    const char *base = sep ? (sep + 1) : p;
                    cui_id rid = cui_make_id(ui, "an-more-reveal-aab");
                    bool rhov = pt_in_rect(cui_get_rect(ui, rid), mp);
                    bool rclk = cui_card_begin(ui, &(cui_card_opts){
                        .id = "an-more-reveal-aab",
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
                    cui_icon(ui, CUI_ICON_FOLDER_OPEN, 12.0f, CUI_COLOR_TEXT_SECONDARY);
                    cui_column(ui, .width = CUI_FILL, .gap = 1) {
                        cui_text(ui, app_reveal_in_file_manager_label(), .size = 12.0f,
                                 .color = CUI_COLOR_FOREGROUND, .nowrap = true);
                        cui_text(ui, base, .size = 10.5f, .color = CUI_COLOR_TEXT_MUTED,
                                 .nowrap = true);
                    }
                    cui_card_end(ui);
                    cui_tooltip(ui, app->android_release_aab_path);
                    if (rclk) {
                        if (!mcode_ui_android_reveal_file(app->android_release_aab_path) && app->chrome) {
                            app_chrome_notify(app->chrome, ui,
                                              "Could not open release AAB location.",
                                              CUI_TONE_WARNING);
                        }
                        close_pop = true;
                    }
                }
                cui_separator(ui);
            }

            if (has_app_id) {
                cui_box(ui, .width = CUI_FILL, .pad_x = 8, .pad_top = 3, .pad_bottom = 2) {
                    cui_text(ui, au->menu_app_id, .font = CUI_FONT_MEDIUM, .size = 10.5f,
                             .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL, .nowrap = true);
                }
                if (draw_popover_action_row(ui, "an-more-force-stop", CUI_ICON_CIRCLE_X,
                                            "Force Stop App", !dev_ready, mp)) {
                    trigger_android_adb_tool(app, ui, au, MCODE_ANDROID_TOOL_FORCE_STOP,
                                             au->menu_app_id);
                    close_pop = true;
                }
                if (draw_popover_action_row(ui, "an-more-clear-data", CUI_ICON_ROTATE_CCW,
                                            "Clear App Data", !dev_ready, mp)) {
                    trigger_android_adb_tool(app, ui, au, MCODE_ANDROID_TOOL_CLEAR_DATA,
                                             au->menu_app_id);
                    close_pop = true;
                }
                if (draw_popover_action_row(ui, "an-more-app-info", CUI_ICON_INFO,
                                            "Open App Info", !dev_ready, mp)) {
                    trigger_android_adb_tool(app, ui, au, MCODE_ANDROID_TOOL_APP_INFO,
                                             au->menu_app_id);
                    close_pop = true;
                }
                if (draw_popover_action_row_ex(ui, "an-more-uninstall", CUI_ICON_TRASH_2,
                                               "Uninstall App", !dev_ready, true, mp)) {
                    trigger_android_adb_tool(app, ui, au, MCODE_ANDROID_TOOL_UNINSTALL,
                                             au->menu_app_id);
                    close_pop = true;
                }
                cui_separator(ui);
            }

            cui_box(ui, .width = CUI_FILL, .pad_x = 8, .pad_top = 3, .pad_bottom = 2) {
                cui_text(ui, "Device & ADB", .font = CUI_FONT_MEDIUM, .size = 10.5f,
                         .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
            }
            if (draw_popover_action_row(ui, "an-more-install-apk", CUI_ICON_UPLOAD,
                                        "Install APK / XAPK…", !dev_ready, mp)) {
                cui_popover_close(ui, "an-more-pop");
                const char *proj_root = (active_proj && active_proj->path[0])
                    ? active_proj->path : NULL;
                char pkg_path[MCODE_PATH_MAX] = "";
                if (android_pick_file(ui, false, "Install APK / XAPK", proj_root, NULL,
                                      "Android Packages", "apk;xapk",
                                      pkg_path, sizeof pkg_path)) {
                    (void)mcode_ui_android_install_apk(app, ui, pkg_path);
                }
                close_pop = true;
            }
            if (draw_popover_action_row(ui, "an-more-dark-mode", CUI_ICON_MOON,
                                        "Toggle Dark Mode", !dev_ready, mp)) {
                trigger_android_adb_tool(app, ui, au, MCODE_ANDROID_TOOL_TOGGLE_DARK_MODE, NULL);
                close_pop = true;
            }
            if (draw_popover_action_row(ui, "an-more-restart-adb", CUI_ICON_REFRESH_CW,
                                        "Restart ADB Server", !snap->has_adb || worker_busy, mp)) {
                trigger_android_adb_tool(app, ui, au, MCODE_ANDROID_TOOL_RESTART_ADB, NULL);
                close_pop = true;
            }
        }
    }
    if (close_pop) cui_popover_close(ui, "an-more-pop");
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
            if (draw_popover_action_row(ui, "an-pop-create-avd", CUI_ICON_PLUS,
                                        "Create Virtual Device…", false, mp)) {
                open_create_avd_dialog(app, ui, au);
                close_pop = true;
            }
            if (draw_popover_action_row(ui, "an-pop-sdk", CUI_ICON_SETTINGS,
                                        "Android SDK Settings…", false, mp)) {
                open_android_sdk_settings(app, ui);
                close_pop = true;
            }
            if (draw_popover_action_row(ui, "an-pop-refresh", CUI_ICON_REFRESH_CW,
                                        "Rescan Devices & AVDs", false, mp)) {
                mcode_android_refresh(au->mgr);
                close_pop = true;
            }
        }
    }
    if (close_pop) cui_popover_close(ui, "an-dev-pop");
}

static void handle_viewport_input(mcode_android_ui *au, cui_ctx *ui,
                                  const cui_canvas_state *cs, cui_rect screen_r,
                                  bool hover_blocked) {
    if (!au || !au->mgr || !cs) return;
    bool interactive = au->snap.connected && au->dev_w > 0 && au->dev_h > 0 &&
                       !cs->covered && !hover_blocked && !au->file_drag_over;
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

/* ---- Logcat Pane & Viewport Helpers ---- */

static int logcat_level_rank(char lvl) {
    switch (lvl) {
        case 'V': return 0;
        case 'D': return 1;
        case 'I': return 2;
        case 'W': return 3;
        case 'E': return 4;
        case 'F': return 5;
        default:  return 2;
    }
}

static cui_color logcat_level_color(cui_ctx *ui, char lvl) {
    switch (lvl) {
        case 'E':
        case 'F': return cui_color_of(ui, CUI_COLOR_DANGER);
        case 'W': return cui_color_of(ui, CUI_COLOR_WARNING);
        case 'I': return cui_color_of(ui, CUI_COLOR_ACCENT);
        case 'D': return cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY);
        default:  return cui_color_of(ui, CUI_COLOR_TEXT_MUTED);
    }
}

static bool logcat_entry_matches(const mcode_android_ui *au, const mcode_android_log_entry *e) {
    if (!au || !e) return false;
    if (logcat_level_rank(e->level) < au->logcat_min_level) return false;
    if (au->logcat_filter[0]) {
        if (!mcode_ui_contains_icase(e->tag, au->logcat_filter) &&
            !mcode_ui_contains_icase(e->msg, au->logcat_filter)) {
            return false;
        }
    }
    return true;
}

static void draw_android_viewport_body(mcode_android_ui *au, cui_ctx *ui, bool hover_blocked) {
    const mcode_android_snapshot *snap = &au->snap;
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
        .apk_installing = snap->apk_installing,
        .media_copying = snap->media_copying,
        .file_drag_over = au->file_drag_over,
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
}

#define LC_FONT_SIZE 10.5f
#define LC_ROW_H     17.0f
#define LC_PAD_X     8.0f
#define LC_PAD_Y     5.0f

static int format_logcat_row(const mcode_android_log_entry *e, char *out, size_t cap) {
    if (!e || !out || cap == 0) return 0;
    int n = e->tag[0]
        ? snprintf(out, cap, "%c %s: %s", e->level, e->tag, e->msg)
        : snprintf(out, cap, "%c %s", e->level, e->msg);
    if (n < 0) {
        out[0] = '\0';
        return 0;
    }
    return (size_t)n >= cap ? (int)cap - 1 : n;
}

static bool lc_is_word_byte(unsigned char c) {
    return c >= 128 || isalnum(c) || c == '_';
}

static int lc_byte_for_x(cui_ctx *ui, const char *s, int len, float rel_x) {
    if (!s || len <= 0 || rel_x <= 0.0f) return 0;
    float tw = cui_measure_text(ui, CUI_FONT_MONO, LC_FONT_SIZE, s, len).width;
    if (rel_x >= tw) return len;

    int cp[340];
    int ncp = 0;
    for (int i = 0; i < len && ncp < 338; ++i) {
        if (((unsigned char)s[i] & 0xC0u) != 0x80u) cp[ncp++] = i;
    }
    cp[ncp] = len;
    if (ncp <= 0) return 0;

    int lo = 0, hi = ncp;
    while (lo + 1 < hi) {
        int mid = (lo + hi) / 2;
        float w = cui_measure_text(ui, CUI_FONT_MONO, LC_FONT_SIZE, s, cp[mid]).width;
        if (w <= rel_x) lo = mid;
        else hi = mid;
    }
    float w0 = cui_measure_text(ui, CUI_FONT_MONO, LC_FONT_SIZE, s, cp[lo]).width;
    float w1 = cui_measure_text(ui, CUI_FONT_MONO, LC_FONT_SIZE, s, cp[lo + 1]).width;
    return (rel_x - w0 <= w1 - rel_x) ? cp[lo] : cp[lo + 1];
}

static void lc_rebuild_visible(mcode_android_ui *au, cui_ctx *ui) {
    if (!au) return;
    bool dirty = (au->logcat_vis_gen != au->logcat_cache_gen) ||
                 (au->logcat_vis_min_level != au->logcat_min_level) ||
                 (strcmp(au->logcat_vis_filter, au->logcat_filter) != 0);
    if (!dirty) return;

    if (!au->logcat_vis_idx && au->logcat_cache_count > 0) {
        au->logcat_vis_idx = (int *)calloc(MCODE_ANDROID_LOGCAT_CAP, sizeof *au->logcat_vis_idx);
    }
    int count = 0;
    float max_w = 0.0f;
    if (au->logcat_vis_idx && au->logcat_cache) {
        for (int i = 0; i < au->logcat_cache_count; ++i) {
            const mcode_android_log_entry *e = &au->logcat_cache[i];
            if (!logcat_entry_matches(au, e)) continue;
            au->logcat_vis_idx[count++] = i;
            char line[336];
            int len = format_logcat_row(e, line, sizeof line);
            float w = cui_measure_text(ui, CUI_FONT_MONO, LC_FONT_SIZE, line, len).width;
            if (w > max_w) max_w = w;
        }
    }
    au->logcat_vis_count = count;
    au->logcat_max_line_w = max_w;
    au->logcat_vis_gen = au->logcat_cache_gen;
    au->logcat_vis_min_level = au->logcat_min_level;
    snprintf(au->logcat_vis_filter, sizeof au->logcat_vis_filter, "%s", au->logcat_filter);
}

static int lc_find_row_for_seq(const mcode_android_ui *au, uint64_t seq, int *out_clamp) {
    /* Entries in vis_idx are in strictly increasing seq order */
    if (!au || !au->logcat_cache || !au->logcat_vis_idx || au->logcat_vis_count <= 0) {
        if (out_clamp) *out_clamp = 0;
        return -1;
    }
    uint64_t first_seq = au->logcat_cache[au->logcat_vis_idx[0]].seq;
    uint64_t last_seq = au->logcat_cache[au->logcat_vis_idx[au->logcat_vis_count - 1]].seq;
    if (seq < first_seq) {
        if (out_clamp) *out_clamp = -1;
        return 0;
    }
    if (seq > last_seq) {
        if (out_clamp) *out_clamp = 1;
        return au->logcat_vis_count - 1;
    }
    int lo = 0, hi = au->logcat_vis_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uint64_t ms = au->logcat_cache[au->logcat_vis_idx[mid]].seq;
        if (ms == seq) {
            if (out_clamp) *out_clamp = 0;
            return mid;
        }
        if (ms < seq) lo = mid + 1;
        else hi = mid - 1;
    }
    if (out_clamp) *out_clamp = 0;
    return lo < au->logcat_vis_count ? lo : (au->logcat_vis_count - 1);
}

static bool lc_resolve_selection(const mcode_android_ui *au,
                                 int *out_sr, int *out_sc,
                                 int *out_er, int *out_ec) {
    if (!au || !au->logcat_has_sel || au->logcat_vis_count <= 0 ||
        !au->logcat_cache || !au->logcat_vis_idx) {
        return false;
    }
    int ca = 0, cf = 0;
    int ar = lc_find_row_for_seq(au, au->logcat_sel_anchor_seq, &ca);
    int fr = lc_find_row_for_seq(au, au->logcat_sel_focus_seq, &cf);
    if (ar < 0 || fr < 0) return false;
    if ((ca < 0 && cf < 0) || (ca > 0 && cf > 0)) return false;

    char line_a[336], line_f[336];
    int len_a = format_logcat_row(&au->logcat_cache[au->logcat_vis_idx[ar]], line_a, sizeof line_a);
    int len_f = format_logcat_row(&au->logcat_cache[au->logcat_vis_idx[fr]], line_f, sizeof line_f);
    int ac = ca < 0 ? 0 : (ca > 0 ? len_a : au->logcat_sel_anchor_col);
    int fc = cf < 0 ? 0 : (cf > 0 ? len_f : au->logcat_sel_focus_col);
    if (ac < 0) ac = 0;
    if (ac > len_a) ac = len_a;
    if (fc < 0) fc = 0;
    if (fc > len_f) fc = len_f;

    int sr = ar, sc = ac, er = fr, ec = fc;
    if (er < sr || (er == sr && ec < sc)) {
        sr = fr; sc = fc; er = ar; ec = ac;
    }
    if (sr == er && sc == ec) return false;
    if (out_sr) *out_sr = sr;
    if (out_sc) *out_sc = sc;
    if (out_er) *out_er = er;
    if (out_ec) *out_ec = ec;
    return true;
}

static bool lc_collect_selection(const mcode_android_ui *au,
                                 int sr, int sc, int er, int ec, mcode_str *out) {
    if (!out || !au || !au->logcat_cache || !au->logcat_vis_idx) return false;
    if (sr < 0 || er >= au->logcat_vis_count || sr > er) return false;
    mcode_str_clear(out);
    for (int ri = sr; ri <= er; ++ri) {
        char line[336];
        int len = format_logcat_row(&au->logcat_cache[au->logcat_vis_idx[ri]], line, sizeof line);
        int a = (ri == sr) ? sc : 0;
        int b = (ri == er) ? ec : len;
        if (a < 0) a = 0;
        if (b > len) b = len;
        if (b > a) mcode_str_append(out, line + a, (size_t)(b - a));
        if (ri < er) mcode_str_append(out, "\n", 1);
    }
    return out->data && out->len > 0;
}

static bool lc_copy_selection(cui_ctx *ui, const mcode_android_ui *au,
                              int sr, int sc, int er, int ec) {
    if (!ui) return false;
    mcode_str clip;
    mcode_str_init(&clip);
    bool copied = false;
    if (lc_collect_selection(au, sr, sc, er, ec, &clip)) {
        cui_clipboard_set(ui, clip.data);
        copied = true;
    }
    mcode_str_free(&clip);
    return copied;
}

static bool lc_has_error_or_crash(const mcode_android_ui *au) {
    if (!au || !au->logcat_cache || au->logcat_cache_count <= 0) return false;
    for (int i = au->logcat_cache_count - 1; i >= 0; --i) {
        char lv = au->logcat_cache[i].level;
        if (lv == 'E' || lv == 'F') return true;
    }
    return false;
}

static bool lc_send_selection_or_visible_to_chat(mcode_app *app, cui_ctx *ui,
                                                 const mcode_android_ui *au,
                                                 bool has_sel, int sr, int sc, int er, int ec) {
    if (!app || !ui || !au) return false;
    mcode_str text;
    mcode_str_init(&text);
    bool ok = false;
    if (has_sel) {
        ok = lc_collect_selection(au, sr, sc, er, ec, &text);
    } else if (au->logcat_cache && au->logcat_vis_idx && au->logcat_vis_count > 0) {
        int start = au->logcat_vis_count > 60 ? au->logcat_vis_count - 60 : 0;
        for (int ri = start; ri < au->logcat_vis_count; ++ri) {
            const mcode_android_log_entry *e = &au->logcat_cache[au->logcat_vis_idx[ri]];
            char row[384];
            int rn = snprintf(row, sizeof row, "%s%s%c/%s: %s%s",
                              e->time_str, e->time_str[0] ? " " : "",
                              e->level, e->tag[0] ? e->tag : "-", e->msg,
                              (ri + 1 < au->logcat_vis_count) ? "\n" : "");
            if (rn > 0) mcode_str_append(&text, row, (size_t)rn);
        }
        ok = text.data && text.len > 0;
    }
    bool sent = false;
    if (ok) {
        sent = mcode_ui_send_snippet_to_chat(app, ui, "Android logcat:", "log",
                                             text.data, text.len,
                                             has_sel ? "Sent selected logcat to chat."
                                                     : "Sent visible logcat to chat.");
    }
    mcode_str_free(&text);
    return sent;
}

static bool lc_send_last_crash_to_chat(mcode_app *app, cui_ctx *ui,
                                       const mcode_android_ui *au) {
    if (!app || !ui || !au || !au->logcat_cache || au->logcat_cache_count <= 0) return false;
    enum { CRASH_CAP = 16384 };
    char *buf = (char *)malloc(CRASH_CAP);
    if (!buf) return false;
    bool sent = false;
    if (mcode_android_extract_last_crash(au->logcat_cache, au->logcat_cache_count,
                                         buf, CRASH_CAP)) {
        sent = mcode_ui_send_snippet_to_chat(app, ui, "Android crash / error logcat:", "log",
                                             buf, strlen(buf), "Sent Android crash logcat to chat.");
    } else if (app->chrome) {
        app_chrome_notify(app->chrome, ui, "No errors or crashes found in logcat.", CUI_TONE_INFO);
    }
    free(buf);
    return sent;
}

typedef struct {
    const mcode_android_log_entry *entries;
    const int *vis_idx;
    int vis_count;
    cui_rect view_r;
    bool has_sel;
    bool focused;
    int sr, sc, er, ec;
} logcat_paint_data;

static void paint_logcat_canvas(cui_ctx *ui, cui_rect rect, void *user) {
    const logcat_paint_data *p = (const logcat_paint_data *)user;
    if (!p || !p->entries || !p->vis_idx || p->vis_count <= 0) return;

    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    float lvl_adv = cui_measure_text(ui, CUI_FONT_MONO, LC_FONT_SIZE, "I ", 2).width;
    float fh = cui_measure_text(ui, CUI_FONT_MONO, LC_FONT_SIZE, "Mg", 2).height;
    float text_dy = (LC_ROW_H - fh) * 0.5f;
    cui_color sel_col = p->focused
        ? cui_alpha(cui_color_of(ui, CUI_COLOR_ACCENT), dark ? 0.35f : 0.22f)
        : cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), dark ? 0.14f : 0.10f);

    int first = 0, last = p->vis_count;
    if (p->view_r.h > 0.0f) {
        first = (int)floorf((p->view_r.y - rect.y - LC_PAD_Y) / LC_ROW_H) - 1;
        last = (int)ceilf((p->view_r.y + p->view_r.h - rect.y - LC_PAD_Y) / LC_ROW_H) + 1;
        if (first < 0) first = 0;
        if (last > p->vis_count) last = p->vis_count;
    }

    float x0 = rect.x + LC_PAD_X;
    for (int ri = first; ri < last; ++ri) {
        const mcode_android_log_entry *e = &p->entries[p->vis_idx[ri]];
        char line[336];
        int len = format_logcat_row(e, line, sizeof line);
        float ry = rect.y + LC_PAD_Y + (float)ri * LC_ROW_H;

        if (p->has_sel && ri >= p->sr && ri <= p->er) {
            int a = (ri == p->sr) ? p->sc : 0;
            int b = (ri == p->er) ? p->ec : len;
            if (a < 0) a = 0;
            if (b > len) b = len;
            float xa = (a > 0) ? cui_measure_text(ui, CUI_FONT_MONO, LC_FONT_SIZE, line, a).width : 0.0f;
            float xb = (b > 0) ? cui_measure_text(ui, CUI_FONT_MONO, LC_FONT_SIZE, line, b).width : 0.0f;
            if (ri < p->er) xb += 5.0f;
            if (xb > xa) {
                cui_draw_rect(ui, (cui_rect){ x0 + xa, ry, xb - xa, LC_ROW_H },
                              CUI_CORNERS(2.0f), sel_col);
            }
        }

        cui_color lcol = logcat_level_color(ui, e->level);
        cui_color mcol = (e->level == 'E' || e->level == 'F')
            ? lcol
            : (e->level == 'W'
               ? cui_mix(cui_color_of(ui, CUI_COLOR_FOREGROUND), lcol, 0.45f)
               : (e->level == 'V'
                  ? cui_color_of(ui, CUI_COLOR_TEXT_MUTED)
                  : cui_color_of(ui, CUI_COLOR_FOREGROUND)));
        float ty = ry + text_dy;
        if (len >= 1) {
            cui_draw_text(ui, CUI_FONT_MONO, LC_FONT_SIZE, (cui_vec2){ x0, ty }, lcol, line, 1);
        }
        if (len > 2) {
            cui_draw_text(ui, CUI_FONT_MONO, LC_FONT_SIZE,
                          (cui_vec2){ x0 + lvl_adv, ty }, mcol, line + 2, len - 2);
        }
    }
}

static void lc_reset_follow(mcode_android_ui *au, bool scroll_now) {
    if (!au) return;
    au->logcat_follow = true;
    au->logcat_scroll_away_seen = false;
    au->logcat_bar_dragging = false;
    au->logcat_prev_scroll_y = 0.0f;
    au->logcat_prev_content_h = 0.0f;
    au->logcat_target_y = 0.0f;
    au->logcat_target_valid = false;
    if (scroll_now) au->logcat_scroll_frames = 2;
}

static void lc_select_all(mcode_android_ui *au) {
    if (!au || !au->logcat_cache || !au->logcat_vis_idx || au->logcat_vis_count <= 0) return;
    const mcode_android_log_entry *first_e = &au->logcat_cache[au->logcat_vis_idx[0]];
    const mcode_android_log_entry *last_e =
        &au->logcat_cache[au->logcat_vis_idx[au->logcat_vis_count - 1]];
    char last_line[336];
    int last_len = format_logcat_row(last_e, last_line, sizeof last_line);
    au->logcat_sel_anchor_seq = first_e->seq;
    au->logcat_sel_anchor_col = 0;
    au->logcat_sel_focus_seq = last_e->seq;
    au->logcat_sel_focus_col = last_len;
    au->logcat_has_sel = true;
    au->logcat_selecting = false;
}

static bool lc_should_sync_live(const mcode_android_ui *au) {
    if (!au || !au->logcat_open) return false;
    return au->logcat_cache_count == 0 ||
           (au->logcat_follow && !au->logcat_selecting &&
            !au->logcat_has_sel && !au->logcat_bar_dragging);
}

static void lc_clear_logcat(mcode_android_ui *au) {
    if (!au) return;
    if (au->mgr) mcode_android_clear_logcat(au->mgr);
    au->logcat_cache_count = 0;
    au->logcat_vis_count = 0;
    au->logcat_vis_gen = (uint64_t)-1;
    if (au->logcat_test_override) {
        au->logcat_test_count = 0;
        au->logcat_test_gen++;
        au->logcat_cache_gen = au->logcat_test_gen;
    }
    au->logcat_has_sel = false;
    au->logcat_selecting = false;
    lc_reset_follow(au, false);
}

static void lc_hit_point(cui_ctx *ui, const mcode_android_ui *au, cui_vec2 rel,
                         int *out_row, int *out_col) {
    int ri = (int)floorf((rel.y - LC_PAD_Y) / LC_ROW_H);
    int col = 0;
    if (ri < 0) {
        ri = 0;
        col = 0;
    } else if (ri >= au->logcat_vis_count) {
        ri = au->logcat_vis_count - 1;
        char line[336];
        col = format_logcat_row(&au->logcat_cache[au->logcat_vis_idx[ri]], line, sizeof line);
    } else {
        char line[336];
        int len = format_logcat_row(&au->logcat_cache[au->logcat_vis_idx[ri]], line, sizeof line);
        col = lc_byte_for_x(ui, line, len, rel.x - LC_PAD_X);
    }
    if (out_row) *out_row = ri;
    if (out_col) *out_col = col;
}

static void draw_logcat_pane(mcode_app *app, cui_ctx *ui, mcode_android_ui *au, bool hover_blocked) {
    const mcode_android_snapshot *snap = &au->snap;
    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color bg = mcode_ui_chrome_bg(ui);
    cui_color inp_bg = mcode_ui_chrome_input_bg(ui);
    cui_color bdr = cui_color_of(ui, CUI_COLOR_BORDER);
    cui_vec2 mp = cui_mouse_pos(ui);

    lc_rebuild_visible(au, ui);
    int matched_count = au->logcat_vis_count;
    int sel_sr = 0, sel_sc = 0, sel_er = 0, sel_ec = 0;
    bool has_sel = lc_resolve_selection(au, &sel_sr, &sel_sc, &sel_er, &sel_ec);
    bool has_crash = lc_has_error_or_crash(au);

    cui_column(ui, .id = "an-logcat-pane", .width = CUI_FILL, .height = CUI_FILL,
               .bg = bg, .gap = 0) {
        /* Logcat header bar */
        cui_row(ui, .id = "an-lc-header", .width = CUI_FILL, .pad_left = 8, .pad_right = 6,
                .pad_top = 5, .pad_bottom = 4, .gap = 5, .align = CUI_ALIGN_CENTER) {
            cui_icon(ui, CUI_ICON_TERMINAL, 12.0f, CUI_COLOR_TEXT_SECONDARY);
            cui_text(ui, "Logcat", .font = CUI_FONT_MEDIUM, .size = 11.5f,
                     .color = CUI_COLOR_FOREGROUND, .nowrap = true);
            char cnt_lbl[24];
            snprintf(cnt_lbl, sizeof cnt_lbl, "%d", matched_count);
            cui_box(ui, .pad_x = 5, .pad_y = 1, .radius = 8.0f,
                    .bg = cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), dark ? 0.10f : 0.07f)) {
                cui_text(ui, cnt_lbl, .size = 10.0f, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
            }
            cui_spacer(ui);
            if (draw_ctrl_icon_btn(ui, "an-lc-pause",
                                   snap->logcat_paused ? CUI_ICON_PLAY : CUI_ICON_PAUSE,
                                   20.0f, 10.5f, snap->logcat_paused, false, false, hover_blocked,
                                   snap->logcat_paused ? "Resume Logcat" : "Pause Logcat")) {
                mcode_android_set_logcat_paused(au->mgr, !snap->logcat_paused);
            }
            if (draw_ctrl_icon_btn(ui, "an-lc-send-chat", CUI_ICON_MESSAGE_SQUARE,
                                   20.0f, 10.5f, false, matched_count == 0, false, hover_blocked,
                                   has_sel ? "Send Selected Logs to Chat" : "Send Visible Logs to Chat")) {
                (void)lc_send_selection_or_visible_to_chat(app, ui, au, has_sel,
                                                           sel_sr, sel_sc, sel_er, sel_ec);
            }
            {
                cui_id cr_id = cui_make_id(ui, "an-lc-send-crash");
                bool cr_hov = has_crash && !hover_blocked && pt_in_rect(cui_get_rect(ui, cr_id), mp);
                cui_color cr_fg = has_crash
                    ? cui_color_of(ui, CUI_COLOR_DANGER)
                    : cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.30f);
                cui_color cr_bg = cr_hov
                    ? cui_mix(bg, cui_color_of(ui, CUI_COLOR_DANGER), dark ? 0.20f : 0.12f)
                    : CUI_RGBA(0x00000001u);
                bool cr_clk = cui_card_begin(ui, &(cui_card_opts){
                    .id = "an-lc-send-crash",
                    .width = CUI_PX(20.0f),
                    .height = CUI_PX(20.0f),
                    .pad = 1,
                    .hoverable = has_crash,
                    .border = -1.0f,
                    .radius = 6.0f,
                    .bg = cr_bg,
                });
                cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
                        .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                    cui_icon(ui, CUI_ICON_BUG, 10.5f, cr_fg);
                }
                cui_card_end(ui);
                if (!hover_blocked) {
                    cui_tooltip(ui, has_crash ? "Send Last Crash / Error to Chat"
                                              : "No Errors or Crashes in Logcat");
                }
                if (cr_clk && has_crash && !hover_blocked) {
                    (void)lc_send_last_crash_to_chat(app, ui, au);
                }
            }
            if (draw_ctrl_icon_btn(ui, "an-lc-copy", CUI_ICON_COPY,
                                   20.0f, 10.5f, false, matched_count == 0, false, hover_blocked,
                                   has_sel ? "Copy Selected Logs" : "Copy Visible Logs")) {
                if (has_sel) {
                    (void)lc_copy_selection(ui, au, sel_sr, sel_sc, sel_er, sel_ec);
                } else {
                    mcode_str clip;
                    mcode_str_init(&clip);
                    for (int ri = 0; ri < au->logcat_vis_count; ++ri) {
                        const mcode_android_log_entry *e = &au->logcat_cache[au->logcat_vis_idx[ri]];
                        char row[384];
                        int rn = snprintf(row, sizeof row, "%s%s%c/%s: %s\n",
                                          e->time_str, e->time_str[0] ? " " : "",
                                          e->level, e->tag[0] ? e->tag : "-", e->msg);
                        if (rn > 0) mcode_str_append(&clip, row, (size_t)rn);
                    }
                    if (clip.data && clip.len > 0) {
                        cui_clipboard_set(ui, clip.data);
                        if (app->chrome) {
                            app_chrome_notify(app->chrome, ui, "Copied logcat output.", CUI_TONE_SUCCESS);
                        }
                    }
                    mcode_str_free(&clip);
                }
            }
            if (draw_ctrl_icon_btn(ui, "an-lc-clear", CUI_ICON_TRASH_2,
                                   20.0f, 10.5f, false, au->logcat_cache_count == 0, false, hover_blocked,
                                   "Clear Logcat")) {
                lc_clear_logcat(au);
                matched_count = 0;
                has_sel = false;
            }
            if (draw_ctrl_icon_btn(ui, "an-lc-close", CUI_ICON_X,
                                   20.0f, 10.5f, false, false, false, hover_blocked,
                                   "Hide Logcat")) {
                au->logcat_open = false;
                au->logcat_has_sel = false;
                au->logcat_selecting = false;
                mcode_android_set_logcat_enabled(au->mgr, false);
            }
        }

        if (snap->logcat_app_id[0]) {
            cui_row(ui, .id = "an-lc-app-bar", .width = CUI_FILL, .pad_left = 8, .pad_right = 8,
                    .pad_bottom = 4, .align = CUI_ALIGN_CENTER) {
                cui_color acc = cui_color_of(ui, CUI_COLOR_ACCENT);
                cui_row(ui, .width = CUI_FILL, .pad_left = 7, .pad_right = 4, .pad_y = 2,
                        .gap = 5, .radius = 5.0f,
                        .bg = cui_alpha(acc, dark ? 0.14f : 0.09f),
                        .border = 1.0f, .border_color = cui_alpha(acc, dark ? 0.30f : 0.22f),
                        .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, CUI_ICON_FILTER, 10.5f, acc);
                    char flbl[224];
                    if (snap->logcat_app_pid > 0) {
                        snprintf(flbl, sizeof flbl, "App: %s (pid %d)",
                                 snap->logcat_app_id, snap->logcat_app_pid);
                    } else {
                        snprintf(flbl, sizeof flbl, "App: %s", snap->logcat_app_id);
                    }
                    cui_text(ui, flbl, .font = CUI_FONT_MEDIUM, .size = 10.5f,
                             .color = CUI_COLOR_FOREGROUND, .width = CUI_FILL, .nowrap = true);
                    if (draw_ctrl_icon_btn(ui, "an-lc-app-clear", CUI_ICON_X,
                                           16.0f, 9.5f, false, false, false, hover_blocked,
                                           "Show All Device Logs")) {
                        if (!au->logcat_test_override && au->mgr) {
                            mcode_android_set_logcat_app(au->mgr, "");
                        } else {
                            au->snap.logcat_app_id[0] = '\0';
                            au->snap.logcat_app_pid = 0;
                        }
                        au->logcat_has_sel = false;
                        au->logcat_selecting = false;
                        lc_reset_follow(au, true);
                        cui_request_redraw(ui);
                    }
                }
            }
        }

        /* Filter bar: search input + V/D/I/W/E minimum level pills */
        cui_row(ui, .id = "an-lc-filters", .width = CUI_FILL, .pad_left = 8, .pad_right = 8,
                .pad_bottom = 5, .gap = 4, .align = CUI_ALIGN_CENTER) {
            int f_lc = cui_input(ui, "an-lc-filter", au->logcat_filter, sizeof au->logcat_filter,
                                 .placeholder = "Filter tag / text...",
                                 .size = CUI_SIZE_SM,
                                 .font_size = 11.0f,
                                 .clearable = true,
                                 .bg = inp_bg,
                                 .border_color = bdr,
                                 .width = CUI_FILL);
            (void)f_lc;

            static const char k_lvl_chars[5] = { 'V', 'D', 'I', 'W', 'E' };
            static const char *const k_lvl_tips[5] = {
                "Level: Verbose+", "Level: Debug+", "Level: Info+",
                "Level: Warn+", "Level: Error+"
            };
            static const char *const k_lvl_ids[5] = {
                "an-lc-lvl-0", "an-lc-lvl-1", "an-lc-lvl-2", "an-lc-lvl-3", "an-lc-lvl-4"
            };
            cui_row(ui, .gap = 2, .align = CUI_ALIGN_CENTER) {
                for (int li = 0; li < 5; ++li) {
                    bool sel = (au->logcat_min_level == li);
                    cui_id lid = cui_make_id(ui, k_lvl_ids[li]);
                    bool lhov = !hover_blocked && pt_in_rect(cui_get_rect(ui, lid), mp);
                    cui_color lcol = logcat_level_color(ui, k_lvl_chars[li]);
                    cui_color lbg = sel
                        ? cui_mix(bg, lcol, dark ? 0.26f : 0.16f)
                        : (lhov ? android_hover_bg(ui, dark ? 0.10f : 0.06f)
                                : CUI_RGBA(0x00000001u));
                    bool lclk = cui_card_begin(ui, &(cui_card_opts){
                        .id = k_lvl_ids[li],
                        .width = CUI_PX(18),
                        .height = CUI_PX(22),
                        .pad = 1,
                        .hoverable = true,
                        .radius = 4.0f,
                        .border = sel ? 1.0f : -1.0f,
                        .border_color = sel ? cui_alpha(lcol, 0.55f) : bdr,
                        .bg = lbg,
                    });
                    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL,
                            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                        char ch[2] = { k_lvl_chars[li], '\0' };
                        cui_text(ui, ch, .font = CUI_FONT_MONO, .size = 10.0f,
                                 .color = sel ? lcol : CUI_COLOR_TEXT_MUTED, .nowrap = true);
                    }
                    cui_card_end(ui);
                    if (!hover_blocked) cui_tooltip(ui, k_lvl_tips[li]);
                    if (lclk && !hover_blocked) {
                        au->logcat_min_level = li;
                        lc_reset_follow(au, true);
                    }
                }
            }
        }

        cui_separator(ui);

        /* Scrollable, selectable log lines (horizontal scroll isolates sidebar width) */
        const float lc_at_bottom_px = LC_ROW_H * 1.2f; /* ~20px (~1 line) */
        const float lc_away_hyst_px = LC_ROW_H * 2.2f; /* ~37px: strictly > at_bottom to prevent bounce */
        cui_rect scroll_r = cui_get_rect(ui, cui_make_id(ui, "an-lc-scroll"));
        cui_rect canvas_r = cui_get_rect(ui, cui_make_id(ui, "an-lc-canvas"));
        bool has_scroll_layout = (matched_count > 0 && scroll_r.h > 0.0f && canvas_r.h > 0.0f);
        float cur_scroll_y = has_scroll_layout ? (scroll_r.y - canvas_r.y) : 0.0f;
        if (cur_scroll_y < 0.0f) cur_scroll_y = 0.0f;
        float cur_max_y = has_scroll_layout ? (canvas_r.h - scroll_r.h) : 0.0f;
        if (cur_max_y < 0.0f) cur_max_y = 0.0f;
        float dist_bottom = cur_max_y - cur_scroll_y;
        if (dist_bottom < 0.0f) dist_bottom = 0.0f;
        /* Subtract single-frame streaming growth so new lines don't hide bottom arrival */
        float grew = (has_scroll_layout && au->logcat_prev_content_h > 0.0f &&
                      canvas_r.h > au->logcat_prev_content_h)
            ? (canvas_r.h - au->logcat_prev_content_h) : 0.0f;
        float eff_dist_bottom = dist_bottom - grew;
        if (eff_dist_bottom < 0.0f) eff_dist_bottom = 0.0f;

        cui_vec2 wheel = cui_scroll_delta(ui);
        bool shift_held = (cui_key_mods(ui) & CUI_MOD_SHIFT) != 0;
        bool in_scroll = !hover_blocked && pt_in_rect(scroll_r, mp);
        bool wheel_up = in_scroll && !shift_held && wheel.y > 0.0f;
        bool wheel_down = in_scroll && !shift_held && wheel.y < 0.0f;

        bool was_bar_dragging = au->logcat_bar_dragging;
        bool bar_clicked = in_scroll && !app->file_ctx_swallow_left && cur_max_y > 1.0f &&
                           mp.x >= scroll_r.x + scroll_r.w - 14.0f &&
                           cui_mouse_clicked(ui, CUI_MOUSE_LEFT);
        if (bar_clicked) {
            au->logcat_bar_dragging = true;
            au->logcat_follow = false;
            au->logcat_scroll_away_seen = true;
            au->logcat_scroll_frames = 0;
        }
        if (!cui_mouse_down(ui, CUI_MOUSE_LEFT)) {
            au->logcat_bar_dragging = false;
        }

        if (!has_scroll_layout || au->logcat_bar_dragging || au->logcat_scroll_frames > 0) {
            au->logcat_target_valid = false;
        } else if (wheel_up || wheel_down) {
            if (!au->logcat_target_valid) {
                au->logcat_target_y = cur_scroll_y;
                au->logcat_target_valid = true;
            }
            au->logcat_target_y -= wheel.y * 44.0f;
            if (au->logcat_target_y < 0.0f) au->logcat_target_y = 0.0f;
            if (au->logcat_target_y > cur_max_y) au->logcat_target_y = cur_max_y;
        } else if (fabsf(cur_scroll_y - au->logcat_prev_scroll_y) < 0.25f) {
            au->logcat_target_y = cur_scroll_y;
            au->logcat_target_valid = true;
        }

        if (wheel_up && cur_max_y > 1.0f) {
            au->logcat_follow = false;
            au->logcat_scroll_away_seen = (eff_dist_bottom > lc_away_hyst_px);
            au->logcat_scroll_frames = 0;
        } else if (au->logcat_bar_dragging && !bar_clicked && has_scroll_layout && cur_max_y > 1.0f) {
            au->logcat_scroll_frames = 0;
            if (eff_dist_bottom <= lc_at_bottom_px) {
                au->logcat_follow = true;
                au->logcat_scroll_away_seen = false;
                au->logcat_has_sel = false;
            } else {
                au->logcat_follow = false;
                au->logcat_scroll_away_seen = true;
            }
        } else if (was_bar_dragging && !au->logcat_bar_dragging &&
                   has_scroll_layout && cur_max_y > 1.0f) {
            if (eff_dist_bottom <= lc_at_bottom_px) {
                au->logcat_follow = true;
                au->logcat_scroll_away_seen = false;
                au->logcat_has_sel = false;
                au->logcat_scroll_frames = 2;
                cui_request_redraw(ui);
            } else {
                au->logcat_follow = false;
                au->logcat_scroll_away_seen = true;
                au->logcat_scroll_frames = 0;
            }
        } else if (has_scroll_layout && au->logcat_scroll_frames == 0 && cur_max_y > 1.0f) {
            if (au->logcat_follow && !au->logcat_has_sel) {
                if (dist_bottom > lc_at_bottom_px &&
                    au->logcat_prev_content_h > 0.0f &&
                    canvas_r.h >= au->logcat_prev_content_h - 1.0f &&
                    cur_scroll_y < au->logcat_prev_scroll_y - 1.0f) {
                    au->logcat_follow = false;
                    au->logcat_scroll_away_seen = (eff_dist_bottom > lc_away_hyst_px);
                }
            } else if (!au->logcat_selecting) {
                if (eff_dist_bottom > lc_away_hyst_px) au->logcat_scroll_away_seen = true;
                float prev_max_y = cur_max_y - grew;
                if (prev_max_y < 0.0f) prev_max_y = 0.0f;
                bool target_at_bottom = au->logcat_target_valid &&
                    au->logcat_target_y >= prev_max_y - lc_at_bottom_px;
                if ((au->logcat_scroll_away_seen && eff_dist_bottom <= lc_at_bottom_px) ||
                    (wheel_down && (eff_dist_bottom <= lc_at_bottom_px || target_at_bottom))) {
                    au->logcat_follow = true;
                    au->logcat_scroll_away_seen = false;
                    au->logcat_has_sel = false;
                    au->logcat_scroll_frames = 2;
                    cui_request_redraw(ui);
                }
            }
        }
        if (has_scroll_layout) {
            au->logcat_prev_scroll_y = cur_scroll_y;
            au->logcat_prev_content_h = canvas_r.h;
        }
        float desired_content_h = matched_count > 0
            ? (LC_PAD_Y * 2.0f + (float)matched_count * LC_ROW_H) : 0.0f;
        /* Exact target instead of 1e9f so an upward wheel tick on the next frame is never eaten */
        float bottom_y = (scroll_r.h > 0.0f && desired_content_h > scroll_r.h)
            ? (ceilf(desired_content_h - scroll_r.h) + 1.0f) : 0.0f;

        cui_scroll(ui, .id = "an-lc-scroll", .width = CUI_FILL, .height = CUI_FILL,
                   .horizontal = true, .fade_edges = true, .fade_color = bg) {
            if (matched_count == 0) {
                cui_box(ui, .width = CUI_FILL, .pad_x = 10, .pad_y = 14,
                        .align = CUI_ALIGN_CENTER) {
                    char empty_msg[240];
                    if (au->logcat_cache_count == 0) {
                        if (snap->logcat_app_id[0]) {
                            snprintf(empty_msg, sizeof empty_msg,
                                     snap->logcat_app_pid > 0
                                         ? "Waiting for logs from %.160s..."
                                         : "Waiting for %.160s to start...",
                                     snap->logcat_app_id);
                        } else {
                            snprintf(empty_msg, sizeof empty_msg,
                                     "Waiting for logcat output...");
                        }
                    } else {
                        snprintf(empty_msg, sizeof empty_msg,
                                 "No log entries match the current filter.");
                    }
                    cui_text(ui, empty_msg,
                             .size = 11.0f, .color = CUI_COLOR_TEXT_MUTED,
                             .align = CUI_TEXT_CENTER);
                }
            } else {
                float content_w = LC_PAD_X * 2.0f + au->logcat_max_line_w + 16.0f;
                if (scroll_r.w > content_w) content_w = scroll_r.w;
                float content_h = LC_PAD_Y * 2.0f + (float)matched_count * LC_ROW_H;
                if (scroll_r.h > content_h) content_h = scroll_r.h;

                cui_id canvas_id = cui_make_id(ui, "an-lc-canvas");
                bool canvas_focused = cui_is_focused(ui, canvas_id);
                logcat_paint_data pd = {
                    .entries = au->logcat_cache,
                    .vis_idx = au->logcat_vis_idx,
                    .vis_count = matched_count,
                    .view_r = scroll_r,
                    .has_sel = has_sel,
                    .focused = canvas_focused,
                    .sr = sel_sr,
                    .sc = sel_sc,
                    .er = sel_er,
                    .ec = sel_ec,
                };
                cui_canvas_opts copts = {
                    .focusable = true,
                    .text_input = false,
                    .capture_wheel = false,
                };
                cui_canvas_state cs = cui_canvas_ex(ui, "an-lc-canvas",
                                                    CUI_PX(content_w), CUI_PX(content_h),
                                                    paint_logcat_canvas, &pd, sizeof pd, &copts);
                bool interactive = !cs.covered && !hover_blocked;
                if (au->logcat_want_focus) {
                    cui_set_focus(ui, cs.id);
                    au->logcat_want_focus = false;
                }
                if (interactive && (cs.hovered || au->logcat_selecting)) {
                    cui_set_cursor(ui, CUI_CURSOR_TEXT);
                }
                if (!mcode_ui_any_modal_open(app) && !cs.covered && cs.hovered &&
                    cui_mouse_clicked(ui, CUI_MOUSE_RIGHT)) {
                    au->logcat_selecting = false;
                    cui_set_focus(ui, cs.id);
                    mcode_ui_open_logcat_context_menu(app, ui);
                    cui_request_redraw(ui);
                }
                if (interactive && !app->file_ctx_swallow_left && cs.hovered &&
                    cui_mouse_clicked(ui, CUI_MOUSE_LEFT)) {
                    cui_set_focus(ui, cs.id);
                    int ri = 0, col = 0;
                    lc_hit_point(ui, au, cs.mouse, &ri, &col);
                    const mcode_android_log_entry *ent = &au->logcat_cache[au->logcat_vis_idx[ri]];
                    char line[336];
                    int len = format_logcat_row(ent, line, sizeof line);
                    int clicks = cui_mouse_clicks(ui);
                    if (clicks >= 3) {
                        au->logcat_sel_anchor_seq = ent->seq;
                        au->logcat_sel_anchor_col = 0;
                        au->logcat_sel_focus_seq = ent->seq;
                        au->logcat_sel_focus_col = len;
                        au->logcat_has_sel = (len > 0);
                        au->logcat_selecting = true;
                        au->logcat_sel_mode = 3;
                    } else if (clicks == 2) {
                        int a = col, b = col;
                        if (a > 0 && (a == len || !lc_is_word_byte((unsigned char)line[a])) &&
                            lc_is_word_byte((unsigned char)line[a - 1])) {
                            a--;
                            b = a;
                        }
                        if (a < len && lc_is_word_byte((unsigned char)line[a])) {
                            while (a > 0 && lc_is_word_byte((unsigned char)line[a - 1])) a--;
                            while (b < len && lc_is_word_byte((unsigned char)line[b])) b++;
                        }
                        au->logcat_sel_anchor_seq = ent->seq;
                        au->logcat_sel_anchor_col = a;
                        au->logcat_sel_focus_seq = ent->seq;
                        au->logcat_sel_focus_col = b;
                        au->logcat_has_sel = (b > a);
                        au->logcat_selecting = true;
                        au->logcat_sel_mode = 2;
                    } else {
                        if ((cui_key_mods(ui) & CUI_MOD_SHIFT) && au->logcat_has_sel) {
                            au->logcat_sel_focus_seq = ent->seq;
                            au->logcat_sel_focus_col = col;
                        } else {
                            au->logcat_sel_anchor_seq = ent->seq;
                            au->logcat_sel_anchor_col = col;
                            au->logcat_sel_focus_seq = ent->seq;
                            au->logcat_sel_focus_col = col;
                            au->logcat_has_sel = true;
                        }
                        au->logcat_selecting = true;
                        au->logcat_sel_mode = 1;
                    }
                    cui_request_redraw(ui);
                }
                if (au->logcat_selecting) {
                    if (interactive && cui_mouse_down(ui, CUI_MOUSE_LEFT)) {
                        if (au->logcat_sel_mode == 1) {
                            int ri = 0, col = 0;
                            lc_hit_point(ui, au, cs.mouse, &ri, &col);
                            const mcode_android_log_entry *ent =
                                &au->logcat_cache[au->logcat_vis_idx[ri]];
                            if (ent->seq != au->logcat_sel_focus_seq ||
                                col != au->logcat_sel_focus_col) {
                                au->logcat_sel_focus_seq = ent->seq;
                                au->logcat_sel_focus_col = col;
                                cui_request_redraw(ui);
                            }
                        } else if (au->logcat_sel_mode == 3) {
                            int ri = 0, col = 0;
                            lc_hit_point(ui, au, cs.mouse, &ri, &col);
                            const mcode_android_log_entry *ent =
                                &au->logcat_cache[au->logcat_vis_idx[ri]];
                            char line[336];
                            int len = format_logcat_row(ent, line, sizeof line);
                            int fcol = (ent->seq < au->logcat_sel_anchor_seq) ? 0 : len;
                            int acol = 0;
                            if (ent->seq < au->logcat_sel_anchor_seq) {
                                int ar = lc_find_row_for_seq(au, au->logcat_sel_anchor_seq, NULL);
                                if (ar >= 0) {
                                    char aline[336];
                                    acol = format_logcat_row(
                                        &au->logcat_cache[au->logcat_vis_idx[ar]],
                                        aline, sizeof aline);
                                }
                            }
                            if (ent->seq != au->logcat_sel_focus_seq ||
                                fcol != au->logcat_sel_focus_col ||
                                acol != au->logcat_sel_anchor_col) {
                                au->logcat_sel_anchor_col = acol;
                                au->logcat_sel_focus_seq = ent->seq;
                                au->logcat_sel_focus_col = fcol;
                                cui_request_redraw(ui);
                            }
                        }
                    } else {
                        au->logcat_selecting = false;
                        if (au->logcat_sel_anchor_seq == au->logcat_sel_focus_seq &&
                            au->logcat_sel_anchor_col == au->logcat_sel_focus_col) {
                            au->logcat_has_sel = false;
                        }
                        cui_request_redraw(ui);
                    }
                }
                if (interactive && cs.focused) {
                    cui_claim_text_input(ui, cs.id, false, (cui_rect){ 0 });
                    int mods = cui_key_mods(ui);
                    bool primary = (mods & CUI_MOD_PRIMARY) != 0;
                    if (primary && cui_key_pressed(ui, CUI_KEY_A)) {
                        cui_key_consume(ui, CUI_KEY_A);
                        lc_select_all(au);
                        cui_request_redraw(ui);
                    }
                    if (primary && cui_key_pressed(ui, CUI_KEY_C)) {
                        int sr = 0, sc = 0, er = 0, ec = 0;
                        if (lc_resolve_selection(au, &sr, &sc, &er, &ec)) {
                            cui_key_consume(ui, CUI_KEY_C);
                            (void)lc_copy_selection(ui, au, sr, sc, er, ec);
                        }
                    }
                    if (primary && cui_key_pressed(ui, CUI_KEY_L)) {
                        cui_key_consume(ui, CUI_KEY_L);
                        int sr = 0, sc = 0, er = 0, ec = 0;
                        if (lc_resolve_selection(au, &sr, &sc, &er, &ec)) {
                            (void)lc_send_selection_or_visible_to_chat(app, ui, au, true,
                                                                       sr, sc, er, ec);
                        } else if (has_crash) {
                            (void)lc_send_last_crash_to_chat(app, ui, au);
                        } else {
                            (void)lc_send_selection_or_visible_to_chat(app, ui, au, false,
                                                                       0, 0, 0, 0);
                        }
                    }
                    if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
                        cui_key_consume(ui, CUI_KEY_ESCAPE);
                        if (au->logcat_has_sel) {
                            au->logcat_has_sel = false;
                            au->logcat_selecting = false;
                        } else {
                            cui_set_focus(ui, 0);
                        }
                        cui_request_redraw(ui);
                    }
                }
            }
        }
        if (au->logcat_follow && !au->snap.logcat_paused &&
            !au->logcat_selecting && !au->logcat_bar_dragging && !au->logcat_has_sel) {
            if (matched_count > 0 && scroll_r.h <= 0.0f) {
                cui_request_redraw(ui);
            } else if (au->logcat_scroll_frames > 0 || (has_scroll_layout && dist_bottom > 2.0f)) {
                cui_scroll_jump(ui, "an-lc-scroll", bottom_y);
                if (au->logcat_scroll_frames > 0) au->logcat_scroll_frames--;
                cui_request_redraw(ui);
            }
        } else {
            au->logcat_scroll_frames = 0;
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
    app->emulator_auto_opened = false;
    app->ios_active = false;
    app->project_search_active = false;
    app->project_search_restore_focus = 0;
    if (au && au->mgr) {
        sync_android_sdk_setting(app, au);
        mcode_android_set_active(au->mgr, true);
        mcode_android_refresh(au->mgr);
    }
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_close_android_emulator(mcode_app *app, cui_ctx *ui) {
    if (!app) return;
    app->emulator_open = false;
    app->emulator_active = false;
    app->emulator_auto_opened = false;
    if (app->android_ui) {
        mcode_android_ui *au = app->android_ui;
        if (au->pending_run || au->snap.app_running) {
            mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_ANDROID);
        }
        au->pending_run = false;
        if (au->mgr) {
            if (au->snap.app_running) mcode_android_cancel_run(au->mgr);
            mcode_android_set_active(au->mgr, false);
            mcode_android_stop_emulators(au->mgr);
            mcode_android_get_snapshot(au->mgr, &au->snap);
        }
    }
    if (ui) {
        if (cui_popover_is_open(ui, "an-dev-pop")) cui_popover_close(ui, "an-dev-pop");
        if (cui_popover_is_open(ui, "an-more-pop")) cui_popover_close(ui, "an-more-pop");
        cui_request_redraw(ui);
    }
}

void mcode_ui_toggle_android_emulator(mcode_app *app, cui_ctx *ui) {
    if (!app) return;
    if (app->store.show_diff_panel && app->emulator_open && app->emulator_active) {
        mcode_ui_close_android_emulator(app, ui);
        return;
    }
    mcode_ui_open_android_emulator(app, ui);
}

int mcode_ui_active_android_project_kind(mcode_app *app) {
    if (!app) return MCODE_ANDROID_PROJ_NONE;
    char workdir[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref rem;
    memset(&rem, 0, sizeof rem);
    mcode_project *proj = NULL;
    bool has_ws = mcode_ui_active_workspace(app, workdir, sizeof workdir,
                                            NULL, &rem, &proj, NULL);
    if (!has_ws || !proj || !workdir[0] || mcode_remote_ws_is_set(&rem) ||
        mcode_project_is_remote(proj)) {
        if (app->android_tab_synced_path[0] != '\0') {
            app->android_tab_synced_path[0] = '\0';
            if (app->emulator_auto_opened && !app->emulator_active &&
                !mcode_ui_android_is_connected(app) && !mcode_ui_android_is_starting_run(app)) {
                app->emulator_open = false;
                app->emulator_auto_opened = false;
            }
        }
        app->android_project_checked_path[0] = '\0';
        app->android_project_kind = MCODE_ANDROID_PROJ_NONE;
        app->android_release_aab_path[0] = '\0';
        return MCODE_ANDROID_PROJ_NONE;
    }
    int prev_kind = app->android_project_kind;
    if (strcmp(app->android_project_checked_path, workdir) != 0) {
        snprintf(app->android_project_checked_path,
                 sizeof app->android_project_checked_path, "%s", workdir);
        app->android_release_aab_path[0] = '\0';
        mcode_android_project_kind kind = mcode_android_detect_project(workdir);
        if (kind == MCODE_ANDROID_PROJ_NONE && proj->path[0] &&
            strcmp(proj->path, workdir) != 0) {
            kind = mcode_android_detect_project(proj->path);
        }
        app->android_project_kind = (int)kind;
    }
    bool path_changed = (strcmp(app->android_tab_synced_path, workdir) != 0);
    bool became_android = (!path_changed && prev_kind == MCODE_ANDROID_PROJ_NONE &&
                           app->android_project_kind != MCODE_ANDROID_PROJ_NONE);
    if (path_changed) {
        snprintf(app->android_tab_synced_path, sizeof app->android_tab_synced_path, "%s", workdir);
    }
    if ((path_changed || became_android) && app->android_project_kind != MCODE_ANDROID_PROJ_NONE) {
        if (!app->emulator_open) {
            app->emulator_open = true;
            app->emulator_auto_opened = true;
        }
    } else if (path_changed && app->android_project_kind == MCODE_ANDROID_PROJ_NONE) {
        if (app->emulator_auto_opened && !app->emulator_active &&
            !mcode_ui_android_is_connected(app) && !mcode_ui_android_is_starting_run(app)) {
            app->emulator_open = false;
            app->emulator_auto_opened = false;
        }
    }
    return app->android_project_kind;
}

bool mcode_ui_android_is_starting_run(const mcode_app *app) {
    return app && app->android_ui &&
           (app->android_ui->pending_run || app->android_ui->snap.app_running);
}

static const char *android_run_error_label(const char *status) {
    if (status) {
        if (strncmp(status, "Build failed", 12) == 0) return "Android build failed";
        if (strncmp(status, "Install failed", 14) == 0) return "Android install failed";
        if (strncmp(status, "Launch failed", 13) == 0) return "Android launch failed";
    }
    return "Android run failed";
}

static void dispatch_android_debug_run(mcode_app *app, cui_ctx *ui, mcode_android_ui *au,
                                       const char *workdir, mcode_android_project_kind kind) {
    if (!app || !au || !workdir || !workdir[0]) return;
    if (au->mgr) {
        char app_id[192] = "";
        if (mcode_android_detect_app_id(workdir, app_id, sizeof app_id) && app_id[0]) {
            mcode_android_set_logcat_app(au->mgr, app_id);
            au->logcat_has_sel = false;
            au->logcat_selecting = false;
            lc_reset_follow(au, true);
        }
    }
    mcode_android_shell_kind shell = MCODE_ANDROID_SHELL_POSIX;
#ifdef _WIN32
    shell = mcode_default_terminal_shell(NULL, 0)
        ? MCODE_ANDROID_SHELL_POWERSHELL
        : MCODE_ANDROID_SHELL_CMD;
#endif
    char cmd[2048] = "";
    if (!mcode_android_build_run_cmd(workdir, kind,
                                     au->snap.selected_serial,
                                     au->snap.adb_path,
                                     au->snap.sdk_root,
                                     shell, cmd, sizeof cmd)) {
        mcode_ui_mobile_run_set_error(app, MCODE_RUN_TARGET_ANDROID,
                                      "Android run failed",
                                      "Could not build Android debug run command.", NULL);
        if (ui) cui_request_redraw(ui);
        return;
    }
    mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_ANDROID);
    mcode_ui_run_terminal_cmd(app, ui, cmd, workdir);
}

void mcode_ui_run_android_debug(mcode_app *app, cui_ctx *ui) {
    if (!app) return;
    char workdir[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref rem;
    memset(&rem, 0, sizeof rem);
    mcode_project *proj = NULL;
    bool has_ws = mcode_ui_active_workspace(app, workdir, sizeof workdir,
                                            NULL, &rem, &proj, NULL);
    mcode_android_project_kind kind = (mcode_android_project_kind)mcode_ui_active_android_project_kind(app);
    if (!has_ws || !proj || !workdir[0] || kind == MCODE_ANDROID_PROJ_NONE) {
        if (ui && app->chrome) {
            app_chrome_notify(app->chrome, ui, "Active project is not an Android project.",
                              CUI_TONE_WARNING);
        }
        return;
    }

    bool already_active = app->store.show_diff_panel && app->emulator_open && app->emulator_active;
    mcode_android_ui *au = ensure_android_ui(app);
    if (!au || !au->mgr) return;

    mcode_android_get_snapshot(au->mgr, &au->snap);
    bool was_running = au->snap.app_running || au->pending_run;

    if (!already_active) {
        /* Open the emulator tab, or switch to it if it already exists */
        mcode_ui_open_android_emulator(app, ui);
        if (was_running) return;
    } else {
        if (was_running) {
            au->pending_run = false;
            if (au->snap.app_running) mcode_android_cancel_run(au->mgr);
            mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_ANDROID);
            if (ui) cui_request_redraw(ui);
            return;
        }
        sync_android_sdk_setting(app, au);
        mcode_android_set_active(au->mgr, true);
    }

    /* Native Gradle Android projects run via the dedicated build/install/launch worker
     * (boot_completed + pm path + assembleDebug + output-metadata.json + adb install -r -t + am start -W). */
    if (kind == MCODE_ANDROID_PROJ_GRADLE) {
        au->pending_run = false;
        char app_id[192] = "";
        if (mcode_android_detect_app_id(workdir, app_id, sizeof app_id) && app_id[0]) {
            mcode_android_set_logcat_app(au->mgr, app_id);
            au->logcat_has_sel = false;
            au->logcat_selecting = false;
            lc_reset_follow(au, true);
        }
        if (mcode_android_run_debug(au->mgr, workdir)) {
            mcode_android_get_snapshot(au->mgr, &au->snap);
            mcode_ui_mobile_run_set_running(
                app, MCODE_RUN_TARGET_ANDROID,
                au->snap.app_run_stage[0] ? au->snap.app_run_stage : "Starting Android run...");
        }
        if (ui) cui_request_redraw(ui);
        return;
    }

    /* Framework CLIs (Flutter / React Native / Expo / Capacitor) run interactively in the terminal. */
    mcode_android_get_snapshot(au->mgr, &au->snap);
    if (au->snap.connected && au->snap.selected_serial[0]) {
        au->pending_run = false;
        dispatch_android_debug_run(app, ui, au, workdir, kind);
        return;
    }

    au->pending_run = true;
    au->pending_run_kind = (int)kind;
    snprintf(au->pending_run_workdir, sizeof au->pending_run_workdir, "%s", workdir);
    au->pending_run_started_at = mcode_now_mono();
    au->pending_run_avd_launched = au->snap.launching;
    au->pending_run_wait_gen = au->snap.discover_gen;
    mcode_ui_mobile_run_set_running(
        app, MCODE_RUN_TARGET_ANDROID,
        au->snap.launching ? "Starting Android emulator..." : "Checking Android device...");
    if (already_active && !au->snap.refreshing && !au->snap.launching) {
        mcode_android_refresh(au->mgr);
    }
    if (ui) cui_request_redraw(ui);
}

void mcode_ui_build_android_aab(mcode_app *app, cui_ctx *ui) {
    if (!app) return;
    char workdir[MCODE_PATH_MAX] = "";
    mcode_remote_ws_ref rem;
    memset(&rem, 0, sizeof rem);
    mcode_project *proj = NULL;
    bool has_ws = mcode_ui_active_workspace(app, workdir, sizeof workdir,
                                            NULL, &rem, &proj, NULL);
    mcode_android_project_kind kind =
        (mcode_android_project_kind)mcode_ui_active_android_project_kind(app);
    if (!has_ws || !proj || !workdir[0] || kind == MCODE_ANDROID_PROJ_NONE) {
        if (ui && app->chrome) {
            app_chrome_notify(app->chrome, ui, "Active project is not an Android project.",
                              CUI_TONE_WARNING);
        }
        return;
    }

    mcode_android_ui *au = ensure_android_ui(app);
    if (!au || !au->mgr) return;
    mcode_android_get_snapshot(au->mgr, &au->snap);
    if (au->snap.aab_building) {
        mcode_android_cancel_aab(au->mgr);
        mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_ANDROID);
        if (ui) cui_request_redraw(ui);
        return;
    }

    /* Reuse saved project signing info directly once previously built & saved */
    if (project_has_android_signing(proj)) {
        if (!android_file_exists(proj->android_sign_store_path)) {
            open_aab_signing_dialog(app, ui, au, proj, workdir, kind,
                                    "Saved keystore file was not found. Browse for it or create a new one.");
            return;
        }
        mcode_android_signing signing;
        memset(&signing, 0, sizeof signing);
        snprintf(signing.store_path, sizeof signing.store_path, "%s", proj->android_sign_store_path);
        snprintf(signing.store_pass, sizeof signing.store_pass, "%s", proj->android_sign_store_pass);
        snprintf(signing.key_alias, sizeof signing.key_alias, "%s", proj->android_sign_key_alias);
        snprintf(signing.key_pass, sizeof signing.key_pass, "%s", proj->android_sign_key_pass);
        /* Remember tried fields in case signing fails and we reopen the dialog */
        snprintf(au->aab_project_id, sizeof au->aab_project_id, "%s", proj->id);
        snprintf(au->aab_workdir, sizeof au->aab_workdir, "%s", workdir);
        au->aab_project_kind = (int)kind;
        snprintf(au->aab_store_path, sizeof au->aab_store_path, "%s", signing.store_path);
        snprintf(au->aab_store_pass, sizeof au->aab_store_pass, "%s", signing.store_pass);
        snprintf(au->aab_key_alias, sizeof au->aab_key_alias, "%s", signing.key_alias);
        snprintf(au->aab_key_pass, sizeof au->aab_key_pass, "%s", signing.key_pass);
        (void)start_signed_aab_build(app, ui, au, proj->id, workdir, kind, &signing);
        memset(&signing, 0, sizeof signing);
        return;
    }

    open_aab_signing_dialog(app, ui, au, proj, workdir, kind, NULL);
}

bool mcode_ui_android_is_connected(const mcode_app *app) {
    if (!app || !app->android_ui) return false;
    return app->android_ui->snap.connected;
}

bool mcode_ui_android_is_stopping(const mcode_app *app) {
    if (!app || !app->android_ui) return false;
    return app->android_ui->snap.stopping;
}

bool mcode_ui_android_has_modal_open(const mcode_app *app) {
    if (!app || !app->android_ui) return false;
    return app->android_ui->create_avd_open || app->android_ui->aab_dialog_open;
}

bool mcode_ui_android_install_apk(mcode_app *app, cui_ctx *ui, const char *apk_path) {
    if (!app || !apk_path || !apk_path[0]) return false;
    mcode_android_ui *au = ensure_android_ui(app);
    if (!au || !au->mgr) return false;
    bool started = mcode_android_install_apk(au->mgr, apk_path);
    if (started) {
        mcode_android_get_snapshot(au->mgr, &au->snap);
    }
    if (ui && app->chrome) {
        if (started) {
            const char *s1 = strrchr(apk_path, '/');
            const char *s2 = strrchr(apk_path, '\\');
            const char *s = (s2 && (!s1 || s2 > s1)) ? s2 : s1;
            const char *base = s ? (s + 1) : apk_path;
            char msg[224];
            snprintf(msg, sizeof msg, "Installing %.180s...", base);
            app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
        } else if (au->snap.apk_installing || au->snap.media_copying) {
            app_chrome_notify(app->chrome, ui, "A transfer or installation is already in progress.",
                              CUI_TONE_INFO);
        } else {
            app_chrome_notify(app->chrome, ui, "Connect an Android device to install packages.",
                              CUI_TONE_WARNING);
        }
    }
    return started;
}

static bool push_android_media_files(mcode_app *app, cui_ctx *ui,
                                     const char *const *paths, int count) {
    if (!app || !paths || count <= 0) return false;
    mcode_android_ui *au = ensure_android_ui(app);
    if (!au || !au->mgr) return false;
    bool started = mcode_android_push_media(au->mgr, paths, count);
    if (started) {
        mcode_android_get_snapshot(au->mgr, &au->snap);
    }
    if (ui && app->chrome) {
        if (started) {
            char msg[224];
            if (count == 1) {
                const char *s1 = strrchr(paths[0], '/');
                const char *s2 = strrchr(paths[0], '\\');
                const char *s = (s2 && (!s1 || s2 > s1)) ? s2 : s1;
                const char *base = s ? (s + 1) : paths[0];
                snprintf(msg, sizeof msg, "Copying %.170s to Android...", base);
            } else {
                snprintf(msg, sizeof msg, "Copying %d files to Android...", count);
            }
            app_chrome_notify(app->chrome, ui, msg, CUI_TONE_INFO);
        } else if (au->snap.apk_installing || au->snap.media_copying) {
            app_chrome_notify(app->chrome, ui, "A transfer or installation is already in progress.",
                              CUI_TONE_INFO);
        } else {
            app_chrome_notify(app->chrome, ui, "Connect an Android device to copy media.",
                              CUI_TONE_WARNING);
        }
    }
    return started;
}

void mcode_ui_android_draw_dialogs(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui || !app->android_ui) return;
    mcode_android_ui *au = app->android_ui;

    cui_dialog(ui, "Create Android Virtual Device", &au->create_avd_open,
               .description = "Create a new AVD from an installed Android SDK system image.",
               .width = 460) {
        bool do_submit = false;

        int f_name = cui_input(ui, "an-avd-name", au->create_avd_name, sizeof au->create_avd_name,
                               .label = "Device Name",
                               .placeholder = "e.g. Pixel 9 API 35",
                               .width = CUI_FILL);
        cui_id name_id = cui_last_id(ui);
        if (au->create_avd_want_focus && name_id != 0) {
            cui_set_focus(ui, name_id);
            cui_request_redraw(ui);
            au->create_avd_want_focus = false;
        }
        if (f_name & CUI_CHANGED) au->create_avd_err[0] = '\0';
        if (f_name & CUI_SUBMITTED) do_submit = true;

        int preset_count = 0;
        const mcode_android_device_preset *presets = mcode_android_device_presets(&preset_count);
        const char *preset_labels[8];
        if (preset_count > 8) preset_count = 8;
        for (int i = 0; i < preset_count; ++i) preset_labels[i] = presets[i].label;
        if (au->create_avd_preset < 0 || au->create_avd_preset >= preset_count) {
            au->create_avd_preset = 0;
        }
        cui_select(ui, "an-avd-preset", preset_labels, preset_count, &au->create_avd_preset,
                   .label = "Device Profile", .width = CUI_FILL);

        if (au->sysimg_count > 0) {
            const char *sys_labels[MCODE_ANDROID_MAX_SYSIMGS];
            for (int i = 0; i < au->sysimg_count; ++i) {
                sys_labels[i] = au->sysimgs[i].label;
            }
            if (au->create_avd_sysimg < 0 || au->create_avd_sysimg >= au->sysimg_count) {
                au->create_avd_sysimg = 0;
            }
            cui_select(ui, "an-avd-sysimg", sys_labels, au->sysimg_count, &au->create_avd_sysimg,
                       .label = "System Image", .width = CUI_FILL);
        } else {
            cui_alert(ui, "No Android system images found in your SDK's system-images folder. Install one via Android Studio SDK Manager or point Settings to your Android SDK directory.",
                      .tone = CUI_TONE_WARNING);
            if (cui_button(ui, "Configure SDK Path…", .variant = CUI_BUTTON_SECONDARY,
                           .size = CUI_SIZE_SM, .icon = CUI_ICON_SETTINGS)) {
                open_android_sdk_settings(app, ui);
            }
        }

        cui_checkbox(ui, "Launch emulator after creating###an-avd-autolaunch",
                     &au->create_avd_autolaunch);

        if (au->create_avd_err[0]) {
            cui_alert(ui, au->create_avd_err, .tone = CUI_TONE_DANGER);
        }

        cui_dialog_footer(ui) {
            if (cui_button(ui, "Cancel", .variant = CUI_BUTTON_SECONDARY)) {
                au->create_avd_open = false;
            }
            if (cui_button(ui, "Create AVD", .variant = CUI_BUTTON_PRIMARY,
                           .icon = CUI_ICON_PLUS,
                           .disabled = (au->sysimg_count == 0))) {
                do_submit = true;
            }
        }

        if (do_submit && au->sysimg_count > 0) {
            const char *sdk = au->snap.sdk_root[0]
                ? au->snap.sdk_root
                : (app->chrome ? app->chrome->settings.mcode.android_sdk_path : "");
            char created_id[MCODE_ANDROID_NAME_MAX] = "";
            char err[256] = "";
            if (mcode_android_create_avd(au->mgr, sdk, au->create_avd_name,
                                         &au->sysimgs[au->create_avd_sysimg],
                                         au->create_avd_preset,
                                         created_id, sizeof created_id,
                                         err, sizeof err)) {
                au->create_avd_open = false;
                au->create_avd_err[0] = '\0';
                if (app->chrome) {
                    char msg[192];
                    snprintf(msg, sizeof msg, "Created AVD \"%s\".", created_id);
                    app_chrome_notify(app->chrome, ui, msg, CUI_TONE_SUCCESS);
                }
                if (au->create_avd_autolaunch && created_id[0]) {
                    mcode_android_launch_avd(au->mgr, created_id);
                }
            } else {
                snprintf(au->create_avd_err, sizeof au->create_avd_err, "%s",
                         err[0] ? err : "Could not create AVD.");
            }
        }
    }

    /* Build Release AAB (Signing & Create New Key Store) Dialog */
    cui_dialog(ui, "Build Release AAB", &au->aab_dialog_open,
               .description = au->aab_create_mode
                   ? "Create a new RSA 2048 upload keystore (.jks) with keytool."
                   : "Sign and build a release Android App Bundle (.aab) without modifying build.gradle.",
               .width = 500) {
        if (au->aab_create_mode) {
            bool do_create = false;
            cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .gap = 6) {
                if (cui_button(ui, "Back###an-ks-back", .variant = CUI_BUTTON_GHOST,
                               .size = CUI_SIZE_SM, .icon = CUI_ICON_ARROW_LEFT)) {
                    au->aab_create_mode = false;
                    au->ks_err[0] = '\0';
                    au->aab_want_focus = true;
                }
                cui_text(ui, "New Key Store", .font = CUI_FONT_MEDIUM, .size = 12.5f,
                         .color = CUI_COLOR_FOREGROUND);
            }

            cui_column(ui, .width = CUI_FILL, .gap = 4) {
                cui_text(ui, "Key Store File", .font = CUI_FONT_MEDIUM, .size = 12.0f,
                         .color = CUI_COLOR_FOREGROUND);
                cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                    int f_kp = cui_input(ui, "an-ks-path", au->ks_path, sizeof au->ks_path,
                                         .placeholder = "~/upload-keystore.jks",
                                         .width = CUI_FILL);
                    cui_id kp_id = cui_last_id(ui);
                    if (au->ks_want_focus && kp_id != 0) {
                        cui_set_focus(ui, kp_id);
                        cui_request_redraw(ui);
                        au->ks_want_focus = false;
                    }
                    if (f_kp & CUI_CHANGED) au->ks_err[0] = '\0';
                    if (f_kp & CUI_SUBMITTED) do_create = true;
                    if (cui_button(ui, "Save As…###an-ks-browse", .variant = CUI_BUTTON_SECONDARY,
                                   .icon = CUI_ICON_FOLDER_OPEN)) {
                        mcode_project *ks_proj = au->aab_project_id[0]
                            ? mcode_store_find_project(&app->store, au->aab_project_id) : NULL;
                        const char *proj_root = (ks_proj && ks_proj->path[0])
                            ? ks_proj->path : au->aab_workdir;
                        char picked[1024] = "";
                        if (android_pick_file(ui, true, "Create Android Key Store", proj_root,
                                              "upload-keystore.jks", NULL, NULL,
                                              picked, sizeof picked)) {
                            snprintf(au->ks_path, sizeof au->ks_path, "%s", picked);
                            au->ks_err[0] = '\0';
                        }
                    }
                }
            }

            cui_row(ui, .width = CUI_FILL, .gap = 8) {
                int f_p1 = cui_input(ui, "an-ks-pass", au->ks_pass, sizeof au->ks_pass,
                                     .label = "Password", .password = true,
                                     .placeholder = "Min 6 characters", .width = CUI_FILL);
                int f_p2 = cui_input(ui, "an-ks-confirm", au->ks_confirm, sizeof au->ks_confirm,
                                     .label = "Confirm Password", .password = true,
                                     .placeholder = "Repeat password", .width = CUI_FILL);
                if ((f_p1 | f_p2) & CUI_CHANGED) au->ks_err[0] = '\0';
                if ((f_p1 | f_p2) & CUI_SUBMITTED) do_create = true;
            }

            cui_row(ui, .width = CUI_FILL, .gap = 8) {
                int f_al = cui_input(ui, "an-ks-alias", au->ks_alias, sizeof au->ks_alias,
                                     .label = "Key Alias", .placeholder = "upload",
                                     .width = CUI_FILL);
                int f_vl = cui_input(ui, "an-ks-validity", au->ks_validity, sizeof au->ks_validity,
                                     .label = "Validity (Years)", .placeholder = "25",
                                     .width = CUI_PX(120));
                if ((f_al | f_vl) & CUI_CHANGED) au->ks_err[0] = '\0';
                if ((f_al | f_vl) & CUI_SUBMITTED) do_create = true;
            }

            cui_row(ui, .width = CUI_FILL, .gap = 8) {
                int f_cn = cui_input(ui, "an-ks-cn", au->ks_cn, sizeof au->ks_cn,
                                     .label = "Name (CN)", .placeholder = "Your Name or App",
                                     .width = CUI_FILL);
                int f_og = cui_input(ui, "an-ks-org", au->ks_org, sizeof au->ks_org,
                                     .label = "Organization", .placeholder = "Optional",
                                     .width = CUI_FILL);
                if ((f_cn | f_og) & CUI_CHANGED) au->ks_err[0] = '\0';
                if ((f_cn | f_og) & CUI_SUBMITTED) do_create = true;
            }

            if (au->ks_err[0]) {
                cui_alert(ui, au->ks_err, .tone = CUI_TONE_DANGER);
            }

            cui_dialog_footer(ui) {
                if (cui_button(ui, "Cancel###an-ks-cancel", .variant = CUI_BUTTON_SECONDARY)) {
                    au->aab_create_mode = false;
                    au->ks_err[0] = '\0';
                    au->aab_want_focus = true;
                }
                if (cui_button(ui, "Create Key Store###an-ks-submit", .variant = CUI_BUTTON_PRIMARY,
                               .icon = CUI_ICON_KEY_ROUND)) {
                    do_create = true;
                }
            }

            if (do_create) {
                if (!au->ks_path[0]) {
                    snprintf(au->ks_err, sizeof au->ks_err, "Choose where to save the keystore file.");
                } else if (strlen(au->ks_pass) < 6) {
                    snprintf(au->ks_err, sizeof au->ks_err, "Password must be at least 6 characters.");
                } else if (strcmp(au->ks_pass, au->ks_confirm) != 0) {
                    snprintf(au->ks_err, sizeof au->ks_err, "Passwords do not match.");
                } else if (!au->ks_alias[0]) {
                    snprintf(au->ks_err, sizeof au->ks_err, "Enter a key alias (for example: upload).");
                } else if (!au->ks_cn[0]) {
                    snprintf(au->ks_err, sizeof au->ks_err, "Enter a certificate name (CN).");
                } else {
                    int years = atoi(au->ks_validity);
                    if (years < 1) years = 25;
                    char err[256] = "";
                    if (mcode_android_create_keystore(au->ks_path, au->ks_pass, au->ks_alias,
                                                      au->ks_pass, au->ks_cn, au->ks_org,
                                                      years, err, sizeof err)) {
                        snprintf(au->aab_store_path, sizeof au->aab_store_path, "%s", au->ks_path);
                        snprintf(au->aab_store_pass, sizeof au->aab_store_pass, "%s", au->ks_pass);
                        snprintf(au->aab_key_alias, sizeof au->aab_key_alias, "%s", au->ks_alias);
                        snprintf(au->aab_key_pass, sizeof au->aab_key_pass, "%s", au->ks_pass);
                        memset(au->ks_pass, 0, sizeof au->ks_pass);
                        memset(au->ks_confirm, 0, sizeof au->ks_confirm);
                        au->ks_err[0] = '\0';
                        au->aab_err[0] = '\0';
                        au->aab_create_mode = false;
                        au->aab_want_focus = true;
                        if (app->chrome) {
                            app_chrome_notify(app->chrome, ui,
                                              "Keystore created. Ready to build signed AAB.",
                                              CUI_TONE_SUCCESS);
                        }
                    } else {
                        snprintf(au->ks_err, sizeof au->ks_err, "%s",
                                 err[0] ? err : "Could not create keystore.");
                    }
                }
            }
        } else {
            bool do_build = false;
            mcode_project *dlg_proj = au->aab_project_id[0]
                ? mcode_store_find_project(&app->store, au->aab_project_id) : NULL;
            bool has_saved = project_has_android_signing(dlg_proj);

            cui_column(ui, .width = CUI_FILL, .gap = 4) {
                cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .gap = 6) {
                    cui_text(ui, "Key Store Path", .font = CUI_FONT_MEDIUM, .size = 12.0f,
                             .color = CUI_COLOR_FOREGROUND, .width = CUI_FILL);
                    if (cui_button(ui, "Create New…###an-aab-create-new",
                                   .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                   .icon = CUI_ICON_PLUS)) {
                        au->ks_path[0] = '\0';
                        memset(au->ks_pass, 0, sizeof au->ks_pass);
                        memset(au->ks_confirm, 0, sizeof au->ks_confirm);
                        snprintf(au->ks_alias, sizeof au->ks_alias, "upload");
                        snprintf(au->ks_validity, sizeof au->ks_validity, "25");
                        snprintf(au->ks_cn, sizeof au->ks_cn, "%s",
                                 (dlg_proj && dlg_proj->name[0]) ? dlg_proj->name : "");
                        au->ks_org[0] = '\0';
                        au->ks_err[0] = '\0';
                        au->aab_alias_count = 0;
                        cui_popover_close(ui, "an-aab-alias-pop");
                        au->aab_create_mode = true;
                        au->ks_want_focus = true;
                    }
                }
                cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                    int f_sp = cui_input(ui, "an-aab-store-path",
                                         au->aab_store_path, sizeof au->aab_store_path,
                                         .placeholder = "/path/to/upload-keystore.jks",
                                         .width = CUI_FILL);
                    cui_id sp_id = cui_last_id(ui);
                    if (au->aab_want_focus && sp_id != 0) {
                        cui_set_focus(ui, sp_id);
                        cui_request_redraw(ui);
                        au->aab_want_focus = false;
                    }
                    if (f_sp & CUI_CHANGED) {
                        au->aab_err[0] = '\0';
                        au->aab_alias_count = 0;
                        cui_popover_close(ui, "an-aab-alias-pop");
                    }
                    if (f_sp & CUI_SUBMITTED) do_build = true;
                    if (cui_button(ui, "Browse…###an-aab-browse", .variant = CUI_BUTTON_SECONDARY,
                                   .icon = CUI_ICON_FOLDER_OPEN)) {
                        const char *proj_root = (dlg_proj && dlg_proj->path[0])
                            ? dlg_proj->path : au->aab_workdir;
                        char picked[1024] = "";
                        if (android_pick_file(ui, false, "Select Android Key Store", proj_root,
                                              NULL, NULL, NULL,
                                              picked, sizeof picked)) {
                            snprintf(au->aab_store_path, sizeof au->aab_store_path, "%s", picked);
                            au->aab_err[0] = '\0';
                            au->aab_alias_count = 0;
                            cui_popover_close(ui, "an-aab-alias-pop");
                        }
                    }
                }
            }

            int f_pw = cui_input(ui, "an-aab-store-pass",
                                 au->aab_store_pass, sizeof au->aab_store_pass,
                                 .label = "Key Store Password", .password = true,
                                 .placeholder = "Keystore password", .width = CUI_FILL);
            if (f_pw & CUI_CHANGED) au->aab_err[0] = '\0';
            if (f_pw & CUI_SUBMITTED) do_build = true;

            cui_row(ui, .width = CUI_FILL, .gap = 8) {
                cui_column(ui, .width = CUI_FILL, .gap = 6) {
                    cui_text(ui, "Key Alias", .font = CUI_FONT_MEDIUM,
                             .color = CUI_COLOR_FOREGROUND, .line_height = 1.35f);
                    cui_row(ui, .width = CUI_FILL, .gap = 4, .align = CUI_ALIGN_CENTER) {
                        int f_al = cui_input(ui, "an-aab-key-alias",
                                             au->aab_key_alias, sizeof au->aab_key_alias,
                                             .placeholder = "e.g. upload",
                                             .width = CUI_FILL);
                        if (f_al & CUI_CHANGED) au->aab_err[0] = '\0';
                        if (f_al & CUI_SUBMITTED) do_build = true;
                        bool alias_pop_open = cui_popover_is_open(ui, "an-aab-alias-pop");
                        if (cui_icon_button(ui, CUI_ICON_KEY_ROUND,
                                            .variant = CUI_BUTTON_SECONDARY,
                                            .selected = alias_pop_open)) {
                            if (alias_pop_open) {
                                cui_popover_close(ui, "an-aab-alias-pop");
                            } else if (!au->aab_store_path[0]) {
                                snprintf(au->aab_err, sizeof au->aab_err,
                                         "Select a keystore file first.");
                            } else if (!au->aab_store_pass[0]) {
                                snprintf(au->aab_err, sizeof au->aab_err,
                                         "Enter the keystore password first to list aliases.");
                            } else {
                                char list_err[256] = "";
                                int cnt = 0;
                                if (mcode_android_list_keystore_aliases(
                                        au->aab_store_path, au->aab_workdir, au->aab_store_pass,
                                        au->aab_aliases, MCODE_ANDROID_MAX_ALIASES, &cnt,
                                        list_err, sizeof list_err)) {
                                    au->aab_alias_count = cnt;
                                    if (cnt > 0) {
                                        au->aab_err[0] = '\0';
                                        cui_popover_open(ui, "an-aab-alias-pop");
                                    } else {
                                        snprintf(au->aab_err, sizeof au->aab_err,
                                                 "No private key aliases found in this keystore.");
                                    }
                                } else {
                                    au->aab_alias_count = 0;
                                    snprintf(au->aab_err, sizeof au->aab_err, "%s",
                                             list_err[0] ? list_err : "Could not read keystore aliases.");
                                }
                            }
                        }
                        if (!alias_pop_open) {
                            cui_tooltip(ui, "Choose key alias from keystore");
                        }
                        bool close_ap = false;
                        cui_popover(ui, "an-aab-alias-pop", .placement = CUI_PLACE_BOTTOM_END,
                                    .width = 220, .pad = 6, .gap = 2) {
                            cui_vec2 amp = cui_mouse_pos(ui);
                            cui_column(ui, .width = CUI_FILL, .gap = 2) {
                                cui_box(ui, .width = CUI_FILL, .pad_x = 8, .pad_top = 2, .pad_bottom = 2) {
                                    cui_text(ui, "Key Aliases", .font = CUI_FONT_MEDIUM,
                                             .size = 10.5f, .color = CUI_COLOR_TEXT_MUTED,
                                             .nowrap = true);
                                }
                                for (int ai = 0; ai < au->aab_alias_count; ++ai) {
                                    bool is_cur = (strcmp(au->aab_aliases[ai], au->aab_key_alias) == 0);
                                    cui_push_id_int(ui, ai);
                                    cui_id rid = cui_make_id(ui, "an-aab-alias-row");
                                    bool rhov = pt_in_rect(cui_get_rect(ui, rid), amp);
                                    cui_color rbg = rhov
                                        ? cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.08f)
                                        : (is_cur ? cui_alpha(cui_color_of(ui, CUI_COLOR_ACCENT), 0.12f)
                                                  : CUI_RGBA(0x00000001u));
                                    bool rclk = cui_card_begin(ui, &(cui_card_opts){
                                        .id = "an-aab-alias-row",
                                        .dir = CUI_ROW,
                                        .align = CUI_ALIGN_CENTER,
                                        .width = CUI_FILL,
                                        .pad_x = 8,
                                        .pad_y = 6,
                                        .gap = 7,
                                        .hoverable = true,
                                        .border = -1.0f,
                                        .radius = 6.0f,
                                        .bg = rbg,
                                    });
                                    cui_icon(ui, CUI_ICON_KEY_ROUND, 11.0f,
                                             is_cur ? CUI_COLOR_ACCENT : CUI_COLOR_TEXT_SECONDARY);
                                    cui_text(ui, au->aab_aliases[ai],
                                             .font = is_cur ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                                             .size = 12.0f, .color = CUI_COLOR_FOREGROUND,
                                             .width = CUI_FILL, .nowrap = true);
                                    if (is_cur) {
                                        cui_icon(ui, CUI_ICON_CHECK, 12.0f, CUI_COLOR_ACCENT);
                                    }
                                    cui_card_end(ui);
                                    if (rclk) {
                                        snprintf(au->aab_key_alias, sizeof au->aab_key_alias,
                                                 "%s", au->aab_aliases[ai]);
                                        au->aab_err[0] = '\0';
                                        close_ap = true;
                                    }
                                    cui_pop_id(ui);
                                }
                            }
                        }
                        if (close_ap) cui_popover_close(ui, "an-aab-alias-pop");
                    }
                }
                int f_kp = cui_input(ui, "an-aab-key-pass",
                                     au->aab_key_pass, sizeof au->aab_key_pass,
                                     .label = "Key Password", .password = true,
                                     .placeholder = "Key password", .width = CUI_FILL);
                if (f_kp & CUI_CHANGED) au->aab_err[0] = '\0';
                if (f_kp & CUI_SUBMITTED) do_build = true;
            }

            cui_text(ui, "Saved for this project once verified; future Release AAB builds reuse it automatically.",
                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED);

            if (au->aab_err[0]) {
                cui_alert(ui, au->aab_err, .tone = CUI_TONE_DANGER);
            }

            cui_dialog_footer(ui) {
                if (has_saved) {
                    if (cui_button(ui, "Clear Saved###an-aab-clear-saved",
                                   .variant = CUI_BUTTON_GHOST)) {
                        memset(dlg_proj->android_sign_store_path, 0, sizeof dlg_proj->android_sign_store_path);
                        memset(dlg_proj->android_sign_store_pass, 0, sizeof dlg_proj->android_sign_store_pass);
                        memset(dlg_proj->android_sign_key_alias, 0, sizeof dlg_proj->android_sign_key_alias);
                        memset(dlg_proj->android_sign_key_pass, 0, sizeof dlg_proj->android_sign_key_pass);
                        au->aab_store_path[0] = '\0';
                        memset(au->aab_store_pass, 0, sizeof au->aab_store_pass);
                        au->aab_key_alias[0] = '\0';
                        memset(au->aab_key_pass, 0, sizeof au->aab_key_pass);
                        au->aab_err[0] = '\0';
                        au->aab_alias_count = 0;
                        cui_popover_close(ui, "an-aab-alias-pop");
                        mcode_ui_mark_dirty(app);
                        if (app->chrome) {
                            app_chrome_notify(app->chrome, ui,
                                              "Cleared saved Android release signing for this project.",
                                              CUI_TONE_INFO);
                        }
                    }
                    cui_spacer(ui);
                }
                if (cui_button(ui, "Cancel###an-aab-cancel-dlg", .variant = CUI_BUTTON_SECONDARY)) {
                    cui_popover_close(ui, "an-aab-alias-pop");
                    au->aab_dialog_open = false;
                }
                if (cui_button(ui, "Build Signed AAB###an-aab-submit", .variant = CUI_BUTTON_PRIMARY,
                               .icon = CUI_ICON_PACKAGE, .disabled = au->snap.aab_building)) {
                    do_build = true;
                }
            }

            if (do_build && !au->snap.aab_building) {
                if (!au->aab_store_path[0]) {
                    snprintf(au->aab_err, sizeof au->aab_err,
                             "Select a keystore file or click Create New…");
                } else if (!au->aab_store_pass[0]) {
                    snprintf(au->aab_err, sizeof au->aab_err, "Enter the keystore password.");
                } else if (!au->aab_key_alias[0]) {
                    snprintf(au->aab_err, sizeof au->aab_err, "Enter the key alias.");
                } else if (!au->aab_key_pass[0]) {
                    snprintf(au->aab_err, sizeof au->aab_err, "Enter the key password.");
                } else {
                    mcode_android_signing signing;
                    memset(&signing, 0, sizeof signing);
                    snprintf(signing.store_path, sizeof signing.store_path, "%s", au->aab_store_path);
                    snprintf(signing.store_pass, sizeof signing.store_pass, "%s", au->aab_store_pass);
                    snprintf(signing.key_alias, sizeof signing.key_alias, "%s", au->aab_key_alias);
                    snprintf(signing.key_pass, sizeof signing.key_pass, "%s", au->aab_key_pass);
                    char abs_store[1024] = "";
                    char verify_err[256] = "";
                    if (!mcode_android_verify_signing(&signing, au->aab_workdir,
                                                      abs_store, sizeof abs_store,
                                                      NULL, verify_err, sizeof verify_err)) {
                        snprintf(au->aab_err, sizeof au->aab_err, "%s",
                                 verify_err[0] ? verify_err : "Could not verify keystore or key password.");
                    } else {
                        if (abs_store[0]) {
                            snprintf(signing.store_path, sizeof signing.store_path, "%s", abs_store);
                            snprintf(au->aab_store_path, sizeof au->aab_store_path, "%s", abs_store);
                        }
                        if (dlg_proj && !mcode_project_is_remote(dlg_proj)) {
                            snprintf(dlg_proj->android_sign_store_path,
                                     sizeof dlg_proj->android_sign_store_path,
                                     "%s", signing.store_path);
                            snprintf(dlg_proj->android_sign_store_pass,
                                     sizeof dlg_proj->android_sign_store_pass,
                                     "%s", signing.store_pass);
                            snprintf(dlg_proj->android_sign_key_alias,
                                     sizeof dlg_proj->android_sign_key_alias,
                                     "%s", signing.key_alias);
                            snprintf(dlg_proj->android_sign_key_pass,
                                     sizeof dlg_proj->android_sign_key_pass,
                                     "%s", signing.key_pass);
                            mcode_ui_mark_dirty(app);
                        }
                        cui_popover_close(ui, "an-aab-alias-pop");
                        au->aab_dialog_open = false;
                        au->aab_err[0] = '\0';
                        (void)start_signed_aab_build(app, ui, au, au->aab_project_id,
                                                     au->aab_workdir,
                                                     (mcode_android_project_kind)au->aab_project_kind,
                                                     &signing);
                    }
                    memset(&signing, 0, sizeof signing);
                }
            }
        }
    }
}

void mcode_ui_android_poll(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui) return;
    (void)mcode_ui_active_android_project_kind(app);
    if (!app->android_ui) return;
    mcode_android_ui *au = app->android_ui;

    if (au->retired_tex && cui_frame_count(ui) != au->retired_frame) {
        cui_image_destroy(ui, au->retired_tex);
        au->retired_tex = 0;
    }

    if (!app->emulator_open) {
        if (au->pending_run || au->snap.app_running) {
            mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_ANDROID);
        }
        au->pending_run = false;
        if (au->snap.app_running && au->mgr) {
            mcode_android_cancel_run(au->mgr);
        }
    }

    sync_android_sdk_setting(app, au);

    bool visible = app->store.show_diff_panel && app->emulator_open && app->emulator_active;
    if (!visible) {
        if (cui_popover_is_open(ui, "an-dev-pop")) cui_popover_close(ui, "an-dev-pop");
        if (cui_popover_is_open(ui, "an-more-pop")) cui_popover_close(ui, "an-more-pop");
    }
    if (au->mgr) {
        if (!au->wakeup_bound && cui_app_ui(NULL)) {
            mcode_android_set_wakeup(au->mgr, cui_app_native_window(NULL), cui_app_backend(NULL));
            au->wakeup_bound = true;
        }
        mcode_android_set_active(au->mgr,
                                 visible || (app->emulator_open &&
                                             (au->pending_run || au->snap.app_running)));
        mcode_android_get_snapshot(au->mgr, &au->snap);

        /* Drive pending debug run once emulator/device is discovered or finishes booting */
        if (au->pending_run) {
            if (au->snap.connected && au->snap.selected_serial[0]) {
                char run_dir[MCODE_PATH_MAX];
                snprintf(run_dir, sizeof run_dir, "%s", au->pending_run_workdir);
                mcode_android_project_kind run_kind = (mcode_android_project_kind)au->pending_run_kind;
                au->pending_run = false;
                dispatch_android_debug_run(app, ui, au, run_dir, run_kind);
                cui_request_redraw(ui);
            } else if ((mcode_now_mono() - au->pending_run_started_at) > 120.0) {
                au->pending_run = false;
                mcode_ui_mobile_run_set_error(app, MCODE_RUN_TARGET_ANDROID,
                                              "Android run failed",
                                              "Timed out waiting for Android emulator to start.",
                                              NULL);
                cui_request_redraw(ui);
            } else if (au->snap.discover_gen > au->pending_run_wait_gen && !au->snap.refreshing) {
                if (!au->snap.has_adb) {
                    au->pending_run = false;
                    mcode_ui_mobile_run_set_error(app, MCODE_RUN_TARGET_ANDROID,
                                                  "Android run failed",
                                                  "Android SDK not found. Configure SDK path in Settings.",
                                                  NULL);
                    cui_request_redraw(ui);
                } else if (!au->snap.launching) {
                    if (!au->pending_run_avd_launched && au->snap.avd_count > 0) {
                        au->pending_run_avd_launched = true;
                        mcode_android_launch_avd(au->mgr, au->snap.avds[0].name);
                        const char *label = au->snap.avds[0].display_name[0]
                            ? au->snap.avds[0].display_name
                            : au->snap.avds[0].name;
                        char msg[128];
                        snprintf(msg, sizeof msg, "Starting %.96s...", label);
                        mcode_ui_mobile_run_set_running(app, MCODE_RUN_TARGET_ANDROID, msg);
                        cui_request_redraw(ui);
                    } else if (au->pending_run_avd_launched) {
                        au->pending_run = false;
                        if (au->snap.error[0]) {
                            mcode_ui_mobile_run_set_error(app, MCODE_RUN_TARGET_ANDROID,
                                                          "Android run failed",
                                                          au->snap.error, NULL);
                            mcode_android_clear_error(au->mgr);
                            au->snap.error[0] = '\0';
                        } else {
                            mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_ANDROID);
                        }
                        cui_request_redraw(ui);
                    } else {
                        au->pending_run = false;
                        mcode_ui_mobile_run_set_error(
                            app, MCODE_RUN_TARGET_ANDROID, "Android run failed",
                            "No Android device or AVD found. Create an AVD or connect a device.",
                            NULL);
                        cui_request_redraw(ui);
                    }
                }
            }
            if (au->pending_run) {
                cui_request_wakeup(ui, 0.12f);
            }
        }

        /* Auto-install .apk/.xapk or copy image/video/audio files dropped onto the
         * visible emulator panel before chat's catch-all drop handler claims them. */
        int ndrop = cui_dropped_file_count(ui);
        if (visible && ndrop > 0 &&
            !mcode_ui_any_modal_open(app) && !app->file_ctx_open) {
            cui_rect panel_r = cui_get_rect(ui, cui_make_id(ui, "rs-android-panel"));
            if (pt_in_rect(panel_r, cui_mouse_pos(ui))) {
                cui_popover_close(ui, "an-dev-pop");
                cui_popover_close(ui, "an-more-pop");
                const char *pkg_path = NULL;
                const char *media_paths[64];
                int media_count = 0;
                for (int di = 0; di < ndrop; ++di) {
                    const char *dp = cui_dropped_file(ui, di);
                    if (!dp) continue;
                    if (!pkg_path && mcode_android_is_package_path(dp)) {
                        pkg_path = dp;
                    } else if (media_count < 64 &&
                               mcode_android_media_kind_for_path(dp) != MCODE_ANDROID_MEDIA_NONE) {
                        media_paths[media_count++] = dp;
                    }
                }
                cui_dropped_files_claim(ui);
                if (pkg_path) {
                    (void)mcode_ui_android_install_apk(app, ui, pkg_path);
                } else if (media_count > 0) {
                    (void)push_android_media_files(app, ui, media_paths, media_count);
                } else if (app->chrome) {
                    app_chrome_notify(app->chrome, ui,
                                      "Drop an .apk, .xapk, image, video, or audio file on the emulator.",
                                      CUI_TONE_WARNING);
                }
                cui_request_redraw(ui);
            }
        }

        /* Surface async APK install completion toast */
        if (au->snap.apk_status_seq != au->seen_apk_seq) {
            au->seen_apk_seq = au->snap.apk_status_seq;
            if (au->snap.apk_status[0] && app->chrome) {
                app_chrome_notify(app->chrome, ui, au->snap.apk_status,
                                  au->snap.apk_status_ok ? CUI_TONE_SUCCESS : CUI_TONE_DANGER);
            }
            cui_request_redraw(ui);
        }

        /* Surface async native Gradle debug run completion in the bottom status bar */
        if (au->snap.app_run_status_seq != au->seen_run_seq) {
            au->seen_run_seq = au->snap.app_run_status_seq;
            if (au->snap.app_run_status_ok) {
                mcode_ui_mobile_run_set_success(app, ui, MCODE_RUN_TARGET_ANDROID,
                                                NULL, au->snap.app_run_status, NULL);
            } else if (au->snap.app_run_cancelled) {
                mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_ANDROID);
            } else if (au->snap.app_run_status[0]) {
                char *full_log = mcode_android_copy_run_error_log(au->mgr);
                mcode_ui_mobile_run_set_error(app, MCODE_RUN_TARGET_ANDROID,
                                              android_run_error_label(au->snap.app_run_status),
                                              au->snap.app_run_status, full_log);
                free(full_log);
            }
            cui_request_redraw(ui);
        }

        /* Surface async signed release AAB build completion in bottom status bar & persist signing */
        {
            bool aab_ok = false, aab_sign_err = false, aab_cancelled = false;
            char aab_pid[MCODE_ID_MAX] = "";
            char aab_path[1024] = "";
            char aab_status[MCODE_ANDROID_ERR_MAX] = "";
            mcode_android_signing aab_sign;
            memset(&aab_sign, 0, sizeof aab_sign);
            if (mcode_android_take_aab_result(au->mgr, &au->seen_aab_seq,
                                              &aab_ok, &aab_sign_err, &aab_cancelled,
                                              aab_pid, sizeof aab_pid,
                                              aab_path, sizeof aab_path,
                                              aab_status, sizeof aab_status,
                                              &aab_sign)) {
                if (aab_ok) {
                    mcode_project *sp = aab_pid[0]
                        ? mcode_store_find_project(&app->store, aab_pid) : NULL;
                    if (sp && !mcode_project_is_remote(sp) && aab_sign.store_path[0]) {
                        snprintf(sp->android_sign_store_path, sizeof sp->android_sign_store_path,
                                 "%s", aab_sign.store_path);
                        snprintf(sp->android_sign_store_pass, sizeof sp->android_sign_store_pass,
                                 "%s", aab_sign.store_pass);
                        snprintf(sp->android_sign_key_alias, sizeof sp->android_sign_key_alias,
                                 "%s", aab_sign.key_alias);
                        snprintf(sp->android_sign_key_pass, sizeof sp->android_sign_key_pass,
                                 "%s", aab_sign.key_pass);
                        mcode_ui_mark_dirty(app);
                    }
                    if (aab_path[0]) {
                        snprintf(app->android_release_aab_path, sizeof app->android_release_aab_path,
                                 "%s", aab_path);
                    }
                    mcode_ui_mobile_run_set_success(
                        app, ui, MCODE_RUN_TARGET_ANDROID,
                        aab_status[0] ? aab_status : "Built release AAB",
                        aab_path[0] ? aab_path : aab_status,
                        aab_path[0] ? aab_path : NULL);
                } else if (aab_cancelled) {
                    mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_ANDROID);
                } else {
                    if (aab_sign_err && aab_pid[0]) {
                        mcode_project *cur_p = NULL;
                        char cur_wd[MCODE_PATH_MAX] = "";
                        if (mcode_ui_active_workspace(app, cur_wd, sizeof cur_wd, NULL, NULL, &cur_p, NULL) &&
                            cur_p && strcmp(cur_p->id, aab_pid) == 0) {
                            mcode_android_project_kind k =
                                (mcode_android_project_kind)mcode_ui_active_android_project_kind(app);
                            if (k != MCODE_ANDROID_PROJ_NONE) {
                                open_aab_signing_dialog(app, ui, au, cur_p, cur_wd, k,
                                                        aab_status[0] ? aab_status : "Keystore signing failed.");
                            }
                        }
                    }
                    char *full_log = mcode_android_copy_aab_error_log(au->mgr);
                    mcode_ui_mobile_run_set_error(
                        app, MCODE_RUN_TARGET_ANDROID, "AAB build failed",
                        aab_status[0] ? aab_status : "Release AAB build failed.",
                        full_log);
                    free(full_log);
                }
                memset(&aab_sign, 0, sizeof aab_sign);
                cui_request_redraw(ui);
            }
        }

        if (au->snap.app_running) {
            mcode_ui_mobile_run_set_running(
                app, MCODE_RUN_TARGET_ANDROID,
                au->snap.app_run_stage[0] ? au->snap.app_run_stage : "Running Android debug app...");
        } else if (au->snap.aab_building) {
            mcode_ui_mobile_run_set_running(
                app, MCODE_RUN_TARGET_ANDROID,
                au->snap.aab_build_stage[0] ? au->snap.aab_build_stage : "Building signed release AAB...");
        }

        /* Sync logcat ring buffer into UI cache only while following live so scrolled-up
         * or selected rows never shift or get evicted underneath the user */
        if (lc_should_sync_live(au)) {
            if (au->logcat_test_override) {
                if (au->logcat_test_ring && au->logcat_test_gen != au->logcat_cache_gen) {
                    if (!au->logcat_cache) {
                        au->logcat_cache = (mcode_android_log_entry *)calloc(
                            MCODE_ANDROID_LOGCAT_CAP, sizeof *au->logcat_cache);
                    }
                    if (au->logcat_cache) {
                        int n = au->logcat_test_count;
                        if (n > MCODE_ANDROID_LOGCAT_CAP) n = MCODE_ANDROID_LOGCAT_CAP;
                        if (n > 0) {
                            memcpy(au->logcat_cache, au->logcat_test_ring,
                                   (size_t)n * sizeof *au->logcat_cache);
                        }
                        au->logcat_cache_count = n;
                        au->logcat_cache_gen = au->logcat_test_gen;
                        au->logcat_vis_gen = (uint64_t)-1;
                        if (au->logcat_follow && !au->snap.logcat_paused && !au->logcat_has_sel) {
                            au->logcat_scroll_frames = 2;
                        }
                        cui_request_redraw(ui);
                    }
                }
            } else if (au->snap.logcat_gen != au->logcat_cache_gen) {
                if (!au->logcat_cache) {
                    au->logcat_cache = (mcode_android_log_entry *)calloc(
                        MCODE_ANDROID_LOGCAT_CAP, sizeof *au->logcat_cache);
                }
                if (au->logcat_cache) {
                    au->logcat_cache_count = mcode_android_copy_logcat(
                        au->mgr, au->logcat_cache, MCODE_ANDROID_LOGCAT_CAP, &au->logcat_cache_gen);
                    if (au->logcat_follow && !au->snap.logcat_paused && !au->logcat_has_sel) {
                        au->logcat_scroll_frames = 2;
                    }
                    cui_request_redraw(ui);
                }
            }
        }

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

        if (au->snap.app_running || au->snap.aab_building || au->snap.adb_tool_busy) {
            cui_request_wakeup(ui, 0.12f);
        }
        if (visible) {
            if (au->snap.launching || au->snap.refreshing ||
                au->snap.apk_installing || au->snap.media_copying ||
                au->snap.aab_building || au->snap.adb_tool_busy) {
                cui_request_wakeup(ui, 0.12f);
            } else if (au->snap.connected && (!au->snap.paused || au->logcat_open)) {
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
    if (!app) return;
    mcode_ui_mobile_run_clear(app, MCODE_RUN_TARGET_ANDROID);
    if (!app->android_ui) return;
    mcode_android_ui *au = app->android_ui;
    app->android_ui = NULL;
    if (au->mgr) {
        mcode_android_destroy(au->mgr);
        au->mgr = NULL;
    }
    free(au->logcat_cache);
    au->logcat_cache = NULL;
    free(au->logcat_test_ring);
    au->logcat_test_ring = NULL;
    free(au->logcat_vis_idx);
    au->logcat_vis_idx = NULL;
    free(au->last_rgba);
    au->last_rgba = NULL;
    memset(au->aab_store_pass, 0, sizeof au->aab_store_pass);
    memset(au->aab_key_pass, 0, sizeof au->aab_key_pass);
    memset(au->ks_pass, 0, sizeof au->ks_pass);
    memset(au->ks_confirm, 0, sizeof au->ks_confirm);
    free(au);
}

void mcode_ui_android_set_test_logcat(mcode_app *app, const void *entries_ptr, int count) {
    if (!app) return;
    mcode_android_ui *au = ensure_android_ui(app);
    if (!au) return;
    const mcode_android_log_entry *entries = (const mcode_android_log_entry *)entries_ptr;
    if (!entries || count <= 0) {
        au->logcat_test_override = false;
        au->logcat_open = false;
        au->logcat_test_count = 0;
        au->logcat_cache_count = 0;
        au->logcat_vis_count = 0;
        au->logcat_vis_gen = (uint64_t)-1;
        au->logcat_has_sel = false;
        au->logcat_selecting = false;
        lc_reset_follow(au, false);
        return;
    }
    if (!au->logcat_test_ring) {
        au->logcat_test_ring = (mcode_android_log_entry *)calloc(
            MCODE_ANDROID_LOGCAT_CAP, sizeof *au->logcat_test_ring);
    }
    if (!au->logcat_cache) {
        au->logcat_cache = (mcode_android_log_entry *)calloc(
            MCODE_ANDROID_LOGCAT_CAP, sizeof *au->logcat_cache);
    }
    if (!au->logcat_test_ring || !au->logcat_cache) return;
    if (count > MCODE_ANDROID_LOGCAT_CAP) count = MCODE_ANDROID_LOGCAT_CAP;
    bool was_override = au->logcat_test_override;
    memcpy(au->logcat_test_ring, entries, (size_t)count * sizeof *au->logcat_test_ring);
    for (int i = 0; i < count; ++i) {
        if (au->logcat_test_ring[i].seq == 0) au->logcat_test_ring[i].seq = (uint64_t)(i + 1);
    }
    au->logcat_test_count = count;
    au->logcat_test_gen++;
    au->logcat_test_override = true;
    au->logcat_open = true;
    if (!was_override) {
        memcpy(au->logcat_cache, au->logcat_test_ring, (size_t)count * sizeof *au->logcat_cache);
        au->logcat_cache_count = count;
        au->logcat_cache_gen = au->logcat_test_gen;
        au->logcat_vis_gen = (uint64_t)-1;
        au->logcat_has_sel = false;
        au->logcat_selecting = false;
        au->logcat_min_level = 0;
        au->logcat_filter[0] = '\0';
        lc_reset_follow(au, true);
    }
}

bool mcode_ui_android_logcat_ctx_info(const mcode_app *app, bool *out_has_sel,
                                      bool *out_has_crash, int *out_vis_count,
                                      int *out_total_count) {
    if (!app || !app->store.show_diff_panel || !app->emulator_open ||
        !app->emulator_active || !app->android_ui || !app->android_ui->logcat_open) {
        return false;
    }
    const mcode_android_ui *au = app->android_ui;
    if (out_has_sel) *out_has_sel = lc_resolve_selection(au, NULL, NULL, NULL, NULL);
    if (out_has_crash) *out_has_crash = lc_has_error_or_crash(au);
    if (out_vis_count) *out_vis_count = au->logcat_vis_count;
    if (out_total_count) *out_total_count = au->logcat_cache_count;
    return true;
}

void mcode_ui_android_logcat_ctx_action(mcode_app *app, cui_ctx *ui,
                                        mcode_logcat_ctx_action action) {
    if (!app || !ui || !app->android_ui) return;
    mcode_android_ui *au = app->android_ui;
    int sr = 0, sc = 0, er = 0, ec = 0;
    bool has_sel = lc_resolve_selection(au, &sr, &sc, &er, &ec);
    switch (action) {
    case MCODE_LOGCAT_CTX_COPY:
        if (has_sel) (void)lc_copy_selection(ui, au, sr, sc, er, ec);
        au->logcat_want_focus = true;
        cui_request_redraw(ui);
        break;
    case MCODE_LOGCAT_CTX_SEND_CHAT:
        (void)lc_send_selection_or_visible_to_chat(app, ui, au, has_sel, sr, sc, er, ec);
        break;
    case MCODE_LOGCAT_CTX_SEND_CRASH:
        (void)lc_send_last_crash_to_chat(app, ui, au);
        break;
    case MCODE_LOGCAT_CTX_SELECT_ALL:
        lc_select_all(au);
        au->logcat_want_focus = true;
        cui_request_redraw(ui);
        break;
    case MCODE_LOGCAT_CTX_CLEAR_SEL:
        au->logcat_has_sel = false;
        au->logcat_selecting = false;
        if (au->logcat_follow && !au->snap.logcat_paused) au->logcat_scroll_frames = 2;
        au->logcat_want_focus = true;
        cui_request_redraw(ui);
        break;
    case MCODE_LOGCAT_CTX_CLEAR_LOGCAT:
        lc_clear_logcat(au);
        cui_request_redraw(ui);
        break;
    }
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
    cui_rect panel_r = cui_get_rect(ui, cui_make_id(ui, "rs-android-panel"));
    bool file_drag_over = cui_file_drag_active(ui) && !hover_blocked &&
                          !cui_popover_is_open(ui, "an-dev-pop") &&
                          !cui_popover_is_open(ui, "an-more-pop") &&
                          pt_in_rect(panel_r, mp);
    au->file_drag_over = file_drag_over;
    bool has_live_viewport = snap->connected && au->tex && au->tex_w > 0 && au->tex_h > 0;

    cui_column(ui, .id = "rs-android-panel", .width = CUI_FILL, .height = CUI_FILL,
               .bg = bg, .gap = 0) {
        /* Top toolbar: Device/AVD picker + Stop/Start */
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
                if (cui_popover_is_open(ui, "an-more-pop")) {
                    cui_popover_close(ui, "an-more-pop");
                }
                cui_popover_toggle(ui, "an-dev-pop");
            }

            draw_device_picker_popover(app, ui, au);

            bool stopping_sel = sel_dev && snap->stopping &&
                                strcmp(snap->stopping_serial, sel_dev->serial) == 0;
            if (sel_dev && sel_dev->is_emulator &&
                (sel_dev->state == MCODE_ANDROID_DEV_ONLINE || stopping_sel)) {
                if (draw_ctrl_icon_btn(ui, "an-btn-stop",
                                       stopping_sel ? NULL : CUI_ICON_SQUARE,
                                       24.0f, stopping_sel ? 12.0f : 11.0f,
                                       false, stopping_sel, !stopping_sel, hover_blocked,
                                       stopping_sel ? "Stopping Emulator..." : "Stop Emulator")) {
                    mcode_android_stop_emulator(au->mgr, sel_dev->serial);
                    cui_request_redraw(ui);
                }
            } else if (!snap->launching && !sel_dev && snap->avd_count > 0) {
                if (draw_ctrl_icon_btn(ui, "an-btn-quick-start", CUI_ICON_PLAY, 24.0f, 11.5f,
                                       false, false, false, hover_blocked,
                                       "Start First AVD")) {
                    mcode_android_launch_avd(au->mgr, snap->avds[0].name);
                }
            }

            bool more_open = cui_popover_is_open(ui, "an-more-pop");
            if (draw_ctrl_icon_btn(ui, "an-btn-more", CUI_ICON_ELLIPSIS_VERTICAL, 24.0f, 12.0f,
                                   more_open, false, false, hover_blocked,
                                   more_open ? NULL : "Android & ADB Tools")) {
                if (cui_popover_is_open(ui, "an-dev-pop")) {
                    cui_popover_close(ui, "an-dev-pop");
                }
                if (!more_open) {
                    refresh_android_more_menu_context(app, au);
                }
                cui_popover_toggle(ui, "an-more-pop");
            }
            draw_android_more_popover(app, ui, au);
        }

        if (snap->error[0]) {
            cui_box(ui, .width = CUI_FILL, .pad_left = 8, .pad_right = 8, .pad_bottom = 6) {
                cui_row(ui, .width = CUI_FILL, .pad_x = 8, .pad_y = 6, .gap = 6,
                        .radius = 6.0f, .bg = CUI_COLOR_SURFACE,
                        .border = 1.0f, .border_color = CUI_COLOR_DANGER,
                        .align = CUI_ALIGN_START) {
                    cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 13.0f, CUI_COLOR_DANGER);
                    cui_text(ui, snap->error, .size = 11.5f, .color = CUI_COLOR_FOREGROUND,
                             .width = CUI_FILL, .selectable = true);
                    if (draw_ctrl_icon_btn(ui, "an-err-copy", CUI_ICON_COPY, 18.0f, 10.5f,
                                           false, false, false, hover_blocked, "Copy Error")) {
                        cui_clipboard_set(ui, snap->error);
                        if (app->chrome) {
                            app_chrome_notify(app->chrome, ui, "Copied error.", CUI_TONE_SUCCESS);
                        }
                    }
                    if (draw_ctrl_icon_btn(ui, "an-err-close", CUI_ICON_X, 18.0f, 10.5f,
                                           false, false, false, hover_blocked, "Dismiss")) {
                        mcode_android_clear_error(au->mgr);
                    }
                }
            }
        }

        if (!has_live_viewport && (file_drag_over || snap->apk_installing || snap->media_copying)) {
            cui_box(ui, .width = CUI_FILL, .pad_left = 8, .pad_right = 8, .pad_bottom = 6) {
                cui_row(ui, .id = "an-drop-banner", .width = CUI_FILL, .pad_x = 8, .pad_y = 6,
                        .gap = 6, .radius = 6.0f, .bg = CUI_COLOR_SURFACE,
                        .border = 1.0f, .border_color = CUI_COLOR_ACCENT,
                        .align = CUI_ALIGN_CENTER) {
                    if (file_drag_over) {
                        cui_icon(ui, CUI_ICON_PACKAGE, 13.0f, CUI_COLOR_ACCENT);
                        cui_text(ui, snap->connected
                                     ? "Drop APK, XAPK, or media (image/video/audio)"
                                     : "Connect a device or start an AVD to install or copy files",
                                 .size = 11.5f, .color = CUI_COLOR_FOREGROUND, .width = CUI_FILL);
                    } else {
                        cui_spinner(ui, 12.0f);
                        cui_text(ui, snap->media_copying ? "Copying media to Android..."
                                                         : "Installing package...",
                                 .size = 11.5f, .color = CUI_COLOR_FOREGROUND, .width = CUI_FILL);
                    }
                }
            }
        }

        cui_separator(ui);

        /* Main viewport body (optionally split vertically with live Logcat pane) */
        if (has_live_viewport) {
            if (au->logcat_open) {
                cui_split(ui, "an-logcat-split", &au->logcat_split_ratio,
                          .vertical = true, .min_first = 140, .min_second = 120,
                          .width = CUI_FILL, .height = CUI_FILL) {
                    draw_android_viewport_body(au, ui, hover_blocked);
                    cui_split_next(ui);
                    draw_logcat_pane(app, ui, au, hover_blocked);
                }
            } else {
                draw_android_viewport_body(au, ui, hover_blocked);
            }
        } else if (snap->launching || (sel_dev && sel_dev->state == MCODE_ANDROID_DEV_ONLINE)) {
            if (au->logcat_open && snap->connected) {
                cui_split(ui, "an-logcat-split", &au->logcat_split_ratio,
                          .vertical = true, .min_first = 120, .min_second = 120,
                          .width = CUI_FILL, .height = CUI_FILL) {
                    cui_column(ui, .id = "an-booting-state", .width = CUI_FILL, .height = CUI_FILL,
                               .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER,
                               .pad = 16, .gap = 8) {
                        cui_spinner(ui, 20.0f);
                        cui_text(ui, "Waiting for first frame...", .font = CUI_FONT_MEDIUM,
                                 .size = 12.5f, .color = CUI_COLOR_FOREGROUND,
                                 .align = CUI_TEXT_CENTER);
                    }
                    cui_split_next(ui);
                    draw_logcat_pane(app, ui, au, hover_blocked);
                }
            } else {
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
            }
        } else if (au->logcat_test_override && au->logcat_open) {
            draw_logcat_pane(app, ui, au, hover_blocked);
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
                            cui_text(ui, "Configure your Android SDK path in Settings or install Android Platform Tools (adb).",
                                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                                     .align = CUI_TEXT_CENTER);
                            cui_row(ui, .gap = 6, .wrap = true, .justify = CUI_JUSTIFY_CENTER) {
                                if (cui_button(ui, "Configure SDK###an-btn-sdk-settings",
                                               .variant = CUI_BUTTON_PRIMARY,
                                               .size = CUI_SIZE_SM, .icon = CUI_ICON_SETTINGS)) {
                                    open_android_sdk_settings(app, ui);
                                }
                                if (cui_button(ui, "Recheck", .variant = CUI_BUTTON_SECONDARY,
                                               .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW)) {
                                    mcode_android_refresh(au->mgr);
                                }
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
                            cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .gap = 6) {
                                cui_text(ui, "Virtual Devices", .font = CUI_FONT_MEDIUM,
                                         .size = 12.5f, .color = CUI_COLOR_FOREGROUND,
                                         .width = CUI_FILL, .nowrap = true);
                                if (cui_button(ui, "New###an-btn-new-avd",
                                               .variant = CUI_BUTTON_GHOST,
                                               .size = CUI_SIZE_SM, .icon = CUI_ICON_PLUS)) {
                                    open_create_avd_dialog(app, ui, au);
                                }
                            }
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
                            cui_text(ui, "Create a virtual device here or connect a phone with USB debugging enabled.",
                                     .size = 11.5f, .color = CUI_COLOR_TEXT_MUTED,
                                     .align = CUI_TEXT_CENTER);
                            cui_row(ui, .gap = 6, .wrap = true, .justify = CUI_JUSTIFY_CENTER) {
                                if (cui_button(ui, "Create AVD###an-btn-create-avd",
                                               .variant = CUI_BUTTON_PRIMARY,
                                               .size = CUI_SIZE_SM, .icon = CUI_ICON_PLUS)) {
                                    open_create_avd_dialog(app, ui, au);
                                }
                                if (cui_button(ui, "Refresh", .variant = CUI_BUTTON_SECONDARY,
                                               .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW)) {
                                    mcode_android_refresh(au->mgr);
                                }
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
                if (draw_ctrl_icon_btn(ui, "an-btn-logcat", CUI_ICON_TERMINAL, 28.0f, 12.5f,
                                       au->logcat_open, false, false, hover_blocked,
                                       au->logcat_open ? "Hide Logcat" : "Show Logcat")) {
                    au->logcat_open = !au->logcat_open;
                    mcode_android_set_logcat_enabled(au->mgr, au->logcat_open);
                    if (au->logcat_open) {
                        au->logcat_cache_gen = (uint64_t)-1;
                        au->logcat_vis_gen = (uint64_t)-1;
                        lc_reset_follow(au, true);
                    } else {
                        au->logcat_has_sel = false;
                        au->logcat_selecting = false;
                    }
                }
            }
        }
    }
}
