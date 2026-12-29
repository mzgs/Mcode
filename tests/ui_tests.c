#if !defined(_WIN32) && !defined(__APPLE__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#endif

#include <cui/cui.h>
#include <cui/cui_render.h>
#include "app_chrome.h"
#include "mcode_android.h"
#include "mcode_crypto.h"
#include "mcode_files.h"
#include "mcode_git.h"
#include "mcode_ios.h"
#include "mcode_proc.h"
#include "mcode_relay.h"
#include "mcode_remote.h"
#include "mcode_serve.h"
#include "mcode_store.h"
#include "mcode_ui.h"
#include "mcode_ui_internal.h"
#include "platform.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <process.h>
#define getpid _getpid
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_failures++; } \
} while (0)

#define CHECK_STR(got, want) do { \
    const char *_g = (got), *_w = (want); \
    if (!_g || !_w || strcmp(_g, _w) != 0) { \
        fprintf(stderr, "FAIL %s:%d: got '%s', want '%s'\n", \
                __FILE__, __LINE__, _g ? _g : "(null)", _w ? _w : "(null)"); \
        g_failures++; \
    } \
} while (0)

typedef struct {
    app_chrome chrome;
    mcode_app mcode;
    cui_sw_renderer *sw;
    cui_ctx *ui;
    uint8_t *pixels;
    int width, height;
    const char *screenshot_dir;
} ui_harness;

static void make_dir_p(const char *path) {
#ifdef _WIN32
    (void)_mkdir(path);
#else
    (void)mkdir(path, 0755);
#endif
}

static void make_temp_dir(char *out, size_t cap, const char *tag) {
    static int seq = 0;
    const char *base = getenv("TMPDIR");
#ifdef _WIN32
    if (!base || !base[0]) base = getenv("TEMP");
    if (!base || !base[0]) base = ".";
#else
    if (!base || !base[0]) base = "/tmp";
#endif
    size_t blen = strlen(base);
    while (blen > 1 && (base[blen - 1] == '/' || base[blen - 1] == '\\')) --blen;
    snprintf(out, cap, "%.*s/mcode-ui-%s-%d-%d", (int)blen, base, tag, (int)getpid(), ++seq);
    make_dir_p(out);
}

static void write_text_file(const char *path, const char *content) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    size_t n = strlen(content);
    if (n > 0) (void)fwrite(content, 1, n, f);
    fclose(f);
}

static char *read_text_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    return buf;
}

static void check_file_contains(const char *dir, const char *rel, const char *needle) {
    char full[MCODE_PATH_MAX];
    snprintf(full, sizeof full, "%s/%s", dir, rel);
    char *text = read_text_file(full);
    CHECK(text != NULL && strstr(text, needle) != NULL);
    free(text);
}

static bool run_git(const char *cwd, const char *const *argv) {
    int rc = -1;
    char *out = NULL;
    bool ok = mcode_proc_run_capture(argv, cwd, true, &rc, &out, NULL) && rc == 0;
    free(out);
    return ok;
}

static void write_test_png(const char *path, uint8_t r1, uint8_t g1, uint8_t b1,
                           uint8_t r2, uint8_t g2, uint8_t b2) {
    enum { W = 96, H = 96 };
    uint8_t rgba[W * H * 4];
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            bool inner = (x >= 18 && x < W - 18 && y >= 18 && y < H - 18);
            bool diag = ((x + y) / 12) % 2 == 0;
            uint8_t *p = rgba + (y * W + x) * 4;
            p[0] = inner ? r2 : (diag ? r1 : (uint8_t)(r1 / 2));
            p[1] = inner ? g2 : (diag ? g1 : (uint8_t)(g1 / 2));
            p[2] = inner ? b2 : (diag ? b1 : (uint8_t)(b1 / 2));
            p[3] = 255;
        }
    }
    (void)cui_write_png(path, rgba, W, H, W * 4);
}

#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static void scrub_stack_frame(int depth) {
    volatile unsigned char buf[2048];
    for (size_t i = 0; i < sizeof buf; ++i) buf[i] = 0;
    if (depth > 0) scrub_stack_frame(depth - 1);
}

static void step_frame(ui_harness *h) {
    cui_begin_frame(h->ui, 1.0f / 60.0f);
    app_chrome_begin_frame(&h->chrome, h->ui);
    mcode_app_frame(&h->mcode, h->ui);
    app_chrome_end_frame(&h->chrome, h->ui);
    cui_end_frame(h->ui);
}

static void step_frames(ui_harness *h, int count) {
    for (int i = 0; i < count; ++i) step_frame(h);
}

static void press_key(ui_harness *h, cui_key key, int mods) {
    cui_input_key(h->ui, key, true, mods);
    step_frame(h);
    cui_input_key(h->ui, key, false, 0);
    step_frame(h);
}

static void type_text(ui_harness *h, const char *utf8) {
    cui_input_text(h->ui, utf8);
    step_frame(h);
}

static void click_rect_center(ui_harness *h, cui_rect r) {
    cui_input_mouse_move(h->ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    step_frame(h);
    cui_input_mouse_button(h->ui, CUI_MOUSE_LEFT, true);
    step_frame(h);
    cui_input_mouse_button(h->ui, CUI_MOUSE_LEFT, false);
    step_frame(h);
}

static void click_rect_center_mods(ui_harness *h, cui_rect r, int mods) {
    cui_input_key(h->ui, CUI_KEY_NONE, false, mods);
    cui_input_mouse_move(h->ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    step_frame(h);
    cui_input_mouse_button(h->ui, CUI_MOUSE_LEFT, true);
    step_frame(h);
    cui_input_mouse_button(h->ui, CUI_MOUSE_LEFT, false);
    step_frame(h);
    cui_input_key(h->ui, CUI_KEY_NONE, false, 0);
    step_frame(h);
}

static cui_rect file_tree_row_rect(ui_harness *h, const char *rel_path) {
    cui_push_id(h->ui, rel_path);
    cui_rect r = cui_get_rect(h->ui, cui_make_id(h->ui, "fs-row"));
    cui_pop_id(h->ui);
    return r;
}

static void drag_tree_row(ui_harness *h, const char *from, cui_rect to) {
    cui_rect row = file_tree_row_rect(h, from);
    CHECK(row.w > 40 && row.h > 0 && to.w > 0 && to.h > 0);
    cui_input_mouse_move(h->ui, row.x + row.w / 2, row.y + row.h / 2);
    step_frame(h);
    cui_input_mouse_button(h->ui, CUI_MOUSE_LEFT, true);
    step_frame(h);
    cui_input_mouse_move(h->ui, to.x + to.w / 2, to.y + to.h / 2);
    step_frame(h);
    CHECK(h->mcode.file_drag.active);
    CHECK_STR(h->mcode.file_drag.source, from);
}

static void release_tree_drag(ui_harness *h) {
    cui_input_mouse_button(h->ui, CUI_MOUSE_LEFT, false);
    step_frames(h, 3);
    CHECK(!h->mcode.file_drag.row);
}

static bool file_exists_in(const char *root, const char *rel) {
    char p[MCODE_PATH_MAX + 512];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    FILE *f = fopen(p, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

static bool write_ui_test_xapk(const char *path) {
    static const char k_manifest[] =
        "{\"xapk_version\":2,\"package_name\":\"com.demo.bundle\","
        "\"split_apks\":[{\"file\":\"base.apk\",\"id\":\"base\"},"
        "{\"file\":\"config.arm64_v8a.apk\",\"id\":\"config.arm64_v8a\"}]}";
    static const struct { const char *name; const char *data; } k_entries[3] = {
        { "manifest.json", k_manifest },
        { "base.apk", "PK\x03\x04" "base" },
        { "config.arm64_v8a.apk", "PK\x03\x04" "arm64" },
    };
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    uint32_t offs[3] = { 0 }, crcs[3] = { 0 }, pos = 0;
    for (int i = 0; i < 3; ++i) {
        size_t nlen = strlen(k_entries[i].name);
        size_t dlen = strlen(k_entries[i].data);
        uint32_t crc = 0xFFFFFFFFu;
        for (size_t k = 0; k < dlen; ++k) {
            crc ^= (unsigned char)k_entries[i].data[k];
            for (int b = 0; b < 8; ++b) crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
        crc = ~crc;
        offs[i] = pos;
        crcs[i] = crc;
        unsigned char lh[30];
        memset(lh, 0, sizeof lh);
        lh[0] = 0x50; lh[1] = 0x4B; lh[2] = 0x03; lh[3] = 0x04;
        lh[4] = 20;
        lh[14] = (unsigned char)(crc & 0xFFu); lh[15] = (unsigned char)((crc >> 8) & 0xFFu);
        lh[16] = (unsigned char)((crc >> 16) & 0xFFu); lh[17] = (unsigned char)((crc >> 24) & 0xFFu);
        lh[18] = lh[22] = (unsigned char)(dlen & 0xFFu);
        lh[19] = lh[23] = (unsigned char)((dlen >> 8) & 0xFFu);
        lh[26] = (unsigned char)(nlen & 0xFFu);
        if (fwrite(lh, 1, sizeof lh, f) != sizeof lh ||
            fwrite(k_entries[i].name, 1, nlen, f) != nlen ||
            fwrite(k_entries[i].data, 1, dlen, f) != dlen) { fclose(f); return false; }
        pos += (uint32_t)(sizeof lh + nlen + dlen);
    }
    uint32_t cd_off = pos, cd_sz = 0;
    for (int i = 0; i < 3; ++i) {
        size_t nlen = strlen(k_entries[i].name);
        size_t dlen = strlen(k_entries[i].data);
        unsigned char cd[46];
        memset(cd, 0, sizeof cd);
        cd[0] = 0x50; cd[1] = 0x4B; cd[2] = 0x01; cd[3] = 0x02;
        cd[4] = 20; cd[6] = 20;
        cd[16] = (unsigned char)(crcs[i] & 0xFFu); cd[17] = (unsigned char)((crcs[i] >> 8) & 0xFFu);
        cd[18] = (unsigned char)((crcs[i] >> 16) & 0xFFu); cd[19] = (unsigned char)((crcs[i] >> 24) & 0xFFu);
        cd[20] = cd[24] = (unsigned char)(dlen & 0xFFu);
        cd[21] = cd[25] = (unsigned char)((dlen >> 8) & 0xFFu);
        cd[28] = (unsigned char)(nlen & 0xFFu);
        cd[42] = (unsigned char)(offs[i] & 0xFFu); cd[43] = (unsigned char)((offs[i] >> 8) & 0xFFu);
        cd[44] = (unsigned char)((offs[i] >> 16) & 0xFFu); cd[45] = (unsigned char)((offs[i] >> 24) & 0xFFu);
        if (fwrite(cd, 1, sizeof cd, f) != sizeof cd ||
            fwrite(k_entries[i].name, 1, nlen, f) != nlen) { fclose(f); return false; }
        cd_sz += (uint32_t)(sizeof cd + nlen);
    }
    unsigned char eocd[22];
    memset(eocd, 0, sizeof eocd);
    eocd[0] = 0x50; eocd[1] = 0x4B; eocd[2] = 0x05; eocd[3] = 0x06;
    eocd[8] = 3; eocd[10] = 3;
    eocd[12] = (unsigned char)(cd_sz & 0xFFu); eocd[13] = (unsigned char)((cd_sz >> 8) & 0xFFu);
    eocd[16] = (unsigned char)(cd_off & 0xFFu); eocd[17] = (unsigned char)((cd_off >> 8) & 0xFFu);
    bool ok = (fwrite(eocd, 1, sizeof eocd, f) == sizeof eocd);
    if (fclose(f) != 0) ok = false;
    return ok;
}

static void right_click_point(ui_harness *h, float x, float y) {
    cui_input_mouse_move(h->ui, x, y);
    step_frame(h);
    cui_input_mouse_button(h->ui, CUI_MOUSE_RIGHT, true);
    step_frame(h);
    cui_input_mouse_button(h->ui, CUI_MOUSE_RIGHT, false);
    step_frame(h);
}

static void middle_click_rect_center(ui_harness *h, cui_rect r) {
    cui_input_mouse_move(h->ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    step_frame(h);
    cui_input_mouse_button(h->ui, CUI_MOUSE_MIDDLE, true);
    step_frame(h);
    cui_input_mouse_button(h->ui, CUI_MOUSE_MIDDLE, false);
    step_frame(h);
}

static void drag_mouse(ui_harness *h, float x0, float y0, float x1, float y1, int steps) {
    cui_input_mouse_move(h->ui, x0, y0);
    step_frame(h);
    cui_input_mouse_button(h->ui, CUI_MOUSE_LEFT, true);
    step_frame(h);
    for (int i = 1; i <= steps; ++i) {
        float t = (float)i / (float)steps;
        cui_input_mouse_move(h->ui, x0 + (x1 - x0) * t, y0 + (y1 - y0) * t);
        step_frame(h);
    }
    cui_input_mouse_button(h->ui, CUI_MOUSE_LEFT, false);
    step_frame(h);
}

typedef struct {
    int calls;
    bool allow;
    char last_url[MCODE_PATH_MAX];
} test_open_url_capture;

static bool test_capture_open_url(const char *url, void *user) {
    test_open_url_capture *cap = (test_open_url_capture *)user;
    if (!cap) return false;
    cap->calls++;
    snprintf(cap->last_url, sizeof cap->last_url, "%s", url ? url : "");
    return cap->allow;
}

typedef struct {
    int calls;
    bool last_save;
    char last_dir[MCODE_PATH_MAX];
    char last_default_name[128];
    char last_filter[128];
    char return_path[MCODE_PATH_MAX];
} test_file_dialog_capture;

static bool test_capture_file_dialog(bool save, const char *title, const char *default_dir,
                                     const char *default_name, const char *filter_name,
                                     const char *filter, char *out, size_t cap_sz, void *user) {
    (void)title;
    (void)filter_name;
    test_file_dialog_capture *cap = (test_file_dialog_capture *)user;
    if (!cap) return false;
    cap->calls++;
    cap->last_save = save;
    snprintf(cap->last_dir, sizeof cap->last_dir, "%s", default_dir ? default_dir : "");
    snprintf(cap->last_default_name, sizeof cap->last_default_name, "%s",
             default_name ? default_name : "");
    snprintf(cap->last_filter, sizeof cap->last_filter, "%s", filter ? filter : "");
    if (cap->return_path[0] && out && cap_sz > 0) {
        snprintf(out, cap_sz, "%s", cap->return_path);
        return true;
    }
    return false;
}

typedef struct {
    int calls;
    char last_path[MCODE_PATH_MAX];
} test_reveal_file_capture;

static bool test_capture_reveal_file(const char *path, void *user) {
    test_reveal_file_capture *cap = (test_reveal_file_capture *)user;
    if (!cap) return false;
    cap->calls++;
    snprintf(cap->last_path, sizeof cap->last_path, "%s", path ? path : "");
    return true;
}

static void focus_composer_and_type(ui_harness *h, mcode_thread *t, const char *txt) {
    mcode_str_clear(&t->composer_draft);
    mcode_ui_focus_composer(&h->mcode, h->ui);
    step_frames(h, 2);
    if (txt && txt[0]) {
        type_text(h, txt);
        step_frames(h, 2);
    }
}

static cui_id get_indexed_id(cui_ctx *ui, int idx, const char *name, cui_rect *out_rect) {
    cui_push_id_int(ui, idx);
    cui_id id = cui_make_id(ui, name);
    if (out_rect) *out_rect = cui_get_rect(ui, id);
    cui_pop_id(ui);
    return id;
}

static cui_rect get_popover_rect(cui_ctx *ui, const char *pop_id, const char *name) {
    cui_id pid = cui_make_id(ui, pop_id);
    cui_push_id_int(ui, (int)pid);
    cui_rect r = cui_get_rect(ui, cui_make_id(ui, name));
    cui_pop_id(ui);
    return r;
}

static cui_rect get_dialog_rect(cui_ctx *ui, const char *title, const char *name) {
    cui_push_id_int(ui, (int)(cui_make_id(ui, title) ^ 0xD1A106u));
    cui_rect r = cui_get_rect(ui, cui_make_id(ui, name));
    cui_pop_id(ui);
    return r;
}

static cui_rect get_popover_indexed_rect(cui_ctx *ui, const char *pop_id, int idx, const char *name) {
    cui_id pid = cui_make_id(ui, pop_id);
    cui_push_id_int(ui, (int)pid);
    cui_push_id_int(ui, idx);
    cui_rect r = cui_get_rect(ui, cui_make_id(ui, name));
    cui_pop_id(ui);
    cui_pop_id(ui);
    return r;
}

static void check_shortcut_modal_cycle(ui_harness *h, cui_key key, int mods, bool *open_flag) {
    mcode_ui_focus_composer(&h->mcode, h->ui);
    step_frames(h, 2);
    CHECK(cui_wants_keyboard(h->ui));
    press_key(h, key, mods);
    CHECK(*open_flag);
    press_key(h, CUI_KEY_ESCAPE, 0);
    CHECK(!*open_flag);
}

/* Swap the active tab's live PTY for a no_pty session before cui_vterm_feed();
 * Windows ConPTY emits async ESC[2J on startup/resize that wipes client-fed text. */
static cui_vterm_session *replace_active_term_headless(ui_harness *h) {
    int idx = h->mcode.active_term;
    if (idx < 0 || idx >= h->mcode.term_count) return NULL;
    cui_vterm_desc vd;
    memset(&vd, 0, sizeof vd);
    vd.no_pty = true;
    vd.scrollback_lines = 200;
    cui_vterm_session *vt = cui_vterm_create(&vd);
    if (!vt) return NULL;
    if (h->mcode.terms[idx].session) cui_vterm_destroy(h->mcode.terms[idx].session);
    h->mcode.terms[idx].session = vt;
    step_frame(h);
    return vt;
}

#ifdef _WIN32
/* Wait briefly for PowerShell/cmd prompt on ConPTY so early keystrokes aren't dropped. */
static void wait_win_term_prompt(ui_harness *h) {
    for (int i = 0; i < 150; ++i) {
        step_frames(h, 1);
        cui_vterm_session *ts = mcode_ui_active_terminal(&h->mcode);
        char *scr = ts ? cui_vterm_copy_screen(ts) : NULL;
        bool ready = (scr && strchr(scr, '>') != NULL);
        free(scr);
        if (ready) break;
        Sleep(20);
    }
}
#endif

static void ui_sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

static const char *s_fake_clip_text = "";
static char s_fake_clip_set_buf[MCODE_PATH_MAX] = "";
static const char *fake_get_clipboard(void *user) { (void)user; return s_fake_clip_text; }
static void fake_set_clipboard(void *user, const char *utf8) {
    (void)user;
    snprintf(s_fake_clip_set_buf, sizeof s_fake_clip_set_buf, "%s", utf8 ? utf8 : "");
}

static void save_screenshot(ui_harness *h, const char *name) {
    if (!h->screenshot_dir || !h->screenshot_dir[0]) return;
    step_frames(h, 12);
    const cui_draw_data *dd = cui_get_draw_data(h->ui);
    if (!dd) return;
    cui_sw_render(h->sw, dd, h->pixels, h->width, h->height, h->width * 4, CUI_SW_RGBA);
    char path[MCODE_PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", h->screenshot_dir, name);
    CHECK(cui_write_png(path, h->pixels, h->width, h->height, h->width * 4));
}

static float srgb_rel_lum(uint8_t r, uint8_t g, uint8_t b) {
    float c[3] = { r / 255.0f, g / 255.0f, b / 255.0f };
    for (int i = 0; i < 3; ++i) {
        c[i] = (c[i] <= 0.04045f) ? (c[i] / 12.92f) : powf((c[i] + 0.055f) / 1.055f, 2.4f);
    }
    return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
}

static float rect_max_contrast(ui_harness *h, cui_rect r) {
    const cui_draw_data *dd = cui_get_draw_data(h->ui);
    if (!dd || r.w < 12.0f || r.h < 10.0f) return 0.0f;
    cui_sw_render(h->sw, dd, h->pixels, h->width, h->height, h->width * 4, CUI_SW_RGBA);
    int x0 = (int)floorf(r.x) + 4, y0 = (int)floorf(r.y) + 3;
    int x1 = (int)ceilf(r.x + r.w) - 4, y1 = (int)ceilf(r.y + r.h) - 3;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > h->width) x1 = h->width;
    if (y1 > h->height) y1 = h->height;
    if (x0 >= x1 || y0 >= y1) return 0.0f;
    const uint8_t *bg = h->pixels + ((size_t)y0 * (size_t)h->width + (size_t)x0) * 4u;
    float lbg = srgb_rel_lum(bg[0], bg[1], bg[2]);
    float best = 1.0f;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const uint8_t *px = h->pixels + ((size_t)y * (size_t)h->width + (size_t)x) * 4u;
            float lp = srgb_rel_lum(px[0], px[1], px[2]);
            float hi = lp > lbg ? lp : lbg;
            float lo = lp > lbg ? lbg : lp;
            float cr = (hi + 0.05f) / (lo + 0.05f);
            if (cr > best) best = cr;
        }
    }
    return best;
}

static bool rect_has_red_pixels(ui_harness *h, cui_rect r) {
    const cui_draw_data *dd = cui_get_draw_data(h->ui);
    if (!dd || r.w < 8.0f || r.h < 8.0f) return false;
    cui_sw_render(h->sw, dd, h->pixels, h->width, h->height, h->width * 4, CUI_SW_RGBA);
    int x0 = (int)floorf(r.x) + 2, y0 = (int)floorf(r.y) + 2;
    int x1 = (int)ceilf(r.x + r.w) - 2, y1 = (int)ceilf(r.y + r.h) - 2;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > h->width) x1 = h->width;
    if (y1 > h->height) y1 = h->height;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const uint8_t *px = h->pixels + ((size_t)y * (size_t)h->width + (size_t)x) * 4u;
            if ((int)px[0] > (int)px[1] + 35 && (int)px[0] > (int)px[2] + 35) return true;
        }
    }
    return false;
}

static void setup_test_repo(const char *repo_dir) {
    char p[MCODE_PATH_MAX];
    static const char *const k_dirs[] = { "src", "src/platform", "docs", "assets" };
    for (size_t i = 0; i < sizeof k_dirs / sizeof k_dirs[0]; ++i) {
        snprintf(p, sizeof p, "%s/%s", repo_dir, k_dirs[i]);
        make_dir_p(p);
    }

    const char *init_argv[] = { "git", "init", NULL };
    const char *u1[] = { "git", "config", "user.name", "Mcode Test", NULL };
    const char *u2[] = { "git", "config", "user.email", "test@mcode.local", NULL };
    CHECK(run_git(repo_dir, init_argv) && run_git(repo_dir, u1) && run_git(repo_dir, u2));

    /* Create 80 files so Quick Open must rank past index 64 */
    for (int i = 0; i < 80; ++i) {
        snprintf(p, sizeof p, "%s/src/file_%02d.c", repo_dir, i);
        char body[128];
        snprintf(body, sizeof body, "/* File %02d */\nint fn_%02d(void) { return %d; }\n", i, i, i);
        write_text_file(p, body);
    }

    static const char *k_target_v1 =
        "#include <stdio.h>\n\nstatic int helper_a(int x) {\n    return x + 1;\n}\n\n"
        "static int helper_b(int x) {\n    return x * 2;\n}\n\n"
        "int target_entry(void) { /* UNIQUE_SEARCH_TOKEN_42 */\n    return helper_a(helper_b(20));\n}\n";
    static const char *k_target_v2 =
        "#include <stdio.h>\n\nstatic int helper_a(int x) {\n    return x + 2;\n}\n\n"
        "static int helper_b(int x) {\n    return x * 2;\n}\n\n"
        "int target_entry(void) { /* UNIQUE_SEARCH_TOKEN_42 */\n    return helper_a(helper_b(20));\n}\n";

    snprintf(p, sizeof p, "%s/src/z_target_needle.c", repo_dir);           write_text_file(p, k_target_v1);
    snprintf(p, sizeof p, "%s/main.c", repo_dir);                          write_text_file(p, "int main(void) { return 0; }\n");
    snprintf(p, sizeof p, "%s/src/platform/platform_win32.c", repo_dir);   write_text_file(p, "/* win32 platform */\n");
    snprintf(p, sizeof p, "%s/docs/guide.md", repo_dir);                   write_text_file(p, "# Mcode Guide\n\nThis is a test workspace for UI verification.\n");
    snprintf(p, sizeof p, "%s/assets/logo.png", repo_dir);                 write_test_png(p, 40, 100, 220, 240, 245, 255);

    const char *add_all[] = { "git", "add", ".", NULL };
    const char *commit1[] = { "git", "commit", "-m", "Initial workspace commit", NULL };
    const char *br_feat[] = { "git", "branch", "feat/ui-polish", NULL };
    CHECK(run_git(repo_dir, add_all) && run_git(repo_dir, commit1) && run_git(repo_dir, br_feat));

    /* Create a real stash entry */
    snprintf(p, sizeof p, "%s/docs/guide.md", repo_dir);
    write_text_file(p, "# Mcode Guide\n\nTemporary stashed note.\n");
    const char *stash_push[] = { "git", "stash", "push", "-m", "WIP docs tweak", NULL };
    CHECK(run_git(repo_dir, stash_push));

    /* Create live working tree diffs (text + PNG image) */
    snprintf(p, sizeof p, "%s/src/z_target_needle.c", repo_dir); write_text_file(p, k_target_v2);
    snprintf(p, sizeof p, "%s/assets/logo.png", repo_dir);       write_test_png(p, 20, 175, 110, 255, 210, 60);
}

static void register_all_actions(app_chrome *chrome, mcode_app *mcode) {
    static app_action_desc actions[] = {
        { .id = "new_thread", .title = "New Thread", .icon = CUI_ICON_PLUS, .group = "Threads",
          .menu = APP_MENU_FILE, .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_N }, .on_trigger = mcode_app_action_new_thread },
        { .id = "add_project", .title = "Add or Create Project...", .icon = CUI_ICON_FOLDER_OPEN, .group = "Projects",
          .menu = APP_MENU_FILE, .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_O }, .on_trigger = mcode_app_action_add_project },
        { .id = "create_project", .title = "Create New Project...", .icon = CUI_ICON_PLUS, .group = "Projects",
          .menu = APP_MENU_FILE, .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_N }, .on_trigger = mcode_app_action_create_project },
        { .id = "open_folder", .title = "Open Folder", .icon = CUI_ICON_FOLDER_OPEN, .group = "Projects",
          .menu = APP_MENU_FILE, .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_F }, .on_trigger = mcode_app_action_open_folder },
        { .id = "open_in_editor", .title = "Open in External Editor", .icon = CUI_ICON_CODE, .group = "Projects",
          .menu = APP_MENU_FILE, .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_E }, .on_trigger = mcode_app_action_open_in_editor },
        { .id = "project_actions", .title = "Project Quick Actions...", .icon = CUI_ICON_SLIDERS_HORIZONTAL, .group = "Projects",
          .menu = APP_MENU_FILE, .on_trigger = mcode_app_action_project_actions },
        { .id = "commit", .title = "Commit Changes...", .icon = CUI_ICON_CHECK, .group = "Git",
          .menu = APP_MENU_EDIT, .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_C }, .on_trigger = mcode_app_action_commit },
        { .id = "create_pr", .title = "Push & Create Pull Request...", .icon = CUI_ICON_ARROW_UP_RIGHT, .group = "Git",
          .menu = APP_MENU_EDIT, .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_P }, .on_trigger = mcode_app_action_create_pr },
        { .id = "refresh_diff", .title = "Refresh Diff", .icon = CUI_ICON_REFRESH_CW, .group = "Git",
          .menu = APP_MENU_VIEW, .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_R }, .on_trigger = mcode_app_action_refresh_diff },
        { .id = "toggle_sidebar", .title = "Toggle Sidebar", .icon = CUI_ICON_PANEL_LEFT, .group = "View",
          .menu = APP_MENU_VIEW, .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_B }, .checked = true, .on_trigger = mcode_app_action_toggle_sidebar },
        { .id = "toggle_diff", .title = "Toggle Changes & Files", .icon = CUI_ICON_LAYERS, .group = "View",
          .menu = APP_MENU_VIEW, .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_D }, .checked = true, .on_trigger = mcode_app_action_toggle_diff },
        { .id = "toggle_android", .title = "Android Emulator Preview", .icon = CUI_ICON_PHONE, .group = "View",
          .menu = APP_MENU_VIEW, .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_M }, .on_trigger = mcode_app_action_toggle_android },
        { .id = "toggle_terminal", .title = "Toggle Integrated Terminal", .icon = CUI_ICON_SQUARE_TERMINAL, .group = "View",
          .menu = APP_MENU_VIEW, .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_J }, .on_trigger = mcode_app_action_toggle_terminal },
        { .id = "quick_open", .title = "Quick Open File...", .icon = CUI_ICON_FILE_TEXT, .group = "Navigation",
          .menu = APP_MENU_FILE, .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_P }, .on_trigger = mcode_app_action_quick_open },
        { .id = "project_search", .title = "Search in Project...", .icon = CUI_ICON_SEARCH, .group = "Navigation",
          .menu = APP_MENU_EDIT, .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_G }, .on_trigger = mcode_app_action_project_search },
        { .id = "find_in_chat", .title = "Find in Chat...", .icon = CUI_ICON_SEARCH, .group = "Navigation",
          .menu = APP_MENU_EDIT, .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_F }, .on_trigger = mcode_app_action_find_in_chat },
        { .id = "git_tools", .title = "Git Branches, Stash & History...", .icon = CUI_ICON_GIT_BRANCH, .group = "Git",
          .menu = APP_MENU_EDIT, .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_B }, .on_trigger = mcode_app_action_git_tools },
        { .id = "fork_thread", .title = "Fork Current Thread", .icon = CUI_ICON_COPY, .group = "Threads",
          .menu = APP_MENU_FILE, .on_trigger = mcode_app_action_fork_thread },
        { .id = "export_markdown", .title = "Export Thread as Markdown...", .icon = CUI_ICON_DOWNLOAD, .group = "Threads",
          .menu = APP_MENU_FILE, .on_trigger = mcode_app_action_export_markdown },
        { .id = "next_attention", .title = "Jump to Next Waiting Agent", .icon = CUI_ICON_SHIELD, .group = "Threads",
          .menu = APP_MENU_VIEW, .default_combo = { CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_J }, .disabled = true, .on_trigger = mcode_app_action_next_attention },
        { .id = "close_tab", .title = "Close Tab", .icon = CUI_ICON_X, .group = "Navigation",
          .menu = APP_MENU_FILE, .default_combo = { CUI_MOD_PRIMARY, CUI_KEY_W }, .disabled = true, .on_trigger = mcode_app_action_close_tab },
    };
    app_chrome_register_actions(chrome, actions, sizeof actions / sizeof actions[0], mcode);
    app_chrome_set_palette_provider(chrome, mcode_app_palette_provider, mcode);
}

static void populate_thread_turns(mcode_thread *t, const char *repo_dir) {
    t->is_draft = false;
    snprintf(t->title, sizeof t->title, "Polish Mcode UI & Verification");
    snprintf(t->session_id, sizeof t->session_id, "sess_ui_test_123");
    for (int i = 0; i < 6; ++i) {
        mcode_turn *turn = mcode_thread_add_turn(t, "prompt");
        if (!turn) continue;
        char pbuf[192], abuf[512];
        snprintf(pbuf, sizeof pbuf, "Turn %d request: inspect module %d and check FINDME_TURN_%d", i, i, i);
        mcode_str_set(&turn->prompt, pbuf);
        turn->running = false;
        turn->duration_sec = 2.4f + (float)i * 0.3f;
        mcode_block *b = mcode_turn_add_block(turn, MCODE_BLOCK_TEXT);
        if (b) {
            snprintf(abuf, sizeof abuf,
                     "Completed review for turn %d.\n\n- Verified `src/z_target_needle.c` behavior\n"
                     "- Confirmed marker `FINDME_TURN_%d` renders cleanly\n"
                     "- Checked layout spacing and interactive bindings\n", i, i);
            mcode_str_set(&b->text, abuf);
        }
        if (i == 5) {
            char tree[64] = "";
            if (mcode_git_capture_tree(repo_dir, tree, sizeof tree)) {
                snprintf(turn->checkpoint_tree, sizeof turn->checkpoint_tree, "%s", tree);
            }
        }
    }
}

static int mock_test_provider(bool agy) {
    FILE *log = fopen("test-provider.jsonl", "wb");
    if (!log) return 1;
    setvbuf(log, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
    char line[16384];
    while (fgets(line, sizeof line, stdin)) {
        fputs(line, log);
        if (strstr(line, "\"method\":\"initialize\"")) {
            puts("{\"id\":1,\"result\":{\"protocolVersion\":1,\"userAgent\":\"mock\"}}");
        } else if (strstr(line, "\"method\":\"thread/start\"")) {
            puts("{\"id\":2,\"result\":{\"thread\":{\"id\":\"test-codex\"}}}");
        } else if (strstr(line, "\"method\":\"session/new\"")) {
            puts("{\"id\":2,\"result\":{\"sessionId\":\"test-agy\"}}");
        } else if (strstr(line, "\"method\":\"session/set_model\"")) {
            puts("{\"id\":4,\"result\":{}}");
        } else if (strstr(line, agy ? "\"method\":\"session/prompt\"" : "\"method\":\"turn/start\"")) {
            char *seed = read_text_file("seed.txt");
            bool same_start = seed && (strcmp(seed, "Committed baseline\n") == 0 ||
                                       strcmp(seed, "Committed baseline\r\n") == 0);
            free(seed);
            if (!same_start) {
                fclose(log);
                return 1;
            }
            write_text_file("seed.txt", agy ? "Edited by Antigravity\n" :
                            strstr(line, "\"effort\":\"high\"") ? "Edited by Codex High\n" : "Edited by Codex Low\n");
            if (agy) {
                puts("{\"method\":\"session/update\",\"params\":{\"sessionId\":\"test-agy\",\"update\":"
                     "{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\","
                     "\"text\":\"Updated seed.txt in the Antigravity test worktree.\"}}}}");
                puts("{\"id\":5,\"result\":{\"stopReason\":\"end_turn\"}}");
            } else {
                puts("{\"id\":3,\"result\":{\"turn\":{\"id\":\"test-turn\"}}}");
                puts("{\"method\":\"item/agentMessage/delta\",\"params\":"
                     "{\"delta\":\"Updated seed.txt and checked the diff against the baseline.\"}}");
                puts("{\"method\":\"turn/completed\",\"params\":{\"turn\":{\"id\":\"test-turn\",\"status\":\"completed\"}}}");
            }
            break;
        }
    }
    fclose(log);
    return 0;
}

static cui_rect provider_test_rect(ui_harness *h, int row, const char *label) {
    cui_push_id_int(h->ui, (int)(cui_make_id(h->ui, "Multi-Provider Test") ^ 0xD1A106u));
    if (row >= 0) cui_push_id_int(h->ui, h->mcode.provider_test_runs[row].id);
    cui_rect rect = cui_get_rect(h->ui, cui_make_id(h->ui, label));
    if (row >= 0) cui_pop_id(h->ui);
    cui_pop_id(h->ui);
    CHECK(rect.w > 0 && rect.h > 0);
    return rect;
}

static void provider_test_pick(ui_harness *h, int row, const char *control,
                               const char *query, int index, const char *label) {
    click_rect_center(h, provider_test_rect(h, row, control));
    step_frames(h, 3);
    if (query) type_text(h, query);
    cui_push_id_int(h->ui, (int)(cui_make_id(h->ui, "Multi-Provider Test") ^ 0xD1A106u));
    cui_push_id_int(h->ui, h->mcode.provider_test_runs[row].id);
    cui_push_id_int(h->ui, (int)(cui_make_id(h->ui, control) ^ 0x5E1Eu));
    cui_push_id_int(h->ui, index);
    cui_rect choice = cui_get_rect(h->ui, cui_make_id(h->ui, label));
    for (int i = 0; i < 4; ++i) cui_pop_id(h->ui);
    CHECK(choice.w > 0 && choice.h > 0);
    click_rect_center(h, choice);
    step_frames(h, 2);
}

static void wait_for_provider_test_setup(ui_harness *h) {
    click_rect_center(h, provider_test_rect(h, -1, "###run-provider-test"));
    for (int i = 0; i < 300 && h->mcode.provider_test_setup; ++i) {
        step_frame(h);
#ifdef _WIN32
        Sleep(10);
#else
        usleep(10000);
#endif
    }
    CHECK(!h->mcode.provider_test_setup);
}

static void wait_for_provider_test_runs(ui_harness *h, int first, int count) {
    for (int i = 0; i < 300; ++i) {
        step_frame(h);
        if (h->mcode.store.thread_count != first + count) break;
        bool running = false;
        for (int j = 0; j < count; ++j) running |= h->mcode.store.threads[first + j].active_run != NULL;
        if (!running) break;
#ifdef _WIN32
        Sleep(10);
#else
        usleep(10000);
#endif
    }
}

static cui_id tab_item_id(cui_ctx *ui, const char *strip, int tab) {
    uint32_t hash = 2166136261u ^ cui_make_id(ui, strip);
    /* CUI tabs hash each item's integer index with the strip ID as the seed. */
    const unsigned char *bytes = (const unsigned char *)&tab;
    for (size_t i = 0; i < sizeof tab; ++i) hash = (hash ^ bytes[i]) * 16777619u;
    hash ^= hash >> 16;
    hash *= 0x7feb352du;
    hash ^= hash >> 15;
    hash *= 0x846ca68bu;
    hash ^= hash >> 16;
    return hash ? hash : 1u;
}

static cui_rect thread_row_rect(cui_ctx *ui, const char *project_id, const char *thread_id) {
    cui_push_id(ui, project_id);
    cui_push_id(ui, thread_id);
    cui_rect rect = cui_get_rect(ui, cui_make_id(ui, "trow"));
    cui_pop_id(ui);
    cui_pop_id(ui);
    return rect;
}

static void wait_for_skill_row(ui_harness *h, cui_id row, cui_id first_in_list) {
    for (int w = 0; w < 100; ++w) {
        cui_rect r = cui_get_rect(h->ui, row);
        if (r.h && (!first_in_list || fabsf(r.y - cui_get_rect(h->ui, first_in_list).y) < 1)) return;
#ifdef _WIN32
        Sleep(5);
#else
        usleep(5000);
#endif
        step_frame(h);
    }
    CHECK(false && "Skill row did not appear in its expected position");
}

static void test_settings_skills(ui_harness *h) {
    h->chrome.settings_section = SETTINGS_SECTION_GENERAL;
    h->chrome.settings.appearance.theme_mode = APP_THEME_DARK;
    h->chrome.settings_open = true;
    step_frames(h, 3);
    if (h->screenshot_dir) step_frames(h, 270); /* Let earlier Git toasts expire. */
    cui_push_id_int(h->ui, (int)(cui_make_id(h->ui, "Settings") ^ 0xD1A106u));
    cui_id nav = cui_make_id(h->ui, "Skills") ^ 0x4A570005u;
    cui_id filter = cui_make_id(h->ui, "skill-filter");
    cui_id list = cui_make_id(h->ui, "skill-list");
    cui_id animate = cui_make_id(h->ui, "/animate");
    cui_id rust = cui_make_id(h->ui, "/rust-review");
    cui_id plan = cui_make_id(h->ui, "/plan");
    cui_id added = cui_make_id(h->ui, "/new-skill");
    cui_id claude = tab_item_id(h->ui, "skill-source", MCODE_SKILLS_CLAUDE);
    cui_id codex = tab_item_id(h->ui, "skill-source", MCODE_SKILLS_CODEX);
    cui_id shared = tab_item_id(h->ui, "skill-source", MCODE_SKILLS_SHARED);
    cui_id summarize = cui_make_id(h->ui, "/summarize");
    cui_id translate = cui_make_id(h->ui, "/translate");
    cui_id proofread = cui_make_id(h->ui, "/proofread");
    cui_pop_id(h->ui);
    click_rect_center(h, cui_get_rect(h->ui, nav));
    step_frames(h, 3);
    CHECK(h->chrome.settings_section == SETTINGS_SECTION_SKILLS);
    cui_rect first = cui_get_rect(h->ui, animate);
    CHECK(first.w > 100 && first.h > 30);
    CHECK(cui_get_rect(h->ui, rust).y >= first.y + first.h);
    CHECK(cui_get_rect(h->ui, plan).h == 0);
    save_screenshot(h, "settings_skills_dark.png");
    h->chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
    save_screenshot(h, "settings_skills_light.png");

    char home[MCODE_PATH_MAX];
    make_temp_dir(home, sizeof home, "skills");
    const char *paths[] = { ".claude/skills/summarize/SKILL.md", ".gemini/skills/translate/SKILL.md",
                            ".agents/skills/proofread/SKILL.md" };
    const char *docs[] = { "---\ndescription: Summarize recent changes.\n---\n",
                           "---\ndescription: Translate project documentation.\n---\n",
                           "---\ndescription: Proofread release notes.\n---\n" };
    for (int i = 0; i < 3; ++i)
        CHECK(mcode_file_write(home, paths[i], docs[i], strlen(docs[i]), NULL, 0));
    const char *original = getenv("HOME");
    char *saved = original ? strdup(original) : NULL;
#ifdef _WIN32
    CHECK(_putenv_s("HOME", home) == 0);
#else
    CHECK(setenv("HOME", home, 1) == 0);
#endif
    /* Shared skills remain available as Codex commands, but have a single Settings row. */
    mcode_provider_cmd *commands = h->mcode.commands.items[APP_AGENT_CODEX];
    if (h->mcode.commands.count[APP_AGENT_CODEX] > 0) {
        mcode_provider_cmd saved_cmd = commands[0];
        strcpy(commands[0].cmd, "/proofread");
        snprintf(commands[0].skill_path, sizeof commands[0].skill_path, "%s/%s", home, paths[2]);
        step_frames(h, 3);
        CHECK(cui_get_rect(h->ui, proofread).h == 0);
        CHECK_STR(commands[0].cmd, "/proofread");
        commands[0] = saved_cmd;
    }
    click_rect_center(h, cui_get_rect(h->ui, claude));
    CHECK(h->mcode.skill_tab == MCODE_SKILLS_CLAUDE);
    wait_for_skill_row(h, summarize, 0);
    press_key(h, CUI_KEY_TAB, CUI_MOD_SHIFT);
    CHECK(cui_is_focused(h->ui, codex));
    press_key(h, CUI_KEY_RIGHT, 0);
    press_key(h, CUI_KEY_RIGHT, 0);
    CHECK(h->mcode.skill_tab == MCODE_SKILLS_GEMINI);
    wait_for_skill_row(h, translate, list);
    CHECK(cui_get_rect(h->ui, proofread).h == 0);
    save_screenshot(h, "settings_skills_gemini.png");
    CHECK(cui_get_rect(h->ui, shared).x < cui_get_rect(h->ui, codex).x);
    click_rect_center(h, cui_get_rect(h->ui, shared));
    CHECK(h->mcode.skill_tab == MCODE_SKILLS_SHARED);
    wait_for_skill_row(h, proofread, list);
    save_screenshot(h, "settings_skills_shared.png");
    press_key(h, CUI_KEY_ESCAPE, 0);
    for (int i = 0; i < 100 && h->mcode.skill_scan; ++i) step_frame(h);
    CHECK(!h->chrome.settings_open && !h->mcode.skill_scan);
    CHECK(mcode_file_write(home, ".agents/skills/new-skill/SKILL.md", "Body", 4, NULL, 0));
    h->chrome.settings_open = true;
    step_frames(h, 3);
    wait_for_skill_row(h, added, list);
    CHECK(h->mcode.skill_tab == MCODE_SKILLS_SHARED);
    char skill_path[MCODE_PATH_MAX];
    snprintf(skill_path, sizeof skill_path, "%s/.agents/skills/new-skill/SKILL.md", home);
    CHECK(mcode_file_write(home, ".agents/skills/new-skill/scripts/tool", "Body", 4, NULL, 0));
    cui_push_id_int(h->ui, (int)(cui_make_id(h->ui, "Settings") ^ 0xD1A106u));
    cui_push_id(h->ui, skill_path);
    cui_id trash = cui_make_id(h->ui, CUI_ICON_TRASH_2);
    cui_pop_id(h->ui);
    cui_push_id_int(h->ui, (int)(cui_make_id(h->ui, "Delete skill?") ^ 0xD1A106u));
    cui_id confirm = cui_make_id(h->ui, "Delete skill");
    cui_pop_id(h->ui);
    cui_pop_id(h->ui);
    CHECK(cui_get_rect(h->ui, trash).w > 0);
    click_rect_center(h, cui_get_rect(h->ui, trash));
    step_frames(h, 12);
    CHECK(h->mcode.skill_delete_open && cui_get_rect(h->ui, confirm).w > 0);
    save_screenshot(h, "settings_delete_skill_light.png");
    h->chrome.settings.appearance.theme_mode = APP_THEME_DARK;
    save_screenshot(h, "settings_delete_skill_dark.png");
    press_key(h, CUI_KEY_TAB, 0);
    CHECK(!cui_is_focused(h->ui, filter));
    press_key(h, CUI_KEY_ESCAPE, 0);
    CHECK(!h->mcode.skill_delete_open && h->chrome.settings_open);
    CHECK(file_exists_in(home, ".agents/skills/new-skill/SKILL.md"));
    step_frames(h, 12);
    click_rect_center(h, cui_get_rect(h->ui, trash));
    step_frames(h, 12);
    click_rect_center(h, cui_get_rect(h->ui, confirm));
    CHECK(!h->mcode.skill_delete_open && h->chrome.settings_open);
    CHECK(!file_exists_in(home, ".agents/skills/new-skill/SKILL.md"));
    CHECK(!file_exists_in(home, ".agents/skills/new-skill/scripts/tool"));
    CHECK(file_exists_in(home, paths[2]));
    step_frames(h, 12);
    wait_for_skill_row(h, proofread, list);
    if (h->screenshot_dir) step_frames(h, 270); /* Let the deletion toast expire before resizing. */
    h->chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
    click_rect_center(h, cui_get_rect(h->ui, codex));
    CHECK(h->mcode.skill_tab == MCODE_SKILLS_CODEX);
#ifdef _WIN32
    _putenv_s("HOME", saved ? saved : "");
#else
    if (saved) setenv("HOME", saved, 1); else unsetenv("HOME");
#endif
    free(saved);

    int width = h->width, height = h->height;
    h->width = 520;
    h->height = 380;
    cui_set_viewport(h->ui, (float)h->width, (float)h->height, 1);
    step_frames(h, 3);
    cui_rect area = cui_get_rect(h->ui, list);
    cui_input_mouse_move(h->ui, area.x + 20, area.y + 20);
    step_frame(h);
    cui_input_scroll(h->ui, 0, -100);
    step_frames(h, 12);
    CHECK(cui_get_rect(h->ui, list).y == area.y);
    CHECK(cui_get_rect(h->ui, animate).y < area.y);
    cui_rect last = cui_get_rect(h->ui, rust);
    CHECK(last.y + last.h <= area.y + area.h + 1);
    save_screenshot(h, "settings_skills_compact.png");
    click_rect_center(h, cui_get_rect(h->ui, filter));
    type_text(h, "SAFETY");
    step_frames(h, 12);
    CHECK_STR(h->mcode.skill_filter, "SAFETY");
    CHECK(fabsf(cui_get_rect(h->ui, rust).y - area.y) < 1);
    press_key(h, CUI_KEY_TAB, 0);
    CHECK(!cui_is_focused(h->ui, filter));
    press_key(h, CUI_KEY_TAB, CUI_MOD_SHIFT);
    CHECK(cui_is_focused(h->ui, filter));
    press_key(h, CUI_KEY_ESCAPE, 0);
    CHECK(h->chrome.settings_open && !cui_is_focused(h->ui, filter));
    press_key(h, CUI_KEY_ESCAPE, 0);
    CHECK(!h->chrome.settings_open);
    h->width = width;
    h->height = height;
    cui_set_viewport(h->ui, (float)width, (float)height, 1);
    h->chrome.settings.appearance.theme_mode = APP_THEME_DARK;
    step_frames(h, 3);
    h->chrome.settings_section = SETTINGS_SECTION_GENERAL;
    press_key(h, CUI_KEY_K, CUI_MOD_PRIMARY);
    type_text(h, "Skills");
    press_key(h, CUI_KEY_ENTER, 0);
    CHECK(h->chrome.settings_open && h->chrome.settings_section == SETTINGS_SECTION_SKILLS);
    press_key(h, CUI_KEY_ESCAPE, 0);
    CHECK(!h->chrome.settings_open);
}

static void test_provider_comparison(ui_harness *h, const char *tmp_base, const char *exe_arg) {
    mcode_app *app = &h->mcode;
    char exe[APP_CLI_PATH_MAX];
#ifdef _WIN32
    (void)exe_arg;
    DWORD exe_len = GetModuleFileNameA(NULL, exe, sizeof exe);
    CHECK(exe_len > 0 && exe_len < sizeof exe);
    if (exe_len == 0 || exe_len >= sizeof exe) return;
#else
    char *resolved = realpath(exe_arg, NULL);
    CHECK(resolved && strlen(resolved) < sizeof exe);
    if (!resolved) return;
    snprintf(exe, sizeof exe, "%s", resolved);
    free(resolved);
#endif
    snprintf(h->chrome.settings.mcode.codex_bin, sizeof h->chrome.settings.mcode.codex_bin, "%s", exe);
    snprintf(h->chrome.settings.mcode.agy_bin, sizeof h->chrome.settings.mcode.agy_bin, "%s", exe);
    h->chrome.settings.mcode.default_agent = APP_AGENT_CODEX;
    snprintf(h->chrome.settings.mcode.default_codex_model, APP_MODEL_NAME_MAX, "gpt-6.1-sol");
    mcode_agent_detect_clis(&h->chrome.settings, &app->cli_status);
    app->models.count[APP_AGENT_CODEX] = 1;
    app->models.items[APP_AGENT_CODEX][0] = (mcode_model_option){
        .id = "gpt-6.1-sol", .label = "GPT-6.1 Sol", .efforts = { "low", "medium", "high" }, .effort_count = 3,
    };
    app->models.count[APP_AGENT_AGY] = 1;
    app->models.items[APP_AGENT_AGY][0] = (mcode_model_option){
        .id = "gemini-4-hydrogen-medium", .label = "Gemini 4 Hydrogen (Medium)",
    };

    char repo[MCODE_PATH_MAX];
    snprintf(repo, sizeof repo, "%s/compare-project", tmp_base);
    make_dir_p(repo);
    CHECK(run_git(repo, (const char *const[]){ "git", "init", NULL }));
    CHECK(run_git(repo, (const char *const[]){ "git", "config", "core.autocrlf", "false", NULL }));
    mcode_project *proj = mcode_store_add_project(&app->store, repo, "Compare Project");
    CHECK(proj && proj->is_git_repo);
    if (!proj) return;
    char project_id[MCODE_ID_MAX];
    snprintf(project_id, sizeof project_id, "%s", proj->id);
    mcode_thread *draft = mcode_store_add_thread(&app->store, proj, "New thread", APP_AGENT_CODEX, "", false, repo, NULL);
    CHECK(draft != NULL);
    if (!draft) return;
    draft->is_draft = true;
    mcode_thread_set_composer_draft(draft, "Keep this unrelated draft");
    snprintf(app->store.selected_project_id, sizeof app->store.selected_project_id, "%s", project_id);
    mcode_ui_promote_project(app, project_id);
    app->store.show_sidebar = true;
    h->chrome.settings.appearance.theme_mode = APP_THEME_DARK;
    step_frames(h, 3);

    cui_push_id(h->ui, project_id);
    cui_rect header = cui_get_rect(h->ui, cui_make_id(h->ui, "phdr"));
    cui_pop_id(h->ui);
    right_click_point(h, header.x + 30, header.y + header.h / 2);
    step_frames(h, 3);
    cui_push_id(h->ui, project_id);
    cui_push_id_int(h->ui, (int)(cui_make_id(h->ui, "pmenu") ^ 0xC7Cu));
    cui_rect entry = cui_get_rect(h->ui, cui_make_id(h->ui, "Multi-Provider Test..."));
    cui_pop_id(h->ui);
    cui_pop_id(h->ui);
    CHECK(entry.w > 0);
    click_rect_center(h, entry);
    step_frames(h, 3);
    CHECK(app->provider_test_open);
    CHECK_STR(app->provider_test_project_id, project_id);
    press_key(h, CUI_KEY_ESCAPE, 0);
    CHECK(app->provider_test_open); /* The first Escape leaves the textarea. */
    press_key(h, CUI_KEY_ESCAPE, 0);
    CHECK(!app->provider_test_open);

    press_key(h, CUI_KEY_K, CUI_MOD_PRIMARY);
    type_text(h, "Multi-Provider Test");
    press_key(h, CUI_KEY_ENTER, 0);
    CHECK(app->provider_test_open && !h->chrome.palette_open);
    const char *task = "Update seed.txt with your result.\nKeep changes in this checkout.";
    type_text(h, "Update seed.txt with your result.");
    press_key(h, CUI_KEY_ENTER, 0);
    type_text(h, "Keep changes in this checkout.");
    CHECK_STR(app->provider_test_task, task);
    press_key(h, CUI_KEY_TAB, 0);
    press_key(h, CUI_KEY_DOWN, 0);
    press_key(h, CUI_KEY_ESCAPE, 0);
    CHECK(app->provider_test_open);
    int first = app->store.thread_count;
    press_key(h, CUI_KEY_N, CUI_MOD_PRIMARY);
    CHECK(app->store.thread_count == first);

    provider_test_pick(h, 0, "test-effort", NULL, 3, "High");
    click_rect_center(h, provider_test_rect(h, -1, "Add Run"));
    step_frames(h, 2);
    provider_test_pick(h, 1, "test-effort", NULL, 1, "Low");
    click_rect_center(h, provider_test_rect(h, -1, "Add Run"));
    step_frames(h, 2);
    provider_test_pick(h, 2, "test-provider", NULL, 2, "Antigravity CLI");
    provider_test_pick(h, 2, "test-model", "Hydrogen", 0, "Gemini 4 Hydrogen (Medium)");
    click_rect_center(h, provider_test_rect(h, -1, "Add Run"));
    step_frames(h, 2);
    click_rect_center(h, provider_test_rect(h, 3, "Remove"));
    step_frames(h, 2);
    CHECK(app->provider_test_count == 3);
    CHECK_STR(app->provider_test_runs[0].effort, "high");
    CHECK_STR(app->provider_test_runs[1].effort, "low");
    CHECK_STR(app->provider_test_runs[2].model, "gemini-4-hydrogen-medium");
    save_screenshot(h, "37_provider_test_dark.png");
    h->chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
    save_screenshot(h, "37_provider_test_light.png");

    int width = h->width, height = h->height;
    h->width = 520;
    h->height = 460;
    cui_set_viewport(h->ui, (float)h->width, (float)h->height, 1.0f);
    step_frames(h, 3);
    cui_rect scroll = provider_test_rect(h, -1, "provider-test-scroll");
    cui_input_mouse_move(h->ui, scroll.x + scroll.w - 10, scroll.y + scroll.h / 2);
    step_frame(h);
    cui_input_scroll(h->ui, 0, -100);
    step_frames(h, 12);
    cui_rect add = provider_test_rect(h, -1, "Add Run");
    cui_rect launch = provider_test_rect(h, -1, "###run-provider-test");
    CHECK(add.y + add.h <= scroll.y + scroll.h + 1);
    CHECK(launch.y >= scroll.y + scroll.h && launch.y + launch.h < h->height);
    press_key(h, CUI_KEY_TAB, CUI_MOD_SHIFT);
    press_key(h, CUI_KEY_TAB, CUI_MOD_SHIFT);
    step_frames(h, 12);
    cui_rect model = provider_test_rect(h, 2, "test-model");
    CHECK(model.y >= scroll.y && model.y + model.h <= scroll.y + scroll.h);
    save_screenshot(h, "37_provider_test_compact.png");
    h->width = width;
    h->height = height;
    cui_set_viewport(h->ui, (float)width, (float)height, 1.0f);
    h->chrome.settings.appearance.theme_mode = APP_THEME_DARK;
    step_frames(h, 2);

    /* A failed setup keeps the form and starts zero providers. */
    char blocked[MCODE_PATH_MAX + 32];
    snprintf(blocked, sizeof blocked, "%s/.mcode-worktrees", repo);
    write_text_file(blocked, "Blocks creation of worktrees\n");
    wait_for_provider_test_setup(h);
    CHECK(app->provider_test_open && app->provider_test_error[0]);
    CHECK_STR(app->provider_test_task, task);
    CHECK(app->store.thread_count == first);
    CHECK(remove(blocked) == 0);

    char seed[MCODE_PATH_MAX];
    snprintf(seed, sizeof seed, "%s/seed.txt", repo);
    write_text_file(seed, "Committed baseline\n");
    CHECK(run_git(repo, (const char *const[]){ "git", "add", "seed.txt", NULL }));
    CHECK(run_git(repo, (const char *const[]){ "git", "-c", "user.name=Mcode", "-c", "user.email=test@mcode.local",
                                             "commit", "-m", "Test baseline", NULL }));
    write_text_file(seed, "Uncommitted project edit\n");
#ifndef _WIN32
    char hook[MCODE_PATH_MAX + 32];
    snprintf(hook, sizeof hook, "%s/.git/hooks/post-checkout", repo);
    write_text_file(hook, "#!/bin/sh\ncase \"$PWD\" in *-2) exit 1;; esac\n");
    CHECK(chmod(hook, 0755) == 0);
    wait_for_provider_test_setup(h);
    CHECK(app->provider_test_open && strstr(app->provider_test_error, "prepare run 2"));
    CHECK(app->store.thread_count == first);
    mcode_git_worktree worktrees[4];
    CHECK(mcode_git_list_worktrees(repo, worktrees, 4) == 1);
    CHECK(unlink(hook) == 0);
#endif
    app->store.thread_cap = first; /* Force the test's first insertion to grow the thread array. */
    step_frames(h, 3);
    wait_for_provider_test_setup(h);
    wait_for_provider_test_runs(h, first, 3);
    CHECK(!app->provider_test_open && app->store.thread_count == first + 3);
    if (app->store.thread_count != first + 3) return;
    draft = mcode_store_selected_thread(&app->store);
    CHECK(draft && draft->is_draft);
    if (draft) CHECK_STR(mcode_str_cstr(&draft->composer_draft), "Keep this unrelated draft");
    check_file_contains(repo, "seed.txt", "Uncommitted project edit");
    CHECK(!file_exists_in(repo, "test-provider.jsonl"));
    char run_ids[3][MCODE_ID_MAX];
    const char *comparison_id = run_ids[0];
    for (int i = 0; i < 3; ++i) {
        const mcode_thread *t = &app->store.threads[first + i];
        snprintf(run_ids[i], sizeof run_ids[i], "%s", t->id);
        CHECK_STR(t->comparison_id, comparison_id);
        CHECK(t->is_worktree && strcmp(t->workdir, repo) != 0 && t->turn_count == 1);
        CHECK_STR(t->project_id, project_id);
        if (i > 0) CHECK(strcmp(t->workdir, app->store.threads[first + i - 1].workdir) != 0);
        if (t->turn_count == 1) {
            CHECK_STR(mcode_str_cstr(&t->turns[0].prompt), task);
            CHECK(!t->turns[0].failed && !t->turns[0].running);
            if (app->store.threads[first].turn_count > 0) {
                CHECK_STR(t->turns[0].checkpoint_tree, app->store.threads[first].turns[0].checkpoint_tree);
            }
        }
        check_file_contains(t->workdir, "test-provider.jsonl", "Update seed.txt with your result.");
        check_file_contains(t->workdir, "test-provider.jsonl", i == 2 ? "\"modelId\":\"gemini-4-hydrogen-medium\"" : "\"model\":\"gpt-6.1-sol\"");
        if (i < 2) check_file_contains(t->workdir, "test-provider.jsonl", i == 0 ? "\"effort\":\"high\"" : "\"effort\":\"low\"");
        check_file_contains(t->workdir, "seed.txt", i == 0 ? "Codex High" : i == 1 ? "Codex Low" : "Antigravity");
    }

    app->store.show_diff_panel = true;
    app->store.show_terminal_panel = false;
    app->store.diff_ratio = 0.70f;
    app->sidebar_commit_msg[0] = '\0';
    step_frames(h, 3);
    cui_rect row = thread_row_rect(h->ui, project_id, comparison_id);
    CHECK(row.w > 0 && row.h > 0);
    CHECK(thread_row_rect(h->ui, project_id, run_ids[1]).w == 0);
    CHECK(thread_row_rect(h->ui, project_id, run_ids[2]).w == 0);
    click_rect_center(h, row);
    step_frames(h, 2);
    CHECK_STR(app->store.selected_thread_id, comparison_id);

    cui_push_id(h->ui, comparison_id);
    cui_id high_tab = tab_item_id(h->ui, "comparison-runs", 0);
    cui_id low_tab = tab_item_id(h->ui, "comparison-runs", 1);
    cui_id gemini_tab = tab_item_id(h->ui, "comparison-runs", 2);
    cui_pop_id(h->ui);
    cui_rect low = cui_get_rect(h->ui, low_tab);
    CHECK(low.w > 0 && low.h > 0);
    int nav_count = app->nav_count;
    click_rect_center(h, low);
    CHECK_STR(app->store.selected_thread_id, run_ids[1]);
    const mcode_thread *low_run = mcode_store_find_thread(&app->store, run_ids[1]);
    CHECK(low_run && strcmp(app->git_workdir, low_run->workdir) == 0);
    CHECK(app->nav_count == nav_count);

    press_key(h, CUI_KEY_TAB, CUI_MOD_SHIFT);
    CHECK(cui_is_focused(h->ui, high_tab));
    press_key(h, CUI_KEY_RIGHT, 0);
    CHECK(cui_is_focused(h->ui, low_tab));
    press_key(h, CUI_KEY_RIGHT, 0);
    CHECK(cui_is_focused(h->ui, gemini_tab));
    CHECK_STR(app->store.selected_thread_id, run_ids[2]);
    press_key(h, CUI_KEY_ESCAPE, 0);
    const mcode_thread *gemini = mcode_store_selected_thread(&app->store);
    CHECK(gemini && gemini->agent == APP_AGENT_AGY);
    if (!gemini) return;
    CHECK_STR(app->git_workdir, gemini->workdir);
    CHECK_STR(app->file_tree.root_path, gemini->workdir);
    CHECK_STR(gemini->comparison_id, comparison_id);
    save_screenshot(h, "37_comparison_thread_dark.png");
    h->chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
    save_screenshot(h, "37_comparison_thread_light.png");
    h->chrome.settings.appearance.theme_mode = APP_THEME_DARK;

    mcode_ui_open_file_preview(app, h->ui, gemini->workdir, "seed.txt");
    step_frames(h, 2);
    int tab = app->active_tab;
    CHECK(tab >= 0);
    if (tab >= 0) {
        app->tabs[tab].dirty = true;
        /* Switching to another worktree run preserves Gemini's dirty tab in its own workspace */
        click_rect_center(h, cui_get_rect(h->ui, high_tab));
        CHECK(!app->unsaved_dialog_open);
        CHECK_STR(app->store.selected_thread_id, run_ids[0]);
        CHECK(app->tab_count == 0);
        click_rect_center(h, cui_get_rect(h->ui, gemini_tab));
        CHECK_STR(app->store.selected_thread_id, run_ids[2]);
        CHECK(app->tab_count == 1 && app->active_tab == 0 && app->tabs[0].dirty);
        app->tabs[0].dirty = false;
        mcode_ui_close_inspector(app);
    }

    app->store.show_diff_panel = false;
    h->width = 700;
    h->height = 560;
    cui_set_viewport(h->ui, (float)h->width, (float)h->height, 1.0f);
    step_frames(h, 3);
    cui_push_id(h->ui, comparison_id);
    cui_id picker = cui_make_id(h->ui, "comparison-run-picker");
    cui_pop_id(h->ui);
    cui_rect picker_rect = cui_get_rect(h->ui, picker);
    CHECK(picker_rect.w > 0 && picker_rect.x + picker_rect.w < (float)h->width);
    click_rect_center(h, picker_rect);
    press_key(h, CUI_KEY_ESCAPE, 0);
    CHECK_STR(app->store.selected_thread_id, run_ids[2]);
    click_rect_center(h, picker_rect);
    press_key(h, CUI_KEY_UP, 0);
    press_key(h, CUI_KEY_ENTER, 0);
    CHECK_STR(app->store.selected_thread_id, run_ids[1]);
    click_rect_center(h, picker_rect);
    press_key(h, CUI_KEY_DOWN, 0);
    press_key(h, CUI_KEY_ENTER, 0);
    CHECK_STR(app->store.selected_thread_id, run_ids[2]);
    save_screenshot(h, "37_comparison_thread_compact.png");
    h->width = width;
    h->height = height;
    cui_set_viewport(h->ui, (float)width, (float)height, 1.0f);
    app->store.show_diff_panel = true;
    step_frames(h, 2);

    CHECK(mcode_store_save(&app->store, app->state_path));
    mcode_store reloaded;
    mcode_store_init(&reloaded);
    CHECK(mcode_store_load(&reloaded, app->state_path));
    CHECK_STR(reloaded.selected_thread_id, run_ids[2]);
    for (int i = 0; i < 3; ++i) {
        mcode_thread *run = mcode_store_find_thread(&reloaded, run_ids[i]);
        CHECK(run && strcmp(run->comparison_id, comparison_id) == 0);
        CHECK(run && run->turns_loaded == (i == 2));
    }
    char hits[4][MCODE_ID_MAX] = {0};
    CHECK(mcode_store_search_threads(&reloaded, "Antigravity test worktree", hits, 4) == 1);
    CHECK_STR(hits[0], comparison_id);
    CHECK(mcode_store_search_threads(&reloaded, "Update seed.txt with your result", hits, 4) == 1);
    mcode_store_free(&reloaded);

    /* A plain folder has the same run flow and gets a private baseline for its files. */
    mcode_ui_select_thread(app, comparison_id);
    char plain[MCODE_PATH_MAX], file[MCODE_PATH_MAX + 32];
    snprintf(plain, sizeof plain, "%s/plain project", tmp_base);
    make_dir_p(plain);
    snprintf(file, sizeof file, "%s/seed.txt", plain);
    write_text_file(file, "Committed baseline\n");
    /* Exercise CRLF checkout regardless of the runner's Git configuration. */
    snprintf(file, sizeof file, "%s/.gitattributes", plain);
    write_text_file(file, "seed.txt text eol=crlf\n");
    snprintf(file, sizeof file, "%s/.gitignore", plain);
    write_text_file(file, "ignored.txt\n");
    snprintf(file, sizeof file, "%s/ignored.txt", plain);
    write_text_file(file, "Local file\n");
    proj = mcode_store_add_project(&app->store, plain, "Plain Folder");
    CHECK(proj && !proj->is_git_repo);
    if (!proj) return;
    mcode_ui_open_provider_test(app, proj);
    step_frames(h, 3);
    type_text(h, "Update seed.txt from this plain folder.");
    provider_test_pick(h, 0, "test-effort", NULL, 3, "High");
    click_rect_center(h, provider_test_rect(h, -1, "Add Run"));
    step_frames(h, 2);
    provider_test_pick(h, 1, "test-effort", NULL, 1, "Low");
    first = app->store.thread_count;
    wait_for_provider_test_setup(h);
    wait_for_provider_test_runs(h, first, 2);
    CHECK(!app->provider_test_open && app->store.thread_count == first + 2);
    check_file_contains(plain, "seed.txt", "Committed baseline");
    CHECK(!file_exists_in(plain, ".git/HEAD"));
    if (app->store.thread_count != first + 2) return;
    const mcode_thread *selected = mcode_store_selected_thread(&app->store);
    CHECK(selected == &app->store.threads[first] && app->git_sync.valid && app->file_tree.is_git_repo);
    char plain_ids[2][MCODE_ID_MAX], plain_workdirs[2][MCODE_PATH_MAX];
    for (int i = 0; i < 2; ++i) {
        const mcode_thread *t = &app->store.threads[first + i];
        snprintf(plain_ids[i], sizeof plain_ids[i], "%s", t->id);
        snprintf(plain_workdirs[i], sizeof plain_workdirs[i], "%s", t->workdir);
        CHECK(t->is_worktree && t->turn_count == 1 && !t->turns[0].failed);
        CHECK_STR(t->comparison_id, plain_ids[0]);
        CHECK(!file_exists_in(t->workdir, "ignored.txt"));
        check_file_contains(t->workdir, "seed.txt", i == 0 ? "Codex High" : "Codex Low");
    }

    char plain_project_id[MCODE_ID_MAX];
    snprintf(plain_project_id, sizeof plain_project_id, "%s", app->store.threads[first].project_id);
    step_frames(h, 3);
    row = thread_row_rect(h->ui, plain_project_id, plain_ids[0]);
    right_click_point(h, row.x + row.w / 2, row.y + row.h / 2);
    step_frames(h, 3);
    cui_push_id(h->ui, plain_project_id);
    cui_push_id(h->ui, plain_ids[0]);
    cui_push_id_int(h->ui, (int)(cui_make_id(h->ui, "tmenu") ^ 0xC7Cu));
    cui_rect remove_test = cui_get_rect(h->ui, cui_make_id(h->ui, "Remove Test from Mcode"));
    for (int i = 0; i < 3; ++i) cui_pop_id(h->ui);
    CHECK(remove_test.w > 0 && remove_test.h > 0);
    click_rect_center(h, remove_test);
    CHECK(app->store.thread_count == first);
    for (int i = 0; i < 2; ++i) {
        CHECK(!mcode_store_find_thread(&app->store, plain_ids[i]));
        CHECK(file_exists_in(plain_workdirs[i], "seed.txt"));
    }
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "app-server") == 0) return mock_test_provider(false);
    if (argc > 1 && strcmp(argv[1], "acp") == 0) return mock_test_provider(true);
    const char *screenshot_dir = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--screenshots") == 0 && i + 1 < argc) screenshot_dir = argv[++i];
    }
    if (screenshot_dir && screenshot_dir[0]) make_dir_p(screenshot_dir);

    char tmp_base[MCODE_PATH_MAX], repo_dir[MCODE_PATH_MAX], settings_dir[MCODE_PATH_MAX], settings_path[MCODE_PATH_MAX];
    make_temp_dir(tmp_base, sizeof tmp_base, "root");
    snprintf(repo_dir, sizeof repo_dir, "%s/repo", tmp_base);
    snprintf(settings_dir, sizeof settings_dir, "%s/cfg", tmp_base);
    snprintf(settings_path, sizeof settings_path, "%s/settings.json", settings_dir);
    make_dir_p(repo_dir);
    make_dir_p(settings_dir);

    setup_test_repo(repo_dir);

    /* Keep ui_harness (~647 KB) in static storage like main.c's app_state to stay well under Windows' 1 MB stack. */
    static ui_harness h;
    h.width = 1280;
    h.height = 800;
    h.screenshot_dir = screenshot_dir;
    h.pixels = calloc((size_t)h.width * (size_t)h.height, 4);
    CHECK(h.pixels != NULL);

    char *fake_argv[] = { "mcode_ui_tests", "--settings", settings_path, NULL };
    int exit_code = 0;
    CHECK(app_chrome_init(&h.chrome, 3, fake_argv, &exit_code));
    h.chrome.env_screenshot_mode = true;
    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
    h.chrome.settings.appearance.accent = CUI_ACCENT_BLUE;
    h.chrome.settings.appearance.reduced_motion = true;

    mcode_app_init(&h.mcode, &h.chrome);
    register_all_actions(&h.chrome, &h.mcode);

    h.sw = cui_sw_create();
    h.ui = cui_create(&(cui_ctx_desc){ .renderer = cui_sw_iface(h.sw), .theme = CUI_THEME_DARK, .accent = CUI_ACCENT_BLUE });
    CHECK(h.sw != NULL && h.ui != NULL);
    cui_set_platform(h.ui, &(cui_platform_iface){
        .get_clipboard = fake_get_clipboard,
        .set_clipboard = fake_set_clipboard,
    });
    cui_set_viewport(h.ui, (float)h.width, (float)h.height, 1.0f);

    mcode_project *proj = mcode_ui_add_project_and_open(&h.mcode, h.ui, repo_dir, "demo-repo");
    CHECK(proj != NULL);
    if (proj) {
        proj->action_count = 1;
        snprintf(proj->actions[0].name, sizeof proj->actions[0].name, "Test");
        snprintf(proj->actions[0].command, sizeof proj->actions[0].command, "echo ok");
    }
    mcode_thread *thread = mcode_store_selected_thread(&h.mcode.store);
    CHECK(thread != NULL);
    if (thread) populate_thread_turns(thread, repo_dir);
    mcode_ui_refresh_workspace_git(&h.mcode);
    h.mcode.store.show_sidebar = true;
    h.mcode.store.show_diff_panel = true;
    h.mcode.store.show_terminal_panel = false;
    mcode_ui_focus_composer(&h.mcode, h.ui);
    step_frames(&h, 4);

    /* TEST 1: Global shortcuts while composer focused + modal guard + reopen */
    CHECK(cui_wants_keyboard(h.ui));
    press_key(&h, CUI_KEY_P, CUI_MOD_PRIMARY);
    CHECK(h.mcode.quick_open_open);
    press_key(&h, CUI_KEY_B, CUI_MOD_PRIMARY | CUI_MOD_SHIFT); /* Blocked by modal guard */
    CHECK(!h.mcode.git_tools_open && h.mcode.quick_open_open);
    press_key(&h, CUI_KEY_ESCAPE, 0);
    CHECK(!h.mcode.quick_open_open);

    check_shortcut_modal_cycle(&h, CUI_KEY_G, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, &h.mcode.project_search_open);
    check_shortcut_modal_cycle(&h, CUI_KEY_B, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, &h.mcode.git_tools_open);
    press_key(&h, CUI_KEY_B, CUI_MOD_PRIMARY | CUI_MOD_SHIFT); /* Second reopen */
    CHECK(h.mcode.git_tools_open);
    press_key(&h, CUI_KEY_ESCAPE, 0);
    CHECK(!h.mcode.git_tools_open);
    check_shortcut_modal_cycle(&h, CUI_KEY_K, CUI_MOD_PRIMARY, &h.chrome.palette_open);

    mcode_ui_focus_composer(&h.mcode, h.ui);
    step_frames(&h, 2);
    press_key(&h, CUI_KEY_J, CUI_MOD_PRIMARY);
    CHECK(h.mcode.store.show_terminal_panel);
    press_key(&h, CUI_KEY_J, CUI_MOD_PRIMARY);
    CHECK(!h.mcode.store.show_terminal_panel);

    /* TEST 2: Quick Open ranking (>64 files) + consistent font across selection + Enter opens editable file tab */
    mcode_ui_focus_composer(&h.mcode, h.ui);
    step_frames(&h, 2);
    press_key(&h, CUI_KEY_P, CUI_MOD_PRIMARY);
    CHECK(h.mcode.quick_open_open && h.mcode.cached_project_file_count >= 80);
    {
        cui_id qo_dlg_id = cui_make_id(h.ui, "Quick Open File");
        cui_rect panel_r = cui_get_rect(h.ui, qo_dlg_id);
        cui_push_id_int(h.ui, (int)qo_dlg_id);
        cui_rect list_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-list"));
        cui_rect r0 = {0}, r1 = {0};
        get_indexed_id(h.ui, 0, "qo-row", &r0);
        get_indexed_id(h.ui, 1, "qo-row", &r1);
        cui_pop_id(h.ui);
        CHECK(list_r.w > 200.0f && r0.w > 100.0f && r0.h > 16.0f && fabsf(r0.h - r1.h) < 0.5f);
        /* Verify compact outer dialog padding (~8px, well below cui_dialog's 24px default) */
        CHECK(panel_r.w > 400.0f && list_r.x - panel_r.x >= 6.0f && list_r.x - panel_r.x <= 10.0f);

        /* Measure row 0 text glyph bounds while selected vs after moving selection to row 1 */
        float bounds[2][4] = { { 1e9f, -1e9f, 1e9f, -1e9f }, { 1e9f, -1e9f, 1e9f, -1e9f } };
        for (int pass = 0; pass < 2; ++pass) {
            if (pass == 1) {
                press_key(&h, CUI_KEY_DOWN, 0);
                CHECK(h.mcode.quick_open_selected == 1);
            }
            const cui_draw_data *dd = cui_get_draw_data(h.ui);
            CHECK(dd != NULL);
            if (dd) {
                for (int ci = 0; ci < dd->command_count; ++ci) {
                    const cui_draw_cmd *cmd = &dd->commands[ci];
                    if (fabsf(cmd->clip.x - list_r.x) > 2.0f || fabsf(cmd->clip.y - list_r.y) > 2.0f ||
                        fabsf(cmd->clip.w - list_r.w) > 2.0f || fabsf(cmd->clip.h - list_r.h) > 2.0f) continue;
                    for (uint32_t ii = 0; ii < cmd->index_count; ++ii) {
                        const cui_vertex *v = &dd->vertices[dd->indices[cmd->index_offset + ii]];
                        if ((int)v->mode != CUI_SHADE_TEXT) continue;
                        if (v->x < r0.x + 28.0f || v->x > r0.x + r0.w ||
                            v->y < r0.y || v->y > r0.y + r0.h) continue;
                        if (v->x < bounds[pass][0]) bounds[pass][0] = v->x;
                        if (v->x > bounds[pass][1]) bounds[pass][1] = v->x;
                        if (v->y < bounds[pass][2]) bounds[pass][2] = v->y;
                        if (v->y > bounds[pass][3]) bounds[pass][3] = v->y;
                    }
                }
            }
        }
        float w_sel = bounds[0][1] - bounds[0][0], w_unsel = bounds[1][1] - bounds[1][0];
        float h_sel = bounds[0][3] - bounds[0][2], h_unsel = bounds[1][3] - bounds[1][2];
        CHECK(w_sel > 25.0f && w_unsel > 25.0f);
        CHECK(fabsf(w_sel - w_unsel) < 0.5f);
        CHECK(fabsf(h_sel - h_unsel) < 0.5f);
        CHECK(fabsf(bounds[0][0] - bounds[1][0]) < 0.5f);

        save_screenshot(&h, "01b_quick_open_list_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "01c_quick_open_list_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Held Down navigation past visible list must scroll immediately with zero row clipping on every frame */
        for (int k = 0; k < 20; ++k) {
            cui_input_key(h.ui, CUI_KEY_DOWN, true, 0);
            step_frame(&h);
            cui_rect r_sel = {0};
            cui_push_id_int(h.ui, (int)qo_dlg_id);
            cui_rect lr = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-list"));
            get_indexed_id(h.ui, h.mcode.quick_open_selected, "qo-row", &r_sel);
            cui_pop_id(h.ui);
            CHECK(r_sel.y >= lr.y && r_sel.y + r_sel.h <= lr.y + lr.h);
        }
        cui_input_key(h.ui, CUI_KEY_DOWN, false, 0);
        step_frame(&h);
        CHECK(h.mcode.quick_open_selected == 21);
        {
            cui_rect r_top = {0}, r_sel = {0};
            cui_push_id_int(h.ui, (int)qo_dlg_id);
            cui_rect lr = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-list"));
            get_indexed_id(h.ui, 0, "qo-row", &r_top);
            get_indexed_id(h.ui, 21, "qo-row", &r_sel);
            cui_pop_id(h.ui);
            CHECK(r_top.y < lr.y - 100.0f);
            CHECK(r_sel.y >= lr.y && r_sel.y + r_sel.h <= lr.y + lr.h);
        }
        save_screenshot(&h, "01d_quick_open_scrolled_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "01e_quick_open_scrolled_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Held Up arrow scrolls back to top with zero row clipping on every frame */
        for (int k = 0; k < 21; ++k) {
            cui_input_key(h.ui, CUI_KEY_UP, true, 0);
            step_frame(&h);
            cui_rect r_sel = {0};
            cui_push_id_int(h.ui, (int)qo_dlg_id);
            cui_rect lr = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-list"));
            get_indexed_id(h.ui, h.mcode.quick_open_selected, "qo-row", &r_sel);
            cui_pop_id(h.ui);
            CHECK(r_sel.y >= lr.y && r_sel.y + r_sel.h <= lr.y + lr.h);
        }
        cui_input_key(h.ui, CUI_KEY_UP, false, 0);
        step_frame(&h);
        CHECK(h.mcode.quick_open_selected == 0);
        {
            cui_rect r_top = {0};
            cui_push_id_int(h.ui, (int)qo_dlg_id);
            cui_rect lr = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-list"));
            get_indexed_id(h.ui, 0, "qo-row", &r_top);
            cui_pop_id(h.ui);
            CHECK(fabsf(r_top.y - lr.y) < 1.0f);
        }

        /* Wrap from top (Up -> 63) snaps bottom row fully inside view immediately, and Down -> 0 returns to top */
        cui_input_key(h.ui, CUI_KEY_UP, true, 0);
        step_frame(&h);
        cui_input_key(h.ui, CUI_KEY_UP, false, 0);
        CHECK(h.mcode.quick_open_selected == 63);
        {
            cui_rect r_top = {0}, r_last = {0};
            cui_push_id_int(h.ui, (int)qo_dlg_id);
            cui_rect lr = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-list"));
            get_indexed_id(h.ui, 0, "qo-row", &r_top);
            get_indexed_id(h.ui, 63, "qo-row", &r_last);
            cui_pop_id(h.ui);
            CHECK(r_top.y < lr.y - 500.0f);
            CHECK(r_last.y >= lr.y && r_last.y + r_last.h <= lr.y + lr.h);
        }
        save_screenshot(&h, "01f_quick_open_bottom_dark.png");
        cui_input_key(h.ui, CUI_KEY_DOWN, true, 0);
        step_frame(&h);
        cui_input_key(h.ui, CUI_KEY_DOWN, false, 0);
        CHECK(h.mcode.quick_open_selected == 0);
        {
            cui_rect r_top = {0};
            cui_push_id_int(h.ui, (int)qo_dlg_id);
            cui_rect lr = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-list"));
            get_indexed_id(h.ui, 0, "qo-row", &r_top);
            cui_pop_id(h.ui);
            CHECK(fabsf(r_top.y - lr.y) < 1.0f);
        }

        /* Reopening Quick Open after scrolling immediately resets scroll offset to top */
        press_key(&h, CUI_KEY_UP, 0);
        press_key(&h, CUI_KEY_ESCAPE, 0);
        CHECK(!h.mcode.quick_open_open);
        press_key(&h, CUI_KEY_P, CUI_MOD_PRIMARY);
        CHECK(h.mcode.quick_open_open && h.mcode.quick_open_selected == 0);
        {
            cui_rect r_top = {0};
            cui_push_id_int(h.ui, (int)qo_dlg_id);
            cui_rect lr = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-list"));
            get_indexed_id(h.ui, 0, "qo-row", &r_top);
            cui_pop_id(h.ui);
            CHECK(fabsf(r_top.y - lr.y) < 1.0f);
        }

        /* Scroll down again before typing a query to verify query change immediately resets scroll to top */
        press_key(&h, CUI_KEY_UP, 0);
    }
    type_text(&h, "z_target_needle");
    step_frames(&h, 2);
    {
        cui_id qo_dlg_id = cui_make_id(h.ui, "Quick Open File");
        cui_rect r_top = {0};
        cui_push_id_int(h.ui, (int)qo_dlg_id);
        cui_rect lr = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-list"));
        get_indexed_id(h.ui, 0, "qo-row", &r_top);
        cui_pop_id(h.ui);
        CHECK(h.mcode.quick_open_selected == 0 && fabsf(r_top.y - lr.y) < 1.0f);
    }
    save_screenshot(&h, "01_quick_open.png");
    press_key(&h, CUI_KEY_ENTER, 0);
    CHECK(!h.mcode.quick_open_open && h.mcode.tab_count == 1 && h.mcode.active_tab == 0);
    if (h.mcode.tab_count == 1) {
        CHECK(h.mcode.tabs[0].kind == MCODE_TAB_FILE && !h.mcode.tabs[0].dirty);
        CHECK_STR(h.mcode.tabs[0].rel_path, "src/z_target_needle.c");
    }

    /* TEST 3: Code editor typing, Primary+S, Primary+F, Primary+Shift+G, multi-tab, image diff, Primary+W */
    mcode_ui_open_file_at_line(&h.mcode, h.ui, repo_dir, "src/z_target_needle.c", 1);
    step_frames(&h, 3);
    type_text(&h, "/* EDITED_IN_UI */ ");
    step_frames(&h, 2);
    CHECK(h.mcode.tabs[0].dirty && h.mcode.tabs[0].text && strstr(h.mcode.tabs[0].text, "EDITED_IN_UI"));
    uint64_t notify_seq_before = h.chrome.last_notify_seq;
    press_key(&h, CUI_KEY_S, CUI_MOD_PRIMARY);
    CHECK(!h.mcode.tabs[0].dirty);
    CHECK(h.chrome.last_notify_seq == notify_seq_before);
    check_file_contains(repo_dir, "src/z_target_needle.c", "EDITED_IN_UI");

    press_key(&h, CUI_KEY_F, CUI_MOD_PRIMARY);
    CHECK(!h.mcode.chat_find_open && h.mcode.active_tab == 0);
    press_key(&h, CUI_KEY_ESCAPE, 0);
    press_key(&h, CUI_KEY_G, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
    CHECK(h.mcode.project_search_open);
    press_key(&h, CUI_KEY_ESCAPE, 0);
    CHECK(!h.mcode.project_search_open);

    int txt_diff_idx = -1, img_diff_idx = -1;
    for (int i = 0; i < h.mcode.git_file_count; ++i) {
        if (strcmp(h.mcode.git_files[i].path, "src/z_target_needle.c") == 0) txt_diff_idx = i;
        if (strcmp(h.mcode.git_files[i].path, "assets/logo.png") == 0) img_diff_idx = i;
    }
    CHECK(txt_diff_idx >= 0 && img_diff_idx >= 0);
    if (txt_diff_idx >= 0) mcode_ui_open_diff_file(&h.mcode, txt_diff_idx);
    mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "docs/guide.md");
    step_frames(&h, 2);
    h.mcode.active_tab = 0;
    step_frames(&h, 2);
    save_screenshot(&h, "02_multitab_editor.png");

    /* Verify custom accent overrides apply immediately on active workspace (Commit button + Plan mode) */
    {
        app_theme_mode prev_tm = h.chrome.settings.appearance.theme_mode;
        cui_accent prev_ac = h.chrome.settings.appearance.accent;
        int prev_tab = h.mcode.active_tab;
        mcode_thread *sel_t = mcode_store_selected_thread(&h.mcode.store);
        mcode_permission_mode prev_perm = sel_t ? sel_t->perm_mode : MCODE_PERM_ACCEPT_EDITS;

        h.chrome.settings.appearance.theme_mode = APP_THEME_TOKYO_NIGHT;
        h.chrome.settings.appearance.accent = CUI_ACCENT_CORAL;
        step_frames(&h, 1);
        const cui_draw_data *dd = cui_get_draw_data(h.ui);
        if (dd) cui_sw_render(h.sw, dd, h.pixels, h.width, h.height, h.width * 4, CUI_SW_RGBA);
        cui_rect act_commit_r = cui_get_rect(h.ui, cui_make_id(h.ui, "###sc-primary-action"));
        CHECK(act_commit_r.w > 100.0f && act_commit_r.h > 20.0f);
        if (act_commit_r.w > 100.0f && act_commit_r.h > 20.0f) {
            int cx = (int)(act_commit_r.x + 8.0f);
            int cy = (int)(act_commit_r.y + act_commit_r.h * 0.5f);
            const uint8_t *px = h.pixels + ((size_t)cy * (size_t)h.width + (size_t)cx) * 4;
            CHECK(px[0] > 235 && px[1] < 170 && px[2] < 160 && px[0] > px[2] + 80);
        }
        save_screenshot(&h, "02b_tokyo_night_coral_editor.png");

        /* Switching dark+Coral -> light+Coral updates accent polarity immediately on 1 frame */
        h.chrome.settings.appearance.theme_mode = APP_THEME_CATPPUCCIN_LATTE;
        step_frames(&h, 1);
        cui_color latte_coral = cui_theme_get(h.ui)->colors[CUI_TOKEN_ACCENT];
        CHECK(latte_coral.r == 0xd1 && latte_coral.g == 0x40 && latte_coral.b == 0x3a);

        h.chrome.settings.appearance.theme_mode = APP_THEME_TOKYO_NIGHT;
        h.mcode.active_tab = -1;
        if (sel_t) sel_t->perm_mode = MCODE_PERM_PLAN;
        step_frames(&h, 2);
        dd = cui_get_draw_data(h.ui);
        if (dd) cui_sw_render(h.sw, dd, h.pixels, h.width, h.height, h.width * 4, CUI_SW_RGBA);
        cui_rect plan_r = cui_get_rect(h.ui, cui_make_id(h.ui, "perm-mode-btn"));
        if (plan_r.w > 16.0f && plan_r.h > 16.0f) {
            int max_rb = -255;
            int x0 = (int)(plan_r.x + 3.0f), x1 = (int)(plan_r.x + plan_r.w - 3.0f);
            int y0 = (int)(plan_r.y + 3.0f), y1 = (int)(plan_r.y + plan_r.h - 3.0f);
            for (int py = y0; py < y1; ++py) {
                for (int px_x = x0; px_x < x1; ++px_x) {
                    const uint8_t *px = h.pixels + ((size_t)py * (size_t)h.width + (size_t)px_x) * 4;
                    int rb = (int)px[0] - (int)px[2];
                    if (rb > max_rb) max_rb = rb;
                }
            }
            CHECK(max_rb > 40);
        }
        save_screenshot(&h, "02c_tokyo_night_coral_chat.png");

        if (sel_t) sel_t->perm_mode = prev_perm;
        h.mcode.active_tab = prev_tab;
        h.chrome.settings.appearance.theme_mode = prev_tm;
        h.chrome.settings.appearance.accent = prev_ac;
        step_frames(&h, 2);
    }

    if (img_diff_idx >= 0) {
        mcode_ui_open_diff_file(&h.mcode, img_diff_idx);
        step_frames(&h, 4);
        CHECK(h.mcode.active_tab >= 0 && h.mcode.tabs[h.mcode.active_tab].img_old_path[0] != '\0');
        CHECK(h.mcode.active_tab >= 0 && h.mcode.tabs[h.mcode.active_tab].img_path[0] != '\0');
        save_screenshot(&h, "03_visual_image_diff.png");
    }

    int tabs_before_close = h.mcode.tab_count;
    press_key(&h, CUI_KEY_W, CUI_MOD_PRIMARY);
    CHECK(h.mcode.tab_count == tabs_before_close - 1);

    /* TEST 4: Project Search -> hit list & line check */
    press_key(&h, CUI_KEY_G, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
    CHECK(h.mcode.project_search_open);
    type_text(&h, "UNIQUE_SEARCH_TOKEN_42");
    press_key(&h, CUI_KEY_ENTER, 0);
    CHECK(h.mcode.project_search_hit_count >= 1);
    if (h.mcode.project_search_hit_count >= 1) {
        CHECK_STR(h.mcode.project_search_hits[0].rel_path, "src/z_target_needle.c");
        CHECK(h.mcode.project_search_hits[0].line >= 10);
    }
    save_screenshot(&h, "04_project_search.png");
    press_key(&h, CUI_KEY_ESCAPE, 0);
    CHECK(!h.mcode.project_search_open);

    /* TEST 5: Git Repository Tools + commit diff tab */
    mcode_ui_open_git_tools(&h.mcode, h.ui, 0);
    step_frames(&h, 3);
    CHECK(h.mcode.git_tools_open && h.mcode.git_branch_count >= 2 &&
          h.mcode.git_stash_count >= 1 && h.mcode.git_commit_count >= 1 && h.mcode.git_worktree_count >= 1);
    save_screenshot(&h, "05_git_tools.png");
    if (h.mcode.git_commit_count >= 1) {
        mcode_ui_open_commit_tab(&h.mcode, h.ui, repo_dir,
                                 h.mcode.git_commits[0].hash, h.mcode.git_commits[0].subject);
        h.mcode.git_tools_open = false;
        step_frames(&h, 2);
        CHECK(h.mcode.active_tab >= 0 && h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_COMMIT);
    }

    /* TEST 6: File Explorer CRUD modal (New File, Rename, Delete Escape) */
    mcode_ui_open_fs_modal(&h.mcode, MCODE_FS_MODAL_NEW_FILE, repo_dir, "");
    step_frames(&h, 2);
    CHECK(h.mcode.fs_modal_open);
    type_text(&h, "src/created_via_ui.c");
    press_key(&h, CUI_KEY_ENTER, 0);
    CHECK(!h.mcode.fs_modal_open);
    check_file_contains(repo_dir, "src/created_via_ui.c", "");
    CHECK(h.mcode.active_tab >= 0 && strcmp(h.mcode.tabs[h.mcode.active_tab].rel_path, "src/created_via_ui.c") == 0);

    mcode_ui_open_fs_modal(&h.mcode, MCODE_FS_MODAL_RENAME, repo_dir, "src/created_via_ui.c");
    step_frames(&h, 2);
    snprintf(h.mcode.fs_modal_input, sizeof h.mcode.fs_modal_input, "src/renamed_via_ui.c");
    press_key(&h, CUI_KEY_ENTER, 0);
    CHECK(!h.mcode.fs_modal_open && h.mcode.active_tab >= 0 &&
          strcmp(h.mcode.tabs[h.mcode.active_tab].rel_path, "src/renamed_via_ui.c") == 0);

    /* TEST 7: Find in Chat */
    mcode_ui_close_inspector(&h.mcode);
    mcode_ui_focus_composer(&h.mcode, h.ui);
    step_frames(&h, 3);
    press_key(&h, CUI_KEY_F, CUI_MOD_PRIMARY);
    CHECK(h.mcode.chat_find_open);
    type_text(&h, "FINDME_TURN_2");
    step_frames(&h, 2);
    press_key(&h, CUI_KEY_ESCAPE, 0);
    CHECK(!h.mcode.chat_find_open);

    /* TEST 8: Composer `/` slash & `@` file mention autocomplete + Multi-tab Terminal */
    press_key(&h, CUI_KEY_J, CUI_MOD_PRIMARY);
    step_frames(&h, 2);
    CHECK(h.mcode.store.show_terminal_panel && h.mcode.term_count == 1);
    CHECK(mcode_ui_add_terminal_tab(&h.mcode, repo_dir, proj ? proj->id : "") && h.mcode.term_count == 2);
    int term1_id = h.mcode.terms[1].id;
    CHECK(term1_id > h.mcode.terms[0].id);

    thread = mcode_store_selected_thread(&h.mcode.store);
    {
        static const mcode_provider_cmd k_t8_cmds[] = {
            { "/compact",     "Free up context by summarizing conversation", "<instructions>", "" },
            { "/code-review", "Review current diff for bugs and regressions", "[focus]", "" },
        };
        mcode_command_catalog_set(&h.mcode.commands, thread->agent, repo_dir, k_t8_cmds, 2);
    }
    focus_composer_and_type(&h, thread, "/co");
    CHECK(h.mcode.chat_autocomplete_open);
    save_screenshot(&h, "06_chat_autocomplete_terminal.png");
    press_key(&h, CUI_KEY_TAB, 0);
    CHECK_STR(mcode_str_cstr(&thread->composer_draft), "/compact ");
    CHECK(!h.mcode.chat_autocomplete_open);
    mcode_str_clear(&thread->composer_draft);
    step_frames(&h, 1);

    type_text(&h, "inspect @z_target");
    step_frames(&h, 2);
    CHECK(h.mcode.chat_autocomplete_open);
    press_key(&h, CUI_KEY_TAB, 0);
    CHECK(strstr(mcode_str_cstr(&thread->composer_draft), "@src/z_target_needle.c ") != NULL);
    type_text(&h, "please");
    CHECK(strstr(mcode_str_cstr(&thread->composer_draft), "@src/z_target_needle.c please") != NULL);

    /* @main + Enter regression cases A–I */
    {
        int turns_before = thread->turn_count;
        /* Case A: Normal focused composer, type "@main", Enter completes @main.c */
        focus_composer_and_type(&h, thread, "@main");
        CHECK(h.mcode.chat_autocomplete_open);
        save_screenshot(&h, "06b_chat_file_autocomplete_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "06c_chat_file_autocomplete_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);
        press_key(&h, CUI_KEY_ENTER, 0);
        CHECK(thread->turn_count == turns_before && !h.mcode.chat_autocomplete_open);
        CHECK_STR(mcode_str_cstr(&thread->composer_draft), "@main.c ");
        type_text(&h, "explain");
        CHECK_STR(mcode_str_cstr(&thread->composer_draft), "@main.c explain");

        /* Case B: composer_want_focus pending + Enter in the same frame */
        focus_composer_and_type(&h, thread, "@main");
        CHECK(h.mcode.chat_autocomplete_open);
        cui_set_focus(h.ui, 0);
        h.mcode.composer_want_focus = true;
        press_key(&h, CUI_KEY_ENTER, 0);
        CHECK(thread->turn_count == turns_before);
        CHECK_STR(mcode_str_cstr(&thread->composer_draft), "@main.c ");

        /* Case C: Down + Enter arriving in the same frame */
        focus_composer_and_type(&h, thread, "@main");
        CHECK(h.mcode.chat_autocomplete_open);
        cui_input_key(h.ui, CUI_KEY_DOWN, true, 0);
        cui_input_key(h.ui, CUI_KEY_ENTER, true, 0);
        step_frame(&h);
        cui_input_key(h.ui, CUI_KEY_DOWN, false, 0);
        cui_input_key(h.ui, CUI_KEY_ENTER, false, 0);
        step_frame(&h);
        CHECK(thread->turn_count == turns_before);
        CHECK_STR(mcode_str_cstr(&thread->composer_draft), "@src/platform/platform_win32.c ");

        /* Case D: Click fac-row 0 (main.c) with mouse */
        focus_composer_and_type(&h, thread, "@main");
        CHECK(h.mcode.chat_autocomplete_open);
        cui_rect fac_r = { 0 };
        get_indexed_id(h.ui, 0, "fac-row", &fac_r);
        CHECK(fac_r.w > 0.0f && fac_r.h > 0.0f);
        if (fac_r.w > 0.0f) {
            click_rect_center(&h, fac_r);
            CHECK(thread->turn_count == turns_before);
            CHECK_STR(mcode_str_cstr(&thread->composer_draft), "@main.c ");
        }

        /* Case E: fac-row focused + Enter must complete, NOT send */
        focus_composer_and_type(&h, thread, "@main");
        CHECK(h.mcode.chat_autocomplete_open);
        cui_id fac0_id = get_indexed_id(h.ui, 0, "fac-row", &fac_r);
        cui_input_mouse_move(h.ui, fac_r.x + fac_r.w * 0.5f, fac_r.y + fac_r.h * 0.5f);
        cui_set_focus(h.ui, fac0_id);
        step_frame(&h);
        press_key(&h, CUI_KEY_ENTER, 0);
        CHECK(thread->turn_count == turns_before);
        CHECK_STR(mcode_str_cstr(&thread->composer_draft), "@main.c ");

        /* Case F: Fast typing (text_in + Enter in same frame) must not append stray char */
        focus_composer_and_type(&h, thread, "@mai");
        CHECK(h.mcode.chat_autocomplete_open);
        cui_input_text(h.ui, "n");
        cui_input_key(h.ui, CUI_KEY_ENTER, true, 0);
        step_frame(&h);
        cui_input_key(h.ui, CUI_KEY_ENTER, false, 0);
        step_frame(&h);
        CHECK(thread->turn_count == turns_before);
        CHECK_STR(mcode_str_cstr(&thread->composer_draft), "@main.c ");

        /* Case G: Exact verbatim file path "@main.c" closes popup cleanly */
        focus_composer_and_type(&h, thread, "@main.c");
        CHECK(!h.mcode.chat_autocomplete_open);

        /* Case H: Immediate Tab on the very next frame after typing "@main" */
        focus_composer_and_type(&h, thread, NULL);
        type_text(&h, "@main");
        press_key(&h, CUI_KEY_TAB, 0);
        CHECK(thread->turn_count == turns_before);
        CHECK_STR(mcode_str_cstr(&thread->composer_draft), "@main.c ");

        /* Case I: fac-row focused -> Down -> Enter selects 2nd match without sending */
        focus_composer_and_type(&h, thread, "@main");
        CHECK(h.mcode.chat_autocomplete_open);
        cui_set_focus(h.ui, get_indexed_id(h.ui, 0, "fac-row", NULL));
        step_frame(&h);
        press_key(&h, CUI_KEY_DOWN, 0);
        press_key(&h, CUI_KEY_ENTER, 0);
        CHECK(thread->turn_count == turns_before);
        CHECK_STR(mcode_str_cstr(&thread->composer_draft), "@src/platform/platform_win32.c ");
    }

    /* Escape dismisses provider slash autocomplete cleanly */
    focus_composer_and_type(&h, thread, "/code");
    CHECK(h.mcode.chat_autocomplete_open);
    cui_rect ac_row_rect = { 0 };
    get_indexed_id(h.ui, 0, "sac-row", &ac_row_rect);
    CHECK(ac_row_rect.w > 0.0f && ac_row_rect.h > 0.0f);
    press_key(&h, CUI_KEY_ESCAPE, 0);
    CHECK(!h.mcode.chat_autocomplete_open);
    mcode_str_clear(&thread->composer_draft);
    step_frames(&h, 1);

    /* TEST 9: Multi-tab terminal close tab 0 + terminal find bar Escape */
    mcode_ui_close_terminal_tab(&h.mcode, 0);
    step_frames(&h, 2);
    CHECK(h.mcode.term_count == 1 && h.mcode.terms[0].id == term1_id);
    h.mcode.term_search_open = true;
    h.mcode.term_search_want_focus = true;
    step_frames(&h, 2);
    press_key(&h, CUI_KEY_ESCAPE, 0);
    CHECK(!h.mcode.term_search_open);

    /* TEST 10: Turn Rewind (checkpoint restore) & Thread Fork (no UAF) */
    thread = mcode_store_selected_thread(&h.mcode.store);
    CHECK(thread != NULL && thread->turn_count == 6);
    {
        char target_full[MCODE_PATH_MAX];
        snprintf(target_full, sizeof target_full, "%s/src/z_target_needle.c", repo_dir);
        write_text_file(target_full, "/* CORRUPTED AFTER CHECKPOINT */\n");
        mcode_ui_rewind_turn(&h.mcode, h.ui, thread, 5, true);
        step_frames(&h, 2);
        CHECK(thread->turn_count == 5 && thread->session_id[0] == '\0' &&
              strstr(mcode_str_cstr(&thread->composer_draft), "Turn 5 request") != NULL);
        check_file_contains(repo_dir, "src/z_target_needle.c", "UNIQUE_SEARCH_TOKEN_42");
    }

    int count_before_fork = h.mcode.store.thread_count;
    char orig_tid[MCODE_ID_MAX];
    snprintf(orig_tid, sizeof orig_tid, "%s", thread->id);
    mcode_ui_fork_thread(&h.mcode, h.ui, orig_tid, -1);
    step_frames(&h, 3);
    mcode_thread *forked = mcode_store_selected_thread(&h.mcode.store);
    CHECK(h.mcode.store.thread_count == count_before_fork + 1 &&
          forked != NULL && strcmp(forked->id, orig_tid) != 0 &&
          forked->turn_count == 5 && forked->session_id[0] == '\0');

    /* TEST 11: Image paste / select / @-pick / remove / rewind without showing paths in chat */
    {
        char desktop_dir[MCODE_PATH_MAX], desktop_img[MCODE_PATH_MAX], desktop_img2[MCODE_PATH_MAX];
        snprintf(desktop_dir, sizeof desktop_dir, "%s/Desktop", tmp_base);
        make_dir_p(desktop_dir);
        snprintf(desktop_img, sizeof desktop_img, "%s/my image(1).jpg", desktop_dir);
        write_test_png(desktop_img, 215, 75, 120, 250, 225, 110);
        snprintf(desktop_img2, sizeof desktop_img2, "%s/diagram.png", desktop_dir);
        write_test_png(desktop_img2, 55, 155, 225, 240, 245, 255);

#ifdef __APPLE__
        char resolved_pb[MCODE_PATH_MAX] = "";
        CHECK(macos_test_pasteboard_file_url_roundtrip(desktop_img, resolved_pb, sizeof resolved_pb));
        CHECK(strstr(resolved_pb, "my image(1).jpg") != NULL && strcmp(resolved_pb, "my image(1).jpg") != 0);
#endif

        s_fake_clip_text = "my image(1).jpg";
        const char *clip_paths[] = { desktop_img };
        mcode_ui_set_test_clipboard_files(clip_paths, 1);

        h.mcode.active_tab = -1;
        h.mcode.store.show_terminal_panel = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        mcode_thread *ct = mcode_store_selected_thread(&h.mcode.store);
        CHECK(ct != NULL);
        if (ct) {
            /* Add a completed turn with an attached image and clean prompt text ("explain")
             * so we verify the sent user message bubble displays the thumbnail + clean text
             * with no raw image path shown. */
            mcode_turn *img_turn = mcode_thread_add_turn(ct, "explain");
            CHECK(img_turn != NULL);
            if (img_turn) {
                CHECK(mcode_image_list_add(&img_turn->prompt_images, desktop_img));
                mcode_block *tb = mcode_turn_add_block(img_turn, MCODE_BLOCK_TEXT);
                if (tb) mcode_str_set(&tb->text, "This image shows a bright yellow square centered on a striped pink background.");
                img_turn->duration_sec = 1.1f;
            }
            ct->scroll_to_bottom_frames = 3;
            step_frames(&h, 4);

            /* 1. Paste copied image file from Desktop via Cmd+V: draft stays empty, image attaches! */
            focus_composer_and_type(&h, ct, NULL);
            press_key(&h, CUI_KEY_V, CUI_MOD_PRIMARY);
            step_frames(&h, 3);
            CHECK_STR(mcode_str_cstr(&ct->composer_draft), "");
            CHECK(ct->composer_images.count == 1);
            CHECK_STR(ct->composer_images.items[0], desktop_img);

            /* Image-only composer renders the active overlaid Send button (cmp-img-send)
             * aligned directly over cui_chat_composer's disabled send slot. */
            cui_rect send_r = cui_get_rect(h.ui, cui_make_id(h.ui, "cmp-img-send"));
            cui_push_id(h.ui, ct->id);
            cui_id comp_id = cui_make_id(h.ui, "thread-composer");
            cui_pop_id(h.ui);
            cui_rect orig_send_r = cui_get_rect(h.ui, comp_id ^ 0x5E7Du);
            CHECK(send_r.w >= 30.0f && send_r.h >= 30.0f);
            CHECK(orig_send_r.w >= 30.0f &&
                  fabsf(send_r.x - orig_send_r.x) < 1.5f &&
                  fabsf(send_r.y - orig_send_r.y) < 1.5f);

            /* 2. Type clean prompt text: draft has ONLY "explain", never "@.../my image(1).jpg"! */
            type_text(&h, "explain");
            CHECK_STR(mcode_str_cstr(&ct->composer_draft), "explain");
            CHECK(strstr(mcode_str_cstr(&ct->composer_draft), "@") == NULL &&
                  strstr(mcode_str_cstr(&ct->composer_draft), "my image(1).jpg") == NULL &&
                  strstr(mcode_str_cstr(&ct->composer_draft), desktop_dir) == NULL);

            step_frames(&h, 4);
            cui_rect thumb_r = cui_get_rect(h.ui, cui_make_id(h.ui, "draft-img-0"));
            CHECK(thumb_r.w > 40.0f && thumb_r.h > 40.0f);
            save_screenshot(&h, "08_pasted_desktop_image_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 4);
            save_screenshot(&h, "09_pasted_desktop_image_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* 3. Clicking the thumbnail body opens the lightbox; Escape closes it. */
            cui_rect card_click = { thumb_r.x + 8.0f, thumb_r.y + thumb_r.h - 24.0f, 16.0f, 16.0f };
            click_rect_center(&h, card_click);
            CHECK(h.mcode.image_lightbox_open);
            press_key(&h, CUI_KEY_ESCAPE, 0);
            CHECK(!h.mcode.image_lightbox_open);

            /* 4. Clicking the top-right × remove button detaches the image without opening lightbox. */
            cui_push_id(h.ui, "draft-img-0");
            cui_rect rm_r = cui_get_rect(h.ui, cui_make_id(h.ui, "rm"));
            cui_pop_id(h.ui);
            CHECK(rm_r.w >= 16.0f && rm_r.h >= 16.0f);
            if (rm_r.w > 0.0f) {
                click_rect_center(&h, rm_r);
                step_frames(&h, 2);
                CHECK(ct->composer_images.count == 0);
                CHECK(!h.mcode.image_lightbox_open);
                CHECK_STR(mcode_str_cstr(&ct->composer_draft), "explain");
            }

            /* 5. Selecting an image via file picker / drag-drop helper attaches without path text,
             * while selecting a non-image code file still appends @path. */
            bool was_img = false;
            CHECK(mcode_ui_attach_composer_path(&h.mcode, h.ui, ct, desktop_img2, &was_img));
            CHECK(was_img && ct->composer_images.count == 1);
            CHECK_STR(mcode_str_cstr(&ct->composer_draft), "explain");

            char code_file[MCODE_PATH_MAX];
            snprintf(code_file, sizeof code_file, "%s/src/main.c", repo_dir);
            CHECK(mcode_ui_attach_composer_path(&h.mcode, h.ui, ct, code_file, &was_img));
            CHECK(!was_img && strstr(mcode_str_cstr(&ct->composer_draft), "@src/main.c ") != NULL);

            /* 6. @ autocomplete picking an image (assets/logo.png) attaches image and strips @token. */
            mcode_image_list_clear(&ct->composer_images);
            focus_composer_and_type(&h, ct, "@logo");
            CHECK(h.mcode.chat_autocomplete_open);
            press_key(&h, CUI_KEY_ENTER, 0);
            CHECK(!h.mcode.chat_autocomplete_open);
            CHECK_STR(mcode_str_cstr(&ct->composer_draft), "");
            CHECK(ct->composer_images.count == 1 &&
                  strstr(ct->composer_images.items[0], "assets/logo.png") != NULL);

            /* 7. Multi-image paste attaches both images cleanly with no paths in draft. */
            mcode_image_list_clear(&ct->composer_images);
            focus_composer_and_type(&h, ct, "compare");
            const char *two_imgs[] = { desktop_img, desktop_img2 };
            mcode_ui_set_test_clipboard_files(two_imgs, 2);
            press_key(&h, CUI_KEY_V, CUI_MOD_PRIMARY);
            step_frames(&h, 3);
            CHECK_STR(mcode_str_cstr(&ct->composer_draft), "compare");
            CHECK(ct->composer_images.count == 2);
            CHECK_STR(ct->composer_images.items[0], desktop_img);
            CHECK_STR(ct->composer_images.items[1], desktop_img2);
            cui_rect thumb1_r = cui_get_rect(h.ui, cui_make_id(h.ui, "draft-img-1"));
            CHECK(thumb1_r.w > 40.0f && thumb1_r.h > 40.0f);

            /* 8. Rewinding the image turn restores clean prompt + attached image (still no path in draft). */
            int img_turn_idx = ct->turn_count - 1;
            mcode_ui_rewind_turn(&h.mcode, h.ui, ct, img_turn_idx, false);
            step_frames(&h, 2);
            CHECK_STR(mcode_str_cstr(&ct->composer_draft), "explain");
            CHECK(ct->composer_images.count == 1);
            CHECK_STR(ct->composer_images.items[0], desktop_img);
            mcode_image_list_clear(&ct->composer_images);

            /* 9. Plain text paste still works when clipboard has no files. */
            const char *no_files[] = { NULL };
            mcode_ui_set_test_clipboard_files(no_files, 0);
            s_fake_clip_text = "plain pasted text";
            focus_composer_and_type(&h, ct, NULL);
            press_key(&h, CUI_KEY_V, CUI_MOD_PRIMARY);
            CHECK_STR(mcode_str_cstr(&ct->composer_draft), "plain pasted text");
        }
        mcode_ui_set_test_clipboard_files(NULL, -1);
    }

    /* TEST 12: Light Mode editor visual check */
    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
    h.mcode.store.show_terminal_panel = false;
    mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/z_target_needle.c");
    step_frames(&h, 4);
    save_screenshot(&h, "07_light_mode.png");

    /* TEST 13: Unsaved buffer guards, discard confirmation, modal isolation, UAF & >40 image cache */
    {
        /* 13a. Unsaved dirty editor tab prompts on Cmd+W; Escape cancels; Save writes & closes */
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        mcode_ui_close_inspector(&h.mcode);
        mcode_ui_open_file_at_line(&h.mcode, h.ui, repo_dir, "src/z_target_needle.c", 1);
        step_frames(&h, 3);
        type_text(&h, "/* DIRTY_GUARD */ ");
        step_frames(&h, 2);
        CHECK(h.mcode.tab_count == 1 && h.mcode.tabs[0].dirty);

        press_key(&h, CUI_KEY_W, CUI_MOD_PRIMARY);
        step_frames(&h, 3);
        CHECK(h.mcode.unsaved_dialog_open && h.mcode.tab_count == 1 && h.mcode.tabs[0].dirty);
        save_screenshot(&h, "10_unsaved_dialog_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "11_unsaved_dialog_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 2);
        CHECK(!h.mcode.unsaved_dialog_open && h.mcode.tab_count == 1 && h.mcode.tabs[0].dirty);

        /* Re-trigger and save */
        press_key(&h, CUI_KEY_W, CUI_MOD_PRIMARY);
        step_frames(&h, 2);
        CHECK(h.mcode.unsaved_dialog_open);
        mcode_ui_finish_unsaved_action(&h.mcode, h.ui, true);
        step_frames(&h, 2);
        CHECK(!h.mcode.unsaved_dialog_open && h.mcode.tab_count == 0);
        check_file_contains(repo_dir, "src/z_target_needle.c", "DIRTY_GUARD");

        /* Switching thread in the same project preserves dirty open tabs without blocking */
        mcode_ui_open_file_at_line(&h.mcode, h.ui, repo_dir, "src/z_target_needle.c", 1);
        step_frames(&h, 3);
        type_text(&h, "/* UNSAVED_SWITCH */ ");
        step_frames(&h, 2);
        CHECK(h.mcode.tabs[0].dirty);
        mcode_ui_select_thread(&h.mcode, orig_tid);
        step_frames(&h, 2);
        CHECK(!h.mcode.unsaved_dialog_open && strcmp(h.mcode.store.selected_thread_id, orig_tid) == 0 &&
              h.mcode.tab_count == 1 && h.mcode.tabs[0].dirty && h.mcode.active_tab == -1);
        mcode_ui_close_inspector(&h.mcode);
        step_frames(&h, 2);

        /* 13b. Single-file discard confirmation reloads clean file tab & closes stale diff tab */
        mcode_ui_refresh_workspace_git(&h.mcode);
        int z_diff = -1;
        for (int i = 0; i < h.mcode.git_file_count; ++i) {
            if (strcmp(h.mcode.git_files[i].path, "src/z_target_needle.c") == 0) { z_diff = i; break; }
        }
        CHECK(z_diff >= 0);
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/z_target_needle.c");
        if (z_diff >= 0) mcode_ui_open_diff_file(&h.mcode, z_diff);
        step_frames(&h, 2);
        CHECK(h.mcode.tab_count == 2);

        mcode_ui_open_discard_file_dialog(&h.mcode, repo_dir, "src/z_target_needle.c", false);
        step_frames(&h, 3);
        CHECK(h.mcode.discard_dialog_open && mcode_ui_any_modal_open(&h.mcode));
        save_screenshot(&h, "12_discard_file_dialog_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "13_discard_file_dialog_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 2);
        CHECK(!h.mcode.discard_dialog_open);
        check_file_contains(repo_dir, "src/z_target_needle.c", "DIRTY_GUARD");

        mcode_ui_open_discard_file_dialog(&h.mcode, repo_dir, "src/z_target_needle.c", false);
        step_frames(&h, 2);
        mcode_ui_perform_discard(&h.mcode, h.ui);
        step_frames(&h, 2);
        CHECK(!h.mcode.discard_dialog_open);
        /* Diff tab for z_target_needle.c must be closed; clean file tab reloaded without DIRTY_GUARD */
        bool found_z_diff_tab = false, found_z_file_tab = false;
        for (int ti = 0; ti < h.mcode.tab_count; ++ti) {
            if (strcmp(h.mcode.tabs[ti].rel_path, "src/z_target_needle.c") == 0) {
                if (h.mcode.tabs[ti].kind == MCODE_TAB_DIFF) found_z_diff_tab = true;
                if (h.mcode.tabs[ti].kind == MCODE_TAB_FILE) {
                    found_z_file_tab = true;
                    CHECK(h.mcode.tabs[ti].text && strstr(h.mcode.tabs[ti].text, "DIRTY_GUARD") == NULL);
                }
            }
        }
        CHECK(!found_z_diff_tab && found_z_file_tab);

        /* Nested stash drop confirm over Git Tools: Escape closes confirm only */
        mcode_ui_open_git_tools(&h.mcode, h.ui, 1);
        step_frames(&h, 2);
        mcode_ui_open_drop_stash_dialog(&h.mcode, repo_dir, "stash@{0}");
        step_frames(&h, 2);
        CHECK(h.mcode.git_tools_open && h.mcode.discard_dialog_open);
        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 2);
        CHECK(!h.mcode.discard_dialog_open && h.mcode.git_tools_open);
        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 2);
        CHECK(!h.mcode.git_tools_open);

        /* 13c. Image lightbox blocks Cmd+W tab close via mcode_ui_any_modal_open */
        char lb_img[MCODE_PATH_MAX];
        snprintf(lb_img, sizeof lb_img, "%s/assets/logo.png", repo_dir);
        int tabs_before_lb = h.mcode.tab_count;
        CHECK(tabs_before_lb >= 1);
        mcode_ui_open_image_lightbox(&h.mcode, lb_img, "logo.png");
        step_frames(&h, 2);
        CHECK(h.mcode.image_lightbox_open && mcode_ui_any_modal_open(&h.mcode));
        press_key(&h, CUI_KEY_W, CUI_MOD_PRIMARY);
        step_frames(&h, 2);
        CHECK(h.mcode.tab_count == tabs_before_lb);
        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 2);
        CHECK(!h.mcode.image_lightbox_open);

        /* 13d. Closing last diff tab when git_file_count drops to 0 */
        {
            char tmp_repo[MCODE_PATH_MAX], err[256] = "";
            make_temp_dir(tmp_repo, sizeof tmp_repo, "lastdiff");
            CHECK(mcode_git_init_repo(tmp_repo, err, sizeof err));
            const char *gn[] = { "git", "config", "user.name", "Test", NULL };
            const char *gm[] = { "git", "config", "user.email", "t@t", NULL };
            run_git(tmp_repo, gn);
            run_git(tmp_repo, gm);
            CHECK(mcode_file_write(tmp_repo, "only.txt", "v1\n", 3, err, sizeof err));
            CHECK(mcode_git_commit_all(tmp_repo, "init", err, sizeof err));
            mcode_project *p2 = mcode_ui_add_project_and_open(&h.mcode, h.ui, tmp_repo, "LastDiff");
            CHECK(p2 != NULL);
            CHECK(mcode_file_write(tmp_repo, "only.txt", "v2\n", 3, err, sizeof err));
            mcode_ui_refresh_workspace_git(&h.mcode);
            CHECK(h.mcode.git_file_count == 1);
            mcode_ui_open_diff_file(&h.mcode, 0);
            CHECK(h.mcode.tab_count == 1 && h.mcode.tabs[0].kind == MCODE_TAB_DIFF);
            CHECK(mcode_git_discard_file(tmp_repo, "only.txt", false, err, sizeof err));
            mcode_ui_refresh_workspace_git(&h.mcode);
            CHECK(h.mcode.git_file_count == 0 && h.mcode.tab_count == 0);
        }

        /* 13e. Deleting selected thread clears inspector cleanly + fork past capacity (16->32) */
        mcode_ui_select_thread(&h.mcode, orig_tid);
        step_frames(&h, 2);
        h.mcode.store.show_terminal_panel = true;
        h.mcode.store.show_diff_panel = true;
        mcode_project *p0 = mcode_store_find_project(&h.mcode.store,
                                                     mcode_store_selected_thread(&h.mcode.store)->project_id);
        while (h.mcode.store.thread_count < 16 && p0) {
            (void)mcode_store_add_thread(&h.mcode.store, p0, "Pad", APP_AGENT_CLAUDE, "", false, p0->path, "main");
        }
        mcode_ui_fork_thread(&h.mcode, h.ui, orig_tid, -1);
        step_frames(&h, 3);
        CHECK(h.mcode.store.thread_count >= 17);
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "docs/guide.md");
        CHECK(h.mcode.tab_count >= 1);
        char del_tid[MCODE_ID_MAX];
        snprintf(del_tid, sizeof del_tid, "%s", h.mcode.store.selected_thread_id);
        mcode_ui_delete_thread(&h.mcode, h.ui, del_tid);
        step_frames(&h, 2);
        /* Deleting a non-worktree thread in the same project keeps the project's open files */
        CHECK(h.mcode.tab_count >= 1);
        mcode_ui_close_inspector(&h.mcode);

        /* 13f. >MCODE_IMAGE_CACHE_MAX distinct images in a single frame must all retain distinct non-zero textures */
        {
            char many_dir[MCODE_PATH_MAX];
            snprintf(many_dir, sizeof many_dir, "%s/many_imgs", tmp_base);
            make_dir_p(many_dir);
            enum { N_IMGS = MCODE_IMAGE_CACHE_MAX + 5 };
            cui_texture seen[N_IMGS];
            memset(seen, 0, sizeof seen);
            cui_begin_frame(h.ui, 1.0f / 60.0f);
            for (int i = 0; i < N_IMGS; ++i) {
                char ipath[MCODE_PATH_MAX];
                snprintf(ipath, sizeof ipath, "%s/img_%02d.png", many_dir, i);
                write_test_png(ipath, (uint8_t)(i * 5), (uint8_t)(255 - i * 4), 120, 200, 180, 90);
                const mcode_image_cache_entry *e = mcode_ui_image_get(&h.mcode, h.ui, ipath);
                CHECK(e != NULL && e->tex != 0);
                if (e) {
                    seen[i] = e->tex;
                    for (int j = 0; j < i; ++j) {
                        CHECK(seen[j] != e->tex);
                    }
                }
            }
            cui_end_frame(h.ui);
            step_frames(&h, 2);
        }
    }

    /* TEST 14: New thread model + effort + permission defaults persist and apply to new threads */
    {
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        h.mcode.store.show_terminal_panel = false;
        h.mcode.store.show_diff_panel = false;
        mcode_ui_close_inspector(&h.mcode);
        mcode_project *p0 = &h.mcode.store.projects[0];

        /* Open a fresh draft thread via quick new thread */
        mcode_thread *nt1 = mcode_ui_quick_new_thread(&h.mcode, h.ui, p0);
        CHECK(nt1 != NULL && nt1->is_draft);
        step_frames(&h, 3);

        /* Open model picker popover, switch to Codex, pick a model and reasoning effort */
        cui_rect mbtn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "model-btn"));
        CHECK(mbtn_r.w > 20.0f && mbtn_r.h > 20.0f);
        click_rect_center(&h, mbtn_r);
        step_frames(&h, 2);

        cui_rect codex_rail = get_popover_indexed_rect(h.ui, "model-picker-pop", (int)APP_AGENT_CODEX, "prail");
        CHECK(codex_rail.w > 10.0f && codex_rail.h > 10.0f);
        if (codex_rail.w > 0.0f) {
            click_rect_center(&h, codex_rail);
            step_frames(&h, 2);
        }
        nt1 = mcode_store_selected_thread(&h.mcode.store);
        CHECK(nt1 != NULL && nt1->agent == APP_AGENT_CODEX);
        CHECK(h.chrome.settings.mcode.default_agent == APP_AGENT_CODEX);

        /* Pick model row 0 and effort row 2 ("high") */
        int pick_model_idx = (h.mcode.models.count[APP_AGENT_CODEX] > 1) ? 1 : 0;
        const char *want_model = (h.mcode.models.count[APP_AGENT_CODEX] > pick_model_idx)
            ? h.mcode.models.items[APP_AGENT_CODEX][pick_model_idx].id : "";
        cui_rect mrow_r = get_popover_indexed_rect(h.ui, "model-picker-pop", pick_model_idx, "mrow");
        CHECK(mrow_r.w > 20.0f && mrow_r.h > 10.0f);
        if (mrow_r.w > 0.0f) {
            click_rect_center(&h, mrow_r);
            step_frames(&h, 2);
        }
        cui_rect erow_r = get_popover_indexed_rect(h.ui, "model-picker-pop", 2, "erow");
        CHECK(erow_r.w > 20.0f && erow_r.h > 10.0f);
        if (erow_r.w > 0.0f) {
            click_rect_center(&h, erow_r);
            step_frames(&h, 2);
        }
        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 2);

        nt1 = mcode_store_selected_thread(&h.mcode.store);
        CHECK(nt1 != NULL && want_model[0] && strcmp(nt1->model, want_model) == 0);
        CHECK_STR(h.chrome.settings.mcode.default_codex_model, want_model);
        CHECK(nt1 != NULL && nt1->reasoning_effort[0] != '\0');
        char want_effort[32] = "";
        if (nt1) snprintf(want_effort, sizeof want_effort, "%s", nt1->reasoning_effort);
        CHECK_STR(h.chrome.settings.mcode.default_codex_effort, want_effort);

        /* Open permission selector popover, choose Plan then Supervised */
        cui_rect pbtn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "perm-mode-btn"));
        CHECK(pbtn_r.w > 20.0f && pbtn_r.h > 20.0f);
        click_rect_center(&h, pbtn_r);
        step_frames(&h, 2);
        cui_rect plan_row = get_popover_indexed_rect(h.ui, "perm-mode-pop", 0, "pm-row");
        CHECK(plan_row.w > 40.0f && plan_row.h > 20.0f);
        if (plan_row.w > 0.0f) {
            click_rect_center(&h, plan_row);
            step_frames(&h, 2);
        }
        nt1 = mcode_store_selected_thread(&h.mcode.store);
        CHECK(nt1 != NULL && nt1->perm_mode == MCODE_PERM_PLAN && !nt1->auto_approve);
        CHECK(h.chrome.settings.mcode.default_permission_mode == APP_PERM_PLAN &&
              !h.chrome.settings.mcode.auto_approve_permissions);

        click_rect_center(&h, pbtn_r);
        step_frames(&h, 2);
        cui_rect sup_row = get_popover_indexed_rect(h.ui, "perm-mode-pop", 1, "pm-row");
        CHECK(sup_row.w > 40.0f && sup_row.h > 20.0f);
        if (sup_row.w > 0.0f) {
            click_rect_center(&h, sup_row);
            step_frames(&h, 2);
        }
        nt1 = mcode_store_selected_thread(&h.mcode.store);
        CHECK(nt1 != NULL && nt1->perm_mode == MCODE_PERM_SUPERVISED && !nt1->auto_approve);
        CHECK(h.chrome.settings.mcode.default_permission_mode == APP_PERM_SUPERVISED);

        /* Verify persisted settings.json on disk matches */
        app_settings reloaded;
        memset(&reloaded, 0, sizeof reloaded);
        CHECK(app_settings_load(&reloaded, settings_path));
        CHECK(reloaded.mcode.default_agent == APP_AGENT_CODEX);
        CHECK_STR(reloaded.mcode.default_codex_model, want_model);
        CHECK_STR(reloaded.mcode.default_codex_effort, want_effort);
        CHECK(reloaded.mcode.default_permission_mode == APP_PERM_SUPERVISED);
        CHECK(!reloaded.mcode.auto_approve_permissions);

        /* Promote nt1 to non-draft and open a brand-new thread via Cmd+N: must inherit all defaults */
        if (nt1) nt1->is_draft = false;
        step_frames(&h, 2);
        press_key(&h, CUI_KEY_N, CUI_MOD_PRIMARY);
        step_frames(&h, 3);
        mcode_thread *nt2 = mcode_store_selected_thread(&h.mcode.store);
        CHECK(nt2 != NULL && nt2->is_draft);
        if (nt2) {
            CHECK(nt2->agent == APP_AGENT_CODEX);
            CHECK_STR(nt2->model, want_model);
            CHECK_STR(nt2->reasoning_effort, want_effort);
            CHECK(nt2->perm_mode == MCODE_PERM_SUPERVISED && !nt2->auto_approve);
        }

        /* Switching permission to Plan via permission selector also saves and applies to next new thread */
        if (nt2) {
            cui_rect pbtn2_r = cui_get_rect(h.ui, cui_make_id(h.ui, "perm-mode-btn"));
            CHECK(pbtn2_r.w > 20.0f && pbtn2_r.h > 20.0f);
            click_rect_center(&h, pbtn2_r);
            step_frames(&h, 2);
            cui_rect plan2_row = get_popover_indexed_rect(h.ui, "perm-mode-pop", 0, "pm-row");
            CHECK(plan2_row.w > 40.0f && plan2_row.h > 20.0f);
            if (plan2_row.w > 0.0f) {
                click_rect_center(&h, plan2_row);
                step_frames(&h, 2);
            }
            CHECK(nt2->perm_mode == MCODE_PERM_PLAN);
            CHECK(h.chrome.settings.mcode.default_permission_mode == APP_PERM_PLAN);
            nt2->is_draft = false;
            step_frames(&h, 2);
            press_key(&h, CUI_KEY_N, CUI_MOD_PRIMARY);
            step_frames(&h, 3);
            mcode_thread *nt3 = mcode_store_selected_thread(&h.mcode.store);
            CHECK(nt3 != NULL && nt3->is_draft && nt3->perm_mode == MCODE_PERM_PLAN && !nt3->auto_approve);
            if (nt3) {
                CHECK(nt3->agent == APP_AGENT_CODEX);
                CHECK_STR(nt3->model, want_model);
            }
        }

        /* Visual + pixel check: Settings dialog bg adapts to the active app theme */
        h.chrome.settings_open = true;
        h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
        {
            static const app_theme_mode k_checked_themes[] = {
                APP_THEME_DARK,
                APP_THEME_LIGHT,
                APP_THEME_TOKYO_NIGHT,
                APP_THEME_CATPPUCCIN_LATTE,
                APP_THEME_SOLARIZED_LIGHT,
            };
            cui_id dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
            for (size_t ti = 0; ti < sizeof k_checked_themes / sizeof k_checked_themes[0]; ++ti) {
                app_theme_mode tm = k_checked_themes[ti];
                const app_theme_spec *spec = app_theme_spec_get(tm);
                h.chrome.settings.appearance.theme_mode = tm;
                step_frames(&h, 3);
                const cui_draw_data *dd = cui_get_draw_data(h.ui);
                CHECK(dd != NULL);
                if (dd) {
                    cui_sw_render(h.sw, dd, h.pixels, h.width, h.height, h.width * 4, CUI_SW_RGBA);
                }
                cui_push_id_int(h.ui, (int)dlg_id);
                cui_rect sb_r = cui_get_rect(h.ui, cui_make_id(h.ui, "settings-sidebar"));
                cui_pop_id(h.ui);
                CHECK(sb_r.w > 40.0f && sb_r.h > 220.0f);
                if (sb_r.w > 40.0f && sb_r.h > 220.0f) {
                    int sx = (int)(sb_r.x + 20.0f);
                    int sy = (int)(sb_r.y + sb_r.h - 20.0f);
                    CHECK(sx >= 0 && sx < h.width && sy >= 0 && sy < h.height);
                    const uint8_t *px = h.pixels + ((size_t)sy * (size_t)h.width + (size_t)sx) * 4;
                    CHECK(px[0] == spec->background.r &&
                          px[1] == spec->background.g &&
                          px[2] == spec->background.b);
                }
                /* Temporary SURFACE_RAISED override must be restored for child popups/controls */
                cui_color raised = cui_theme_get(h.ui)->colors[CUI_TOKEN_SURFACE_RAISED];
                CHECK(raised.r == spec->surface_raised.r &&
                      raised.g == spec->surface_raised.g &&
                      raised.b == spec->surface_raised.b);
                if (tm == APP_THEME_DARK) {
                    /* Default Agent, Models, and Permissions controls must not appear in Settings -> General */
                    cui_push_id_int(h.ui, (int)dlg_id);
                    cui_rect dm_claude = cui_get_rect(h.ui, cui_make_id(h.ui, "default-claude-model"));
                    cui_rect dm_codex = cui_get_rect(h.ui, cui_make_id(h.ui, "default-codex-model"));
                    cui_rect dm_agy = cui_get_rect(h.ui, cui_make_id(h.ui, "default-agy-model"));
                    cui_rect dp_mode = cui_get_rect(h.ui, cui_make_id(h.ui, "default-perm-mode"));
                    cui_rect da_mode = cui_get_rect(h.ui, cui_make_id(h.ui, "default-agent"));
                    cui_pop_id(h.ui);
                    CHECK(dm_claude.w == 0.0f && dm_claude.h == 0.0f);
                    CHECK(dm_codex.w == 0.0f && dm_codex.h == 0.0f);
                    CHECK(dm_agy.w == 0.0f && dm_agy.h == 0.0f);
                    CHECK(dp_mode.w == 0.0f && dp_mode.h == 0.0f);
                    CHECK(da_mode.w == 0.0f && da_mode.h == 0.0f);
                    save_screenshot(&h, "14_settings_defaults_dark.png");
                }
                if (tm == APP_THEME_LIGHT) save_screenshot(&h, "15_settings_defaults_light.png");
            }

            /* Interactive theme card switch inside Settings -> Appearance updates dialog bg live */
            h.chrome.settings_section = SETTINGS_SECTION_APPEARANCE;
            h.chrome.settings.appearance.theme_mode = APP_THEME_TOKYO_NIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "15b_settings_appearance_tokyo_night.png");

            /* Verify Appearance themes lay out 4 per row at standard window width */
            {
                int theme_count = 0;
                const app_theme_mode *order = app_theme_display_order(&theme_count);
                CHECK(theme_count >= 8);
                cui_rect card_rects[APP_THEME_COUNT];
                cui_push_id_int(h.ui, (int)dlg_id);
                for (int i = 0; i < theme_count && i < APP_THEME_COUNT; ++i) {
                    cui_push_id(h.ui, app_theme_spec_get(order[i])->id);
                    card_rects[i] = cui_get_rect(h.ui, cui_make_id(h.ui, "theme-card"));
                    cui_pop_id(h.ui);
                    CHECK(card_rects[i].w >= 148.0f && card_rects[i].h > 40.0f);
                }
                cui_pop_id(h.ui);
                for (int i = 0; i < theme_count && i < APP_THEME_COUNT; ++i) {
                    int row = i / 4;
                    int col = i % 4;
                    CHECK(fabsf(card_rects[i].w - card_rects[0].w) < 1.0f);
                    if (col > 0) {
                        CHECK(fabsf(card_rects[i].y - card_rects[row * 4].y) < 1.0f);
                        CHECK(card_rects[i].x > card_rects[i - 1].x + card_rects[i - 1].w);
                    }
                    if (row > 0) {
                        CHECK(fabsf(card_rects[i].x - card_rects[col].x) < 1.0f);
                        CHECK(card_rects[i].y > card_rects[(row - 1) * 4].y + card_rects[(row - 1) * 4].h);
                    }
                }
            }

            cui_push_id_int(h.ui, (int)dlg_id);
            cui_push_id(h.ui, app_theme_spec_get(APP_THEME_CATPPUCCIN_LATTE)->id);
            cui_rect latte_r = cui_get_rect(h.ui, cui_make_id(h.ui, "theme-card"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(latte_r.w > 40.0f && latte_r.h > 40.0f);
            if (latte_r.w > 40.0f && latte_r.h > 40.0f) {
                click_rect_center(&h, latte_r);
                step_frames(&h, 3);
                CHECK(h.chrome.settings.appearance.theme_mode == APP_THEME_CATPPUCCIN_LATTE);
                const cui_draw_data *dd = cui_get_draw_data(h.ui);
                if (dd) {
                    cui_sw_render(h.sw, dd, h.pixels, h.width, h.height, h.width * 4, CUI_SW_RGBA);
                }
                cui_push_id_int(h.ui, (int)dlg_id);
                cui_rect sb_r = cui_get_rect(h.ui, cui_make_id(h.ui, "settings-sidebar"));
                cui_pop_id(h.ui);
                if (sb_r.w > 40.0f && sb_r.h > 220.0f) {
                    int sx = (int)(sb_r.x + 20.0f);
                    int sy = (int)(sb_r.y + sb_r.h - 20.0f);
                    const uint8_t *px = h.pixels + ((size_t)sy * (size_t)h.width + (size_t)sx) * 4;
                    const app_theme_spec *latte = app_theme_spec_get(APP_THEME_CATPPUCCIN_LATTE);
                    CHECK(px[0] == latte->background.r &&
                          px[1] == latte->background.g &&
                          px[2] == latte->background.b);
                }
                save_screenshot(&h, "15c_settings_appearance_catppuccin_latte.png");
            }

            /* Interactive Accent color override on Tokyo Night: switch to Tokyo Night, then click Coral */
            bool saved_diff_panel = h.mcode.store.show_diff_panel;
            bool saved_reduced = h.chrome.settings.appearance.reduced_motion;
            h.chrome.settings.appearance.reduced_motion = true;
            h.chrome.appearance_force_motion = true;
            h.chrome.settings.appearance.accent = CUI_ACCENT_NEUTRAL;
            h.chrome.settings.appearance.theme_mode = APP_THEME_TOKYO_NIGHT;
            step_frames(&h, 3);
            cui_color tn_default_acc = cui_theme_get(h.ui)->colors[CUI_TOKEN_ACCENT];
            CHECK(tn_default_acc.r == 0x7a && tn_default_acc.g == 0xa2 && tn_default_acc.b == 0xf7);

            cui_push_id_int(h.ui, (int)dlg_id);
            cui_id sel_id = cui_make_id(h.ui, "accent-color");
            cui_rect acc_sel_r = cui_get_rect(h.ui, sel_id);
            cui_pop_id(h.ui);
            CHECK(acc_sel_r.w > 80.0f && acc_sel_r.h > 20.0f);
            if (acc_sel_r.w > 80.0f && acc_sel_r.h > 20.0f) {
                click_rect_center(&h, acc_sel_r);
                step_frames(&h, 2);
                cui_id pop_id = sel_id ^ 0x5E1Eu;
                cui_push_id_int(h.ui, (int)dlg_id);
                cui_push_id_int(h.ui, (int)pop_id);
                cui_push_id_int(h.ui, (int)CUI_ACCENT_CORAL);
                cui_rect coral_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Coral"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(coral_r.w > 20.0f && coral_r.h > 10.0f);
                if (coral_r.w > 20.0f && coral_r.h > 10.0f) {
                    /* Single click with reduced_motion=true: ACCENT & redraw must update immediately */
                    cui_input_mouse_move(h.ui, coral_r.x + coral_r.w * 0.5f, coral_r.y + coral_r.h * 0.5f);
                    step_frame(&h);
                    cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
                    step_frame(&h);
                    cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
                    step_frame(&h);
                    CHECK(cui_get_accent(h.ui) == CUI_ACCENT_CORAL);
                    CHECK(cui_needs_redraw(h.ui));
                    cui_color a0 = cui_theme_get(h.ui)->colors[CUI_TOKEN_ACCENT];
                    CHECK(a0.r == 0xff && a0.g == 0x93 && a0.b == 0x86);
                }
                step_frames(&h, 2);
                save_screenshot(&h, "15d_settings_tokyo_night_coral.png");

                h.chrome.settings_open = false;
                h.mcode.store.show_diff_panel = true;
                step_frames(&h, 2);
                const cui_draw_data *dd = cui_get_draw_data(h.ui);
                if (dd) cui_sw_render(h.sw, dd, h.pixels, h.width, h.height, h.width * 4, CUI_SW_RGBA);
                cui_rect dis_commit_r = cui_get_rect(h.ui, cui_make_id(h.ui, "###sc-primary-action"));
                if (dis_commit_r.w > 100.0f && dis_commit_r.h > 20.0f) {
                    int cx = (int)(dis_commit_r.x + 8.0f);
                    int cy = (int)(dis_commit_r.y + dis_commit_r.h * 0.5f);
                    const uint8_t *px = h.pixels + ((size_t)cy * (size_t)h.width + (size_t)cx) * 4;
                    CHECK(px[0] > px[2]);
                    CHECK(rect_max_contrast(&h, dis_commit_r) >= 2.5f);
                }
                save_screenshot(&h, "15e_workspace_tokyo_night_coral.png");

                h.mcode.store.show_diff_panel = saved_diff_panel;
                h.chrome.settings_open = true;
                h.chrome.settings.appearance.accent = CUI_ACCENT_BLUE;
            }
            h.chrome.settings.appearance.reduced_motion = saved_reduced;
            h.chrome.appearance_force_motion = true;
            h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
        }
        h.chrome.settings_open = false;
        step_frames(&h, 2);

        mcode_ui_open_new_thread_dialog(&h.mcode, p0);
        CHECK(h.mcode.new_thread_open && h.mcode.new_thread_perm_mode == MCODE_PERM_PLAN &&
              h.mcode.new_thread_agent == (int)APP_AGENT_CODEX);
        CHECK_STR(h.mcode.new_thread_model, want_model);
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 3);
        save_screenshot(&h, "16_new_thread_dialog_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "17_new_thread_dialog_light.png");
        h.mcode.new_thread_open = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Verify unset provider model formats as "Auto" when neither user nor CLI picked one */
        {
            mcode_thread auto_thr;
            memset(&auto_thr, 0, sizeof auto_thr);
            auto_thr.agent = APP_AGENT_AGY;
            char auto_name[64] = "";
            mcode_model_format_display(&h.mcode.models, &auto_thr, &h.chrome.settings,
                                       auto_name, sizeof auto_name, NULL, 0);
            CHECK_STR(auto_name, "Auto");
        }
    }

    /* TEST 15: Busy composer omits Queue/Steer buttons; Enter queues and queue dock allows steering */
    {
        char mock_cli[MCODE_PATH_MAX];
#ifdef _WIN32
        snprintf(mock_cli, sizeof mock_cli, "%s/mock-claude.cmd", tmp_base);
        write_text_file(mock_cli, "@more >nul\r\n");
#else
        snprintf(mock_cli, sizeof mock_cli, "%s/mock-claude.sh", tmp_base);
        write_text_file(mock_cli, "#!/bin/sh\nwhile IFS= read -r _; do :; done\n");
        (void)chmod(mock_cli, 0755);
#endif
        char prev_claude_bin[sizeof h.chrome.settings.mcode.claude_bin];
        snprintf(prev_claude_bin, sizeof prev_claude_bin, "%s", h.chrome.settings.mcode.claude_bin);
        snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin,
                 "%s", mock_cli);
        h.chrome.settings.mcode.busy_submit_mode = APP_BUSY_SUBMIT_QUEUE;
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);

        mcode_project *p0 = mcode_store_find_project(&h.mcode.store, h.mcode.store.selected_project_id);
        mcode_thread *bt = p0 ? mcode_store_add_thread(&h.mcode.store, p0, "Busy composer test",
                                                       APP_AGENT_CLAUDE, "", false, p0->path, "main") : NULL;
        CHECK(bt != NULL);
        if (bt) {
            snprintf(h.mcode.store.selected_thread_id, sizeof h.mcode.store.selected_thread_id, "%s", bt->id);
            h.mcode.store.show_diff_panel = false;
            h.mcode.store.show_terminal_panel = false;
            step_frames(&h, 3);

            /* Idle empty thread has no left dot/glyph; row itself is rendered */
            cui_push_id(h.ui, bt->project_id);
            cui_push_id(h.ui, bt->id);
            cui_rect idle_trow_r = cui_get_rect(h.ui, cui_make_id(h.ui, "trow"));
            cui_rect idle_glyph_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tglyph"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(idle_trow_r.w > 60.0f && idle_trow_r.h >= 20.0f);
            CHECK(idle_glyph_r.w == 0.0f && idle_glyph_r.h == 0.0f);

            /* Idle thread with turns also omits the left dot/glyph */
            bool checked_turns_idle = false;
            for (int ti = 0; ti < h.mcode.store.thread_count; ++ti) {
                const mcode_thread *it = &h.mcode.store.threads[ti];
                if (it->is_draft || it->active_run || it->has_unread ||
                    it->state != MCODE_THREAD_ACTIVE || mcode_thread_last_failed(it) ||
                    mcode_thread_turn_count(it) <= 0) {
                    continue;
                }
                cui_push_id(h.ui, it->project_id);
                cui_push_id(h.ui, it->id);
                cui_rect trow_r = cui_get_rect(h.ui, cui_make_id(h.ui, "trow"));
                cui_rect glyph_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tglyph"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                if (trow_r.w > 60.0f && trow_r.h >= 20.0f) {
                    CHECK(glyph_r.w == 0.0f && glyph_r.h == 0.0f);
                    checked_turns_idle = true;
                    break;
                }
            }
            CHECK(checked_turns_idle);

            mcode_ui_send_prompt_ex(&h.mcode, h.ui, bt, "Investigate build failure", NULL, 0);
            step_frames(&h, 4);
            CHECK(bt->active_run != NULL);

            /* Running thread still renders its active status glyph (spinner) */
            cui_push_id(h.ui, bt->project_id);
            cui_push_id(h.ui, bt->id);
            cui_rect run_glyph_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tglyph"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(run_glyph_r.w >= 13.5f && run_glyph_r.h >= 13.5f);

            /* Busy composer must NOT show Queue or Steer buttons, while keeping Stop button */
            cui_rect qbtn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "cmp-queue-btn"));
            cui_rect sbtn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "cmp-steer-btn"));
            cui_push_id(h.ui, bt->id);
            cui_id comp_id = cui_make_id(h.ui, "thread-composer");
            cui_pop_id(h.ui);
            cui_rect stop_r = cui_get_rect(h.ui, comp_id ^ 0x5E7Du);
            CHECK(qbtn_r.w == 0.0f && qbtn_r.h == 0.0f);
            CHECK(sbtn_r.w == 0.0f && sbtn_r.h == 0.0f);
            CHECK(stop_r.w >= 30.0f && stop_r.h >= 30.0f);

            /* Busy composer placeholder must not dangle into freed stack memory at frame paint */
            for (int mode_pass = 0; mode_pass < 2; ++mode_pass) {
                h.chrome.settings.mcode.busy_submit_mode =
                    (mode_pass == 0) ? APP_BUSY_SUBMIT_QUEUE : APP_BUSY_SUBMIT_STEER;
                cui_begin_frame(h.ui, 1.0f / 60.0f);
                app_chrome_begin_frame(&h.chrome, h.ui);
                mcode_app_frame(&h.mcode, h.ui);
                app_chrome_end_frame(&h.chrome, h.ui);
                scrub_stack_frame(5);
                cui_end_frame(h.ui);

                cui_rect area_r = cui_get_rect(h.ui, (comp_id ^ 0xF1E1Du) ^ 0xED17u);
                CHECK(area_r.w > 200.0f && area_r.h > 10.0f);
                const cui_draw_data *dd = cui_get_draw_data(h.ui);
                float min_x = 1e9f, max_x = -1e9f;
                if (dd) {
                    for (int ci = 0; ci < dd->command_count; ++ci) {
                        const cui_draw_cmd *cmd = &dd->commands[ci];
                        for (uint32_t ii = 0; ii < cmd->index_count; ++ii) {
                            const cui_vertex *v = &dd->vertices[dd->indices[cmd->index_offset + ii]];
                            if ((int)v->mode != CUI_SHADE_TEXT) continue;
                            if (v->x < area_r.x - 2.0f || v->x > area_r.x + area_r.w + 2.0f ||
                                v->y < area_r.y - 2.0f || v->y > area_r.y + area_r.h + 2.0f) {
                                continue;
                            }
                            if (v->x < min_x) min_x = v->x;
                            if (v->x > max_x) max_x = v->x;
                        }
                    }
                }
                CHECK(max_x - min_x > 180.0f);
            }
            h.chrome.settings.mcode.busy_submit_mode = APP_BUSY_SUBMIT_QUEUE;

            /* Typing text while busy still shows no Queue/Steer buttons; Enter queues the message */
            focus_composer_and_type(&h, bt, "Follow-up queued message");
            qbtn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "cmp-queue-btn"));
            sbtn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "cmp-steer-btn"));
            CHECK(qbtn_r.w == 0.0f && qbtn_r.h == 0.0f);
            CHECK(sbtn_r.w == 0.0f && sbtn_r.h == 0.0f);

            press_key(&h, CUI_KEY_ENTER, 0);
            step_frames(&h, 3);
            CHECK_STR(mcode_str_cstr(&bt->composer_draft), "");
            CHECK(bt->queued_count == 1);
            if (bt->queued_count == 1) {
                CHECK_STR(mcode_str_cstr(&bt->queued_msgs[0].text), "Follow-up queued message");
            }
            cui_rect dock_r = cui_get_rect(h.ui, cui_make_id(h.ui, "msg-queue-dock"));
            CHECK(dock_r.w > 100.0f && dock_r.h > 40.0f);

            /* Let any prior test toasts expire so the composer right edge is unobstructed */
            for (int ti = 0; ti < 10; ++ti) {
                cui_begin_frame(h.ui, 1.0f);
                app_chrome_begin_frame(&h.chrome, h.ui);
                mcode_app_frame(&h.mcode, h.ui);
                app_chrome_end_frame(&h.chrome, h.ui);
                cui_end_frame(h.ui);
            }

            /* Usage ring must sit cleanly to the left of Stop with no overlap */
            cui_rect ring_r = cui_get_rect(h.ui, cui_make_id(h.ui, "composer-ctx-ring"));
            stop_r = cui_get_rect(h.ui, comp_id ^ 0x5E7Du);
            CHECK(ring_r.w > 0.0f && ring_r.x + ring_r.w <= stop_r.x);

            /* Visual inspection in dark & light modes */
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            save_screenshot(&h, "18_busy_composer_queued_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "19_busy_composer_queued_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Clicking "Steer now" on the queued item steers the active turn */
            if (bt->queued_count == 1) {
                cui_push_id(h.ui, bt->queued_msgs[0].id);
                cui_rect qrow_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qrow"));
                cui_pop_id(h.ui);
                CHECK(qrow_r.w > 100.0f && qrow_r.h >= 24.0f);
                /* Right-side action buttons: pad_right=8, X(24), gap=2, Pencil(24), gap=2, Steer(24) */
                cui_rect steer_icon_r = {
                    qrow_r.x + qrow_r.w - 8.0f - 24.0f - 2.0f - 24.0f - 2.0f - 24.0f,
                    qrow_r.y, 24.0f, qrow_r.h
                };
                click_rect_center(&h, steer_icon_r);
                step_frames(&h, 3);
                CHECK(bt->queued_count == 0);
                bool found_steer_block = false;
                if (bt->turn_count > 0) {
                    const mcode_turn *last_turn = &bt->turns[bt->turn_count - 1];
                    for (int bi = 0; bi < last_turn->block_count; ++bi) {
                        if (last_turn->blocks[bi].kind == MCODE_BLOCK_STEER &&
                            strcmp(mcode_str_cstr(&last_turn->blocks[bi].text),
                                   "Follow-up queued message") == 0) {
                            found_steer_block = true;
                            break;
                        }
                    }
                }
                CHECK(found_steer_block);
            }

            /* Interactive Settings -> General toggle: Keep-awake while agents run */
            CHECK(!h.chrome.settings.mcode.keep_awake_while_running);
            CHECK(!app_platform_is_keep_awake_active());
            h.chrome.settings_open = true;
            h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
            step_frames(&h, 3);
            {
                cui_id dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
                cui_push_id_int(h.ui, (int)dlg_id);
                cui_rect ka_r = cui_get_rect(
                    h.ui, cui_make_id(h.ui, "Keep-awake while agents run") ^ 0x5D17C002u);
                cui_pop_id(h.ui);
                CHECK(ka_r.w > 100.0f && ka_r.h >= 20.0f);
                if (ka_r.w > 100.0f && ka_r.h >= 20.0f) {
                    click_rect_center(&h, ka_r);
                    step_frames(&h, 2);
                    CHECK(h.chrome.settings.mcode.keep_awake_while_running);
                    CHECK(app_platform_is_keep_awake_active());

                    /* Verify persisted to settings.json */
                    app_settings saved_ka;
                    memset(&saved_ka, 0, sizeof saved_ka);
                    CHECK(app_settings_load(&saved_ka, settings_path));
                    CHECK(saved_ka.mcode.keep_awake_while_running);

                    /* Toggling off while agent is running releases keep-awake immediately */
                    click_rect_center(&h, ka_r);
                    step_frames(&h, 2);
                    CHECK(!h.chrome.settings.mcode.keep_awake_while_running);
                    CHECK(!app_platform_is_keep_awake_active());

                    /* Toggle back on so we can verify stopping the agent releases keep-awake */
                    click_rect_center(&h, ka_r);
                    step_frames(&h, 2);
                    CHECK(h.chrome.settings.mcode.keep_awake_while_running);
                    CHECK(app_platform_is_keep_awake_active());
                }
            }
            h.chrome.settings_open = false;
            step_frames(&h, 2);

            if (bt->active_run) {
                mcode_agent_destroy(bt->active_run);
                bt->active_run = NULL;
            }
            step_frames(&h, 2);
            CHECK(h.chrome.settings.mcode.keep_awake_while_running);
            CHECK(!app_platform_is_keep_awake_active());
            h.chrome.settings.mcode.keep_awake_while_running = false;
            (void)app_settings_save(&h.chrome.settings, settings_path);
        }
        snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin,
                 "%s", prev_claude_bin);
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);
        step_frames(&h, 2);
    }

    /* Interactive SQLite pagination ("Load more") + FTS5 sidebar search test */
    {
        mcode_project *p0 = h.mcode.store.project_count > 0 ? &h.mcode.store.projects[0] : NULL;
        CHECK(p0 != NULL);
        if (p0) {
            char proj_id[MCODE_ID_MAX];
            snprintf(proj_id, sizeof proj_id, "%s", p0->id);
            char archive_tid[MCODE_ID_MAX] = "";
            /* Add enough threads to exceed MCODE_THREADS_PAGE_SIZE (50) */
            for (int i = 0; i < 62; ++i) {
                char title[64];
                snprintf(title, sizeof title, "Paged Thread %02d", i);
                mcode_project *cur_p = mcode_store_find_project(&h.mcode.store, proj_id);
                mcode_thread *pt = mcode_store_add_thread(&h.mcode.store, cur_p, title,
                                                          APP_AGENT_CLAUDE, "", false,
                                                          cur_p->path, "main");
                if (pt && i == 0) {
                    snprintf(archive_tid, sizeof archive_tid, "%s", pt->id);
                    mcode_turn *tr = mcode_thread_add_turn(pt, "Searchable FTS5_ARCHIVE_NEEDLE_99 prompt");
                    mcode_block *b = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
                    mcode_str_set(&b->text, "Archive assistant reply body");
                }
            }
            /* Save to SQLite and reload so only page 1 (50) is in memory */
            CHECK(mcode_store_save(&h.mcode.store, h.mcode.state_path));
            CHECK(mcode_store_load(&h.mcode.store, h.mcode.state_path));
            int rem_before = mcode_store_project_unloaded_open_count(&h.mcode.store, proj_id);
            CHECK(rem_before >= 12);
            CHECK(mcode_store_find_thread(&h.mcode.store, archive_tid) == NULL);

            h.mcode.store.show_sidebar = true;
            mcode_project *cur_p = mcode_store_find_project(&h.mcode.store, proj_id);
            if (cur_p) cur_p->collapsed = false;
            step_frames(&h, 3);

            /* Project starts collapsed to its last 3 threads with a "Show more" toggle */
            cui_push_id(h.ui, proj_id);
            cui_rect sm_r = cui_get_rect(h.ui, cui_make_id(h.ui, "show-more-proj"));
            cui_pop_id(h.ui);
            CHECK(sm_r.w > 60.0f && sm_r.h >= 20.0f);
            click_rect_center(&h, sm_r);
            step_frames(&h, 3);

            /* Scroll sidebar to bottom so the "Load more" row is visible & clickable */
            cui_rect sb_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sidebar-threads"));
            CHECK(sb_r.w > 100.0f && sb_r.h > 200.0f);
            for (int sc = 0; sc < 20; ++sc) {
                cui_input_mouse_move(h.ui, sb_r.x + sb_r.w * 0.5f, sb_r.y + sb_r.h * 0.5f);
                cui_input_scroll(h.ui, 0.0f, -240.0f);
                step_frames(&h, 1);
            }
            step_frames(&h, 2);

            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            save_screenshot(&h, "20_sidebar_pagination_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            save_screenshot(&h, "21_sidebar_pagination_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Click the "Load more" row for this project */
            cui_push_id(h.ui, proj_id);
            cui_rect lm_r = cui_get_rect(h.ui, cui_make_id(h.ui, "load-more-proj"));
            cui_pop_id(h.ui);
            CHECK(lm_r.w > 60.0f && lm_r.h >= 20.0f);
            int before_cnt = h.mcode.store.thread_count;
            click_rect_center(&h, lm_r);
            step_frames(&h, 3);
            CHECK(h.mcode.store.thread_count > before_cnt);
            CHECK(mcode_store_project_unloaded_open_count(&h.mcode.store, proj_id) < rem_before);

            /* Reload again so archive_tid is unloaded, then find it via FTS5 sidebar filter */
            CHECK(mcode_store_load(&h.mcode.store, h.mcode.state_path));
            CHECK(mcode_store_find_thread(&h.mcode.store, archive_tid) == NULL);
            snprintf(h.mcode.thread_search, sizeof h.mcode.thread_search, "FTS5_ARCHIVE_NEEDLE_99");
            step_frames(&h, 3);
            mcode_thread *found = mcode_store_find_thread(&h.mcode.store, archive_tid);
            CHECK(found != NULL && !found->turns_loaded);
            CHECK(h.mcode.thread_search_hit_count == 1 &&
                  strcmp(h.mcode.thread_search_hits[0], archive_tid) == 0);
            /* Selecting the FTS5 match lazily hydrates its turns */
            mcode_ui_select_thread(&h.mcode, archive_tid);
            step_frames(&h, 2);
            found = mcode_store_find_thread(&h.mcode.store, archive_tid);
            CHECK(found != NULL && found->turns_loaded && found->turn_count == 1);
            CHECK(strstr(mcode_str_cstr(&found->turns[0].prompt), "FTS5_ARCHIVE_NEEDLE_99") != NULL);
            h.mcode.thread_search[0] = '\0';
            step_frames(&h, 2);
        }
    }

    /* TEST 16: Chat file context menu on markdown file links and inline image cards */
    {
        char outside_file[MCODE_PATH_MAX];
        snprintf(outside_file, sizeof outside_file, "%s/outside_note.txt", tmp_base);
        write_text_file(outside_file, "line 1\nline 2 external note\nline 3\n");

        char repo_file_abs[MCODE_PATH_MAX];
        snprintf(repo_file_abs, sizeof repo_file_abs, "%s/src/z_target_needle.c", repo_dir);
        write_text_file(repo_file_abs,
                        "int z_target_needle(int x) {\n"
                        "    return x + 99; /* CHAT_CTX_MOD */\n"
                        "}\n");

        mcode_project *p0 = mcode_store_find_project_by_path(&h.mcode.store, repo_dir);
        CHECK(p0 != NULL);
        mcode_thread *ct = p0 ? mcode_store_add_thread(&h.mcode.store, p0, "Chat file context menu",
                                                       APP_AGENT_CLAUDE, "", false, p0->path, "main") : NULL;
        CHECK(ct != NULL);
        if (ct) {
            ct->is_draft = false;
            mcode_turn *tr = mcode_thread_add_turn(ct, "Show project files and image");
            CHECK(tr != NULL);
            if (tr) {
                tr->running = false;

                /* Block 0: modified workspace file link with #L2-L4 */
                mcode_block *b0 = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
                char md0[MCODE_PATH_MAX + 128];
                snprintf(md0, sizeof md0, "[src/z_target_needle.c](file://%s#L2-L4)", repo_file_abs);
                if (b0) mcode_str_set(&b0->text, md0);

                /* Block 1: inline image preview card */
                mcode_block *b1 = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
                if (b1) mcode_str_set(&b1->text, "![Logo preview](assets/logo.png)");

                /* Block 2: external file outside workspace with :2 suffix */
                mcode_block *b2 = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
                char md2[MCODE_PATH_MAX + 128];
                snprintf(md2, sizeof md2, "[outside_note.txt](%s:2)", outside_file);
                if (b2) mcode_str_set(&b2->text, md2);

                /* Block 3: remote web URL (must NOT open local file context menu) */
                mcode_block *b3 = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
                if (b3) mcode_str_set(&b3->text, "[Example Docs](https://example.com/docs)");
            }

            mcode_ui_select_thread(&h.mcode, ct->id);
            h.mcode.active_tab = -1;
            h.mcode.store.show_diff_panel = false;
            h.mcode.store.show_terminal_panel = false;
            mcode_ui_refresh_workspace_git(&h.mcode);
            step_frames(&h, 6);

            /* Helper macro to refresh transcript block rects after layout shifts */
            cui_rect md0_r, img_r, md2_r, md3_r;
#define REFRESH_CHAT_CTX_RECTS() do { \
                cui_push_id(h.ui, "thread-transcript"); \
                cui_push_id(h.ui, ct->id); \
                cui_push_id_int(h.ui, 0); \
                md0_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0")); \
                img_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-1-img-0")); \
                md2_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-2")); \
                md3_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-3")); \
                cui_pop_id(h.ui); \
                cui_pop_id(h.ui); \
                cui_pop_id(h.ui); \
            } while (0)

            REFRESH_CHAT_CTX_RECTS();
            CHECK(md0_r.w > 40.0f && md0_r.h > 10.0f);
            CHECK(img_r.w > 40.0f && img_r.h > 40.0f);
            CHECK(md2_r.w > 40.0f && md2_r.h > 10.0f);
            CHECK(md3_r.w > 40.0f && md3_r.h > 10.0f);

            /* 16a. Right-click workspace markdown file link -> opens MCODE_FILE_CTX_CHAT */
            right_click_point(&h, md0_r.x + 24.0f, md0_r.y + md0_r.h * 0.5f);
            CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_CHAT);
            CHECK(!h.mcode.file_ctx_is_dir && !h.mcode.file_ctx_is_image);
            CHECK(h.mcode.file_ctx_line == 2);
            CHECK_STR(h.mcode.file_ctx_rel_path, "src/z_target_needle.c");

            cui_rect ctx_open_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-open"));
            cui_rect ctx_diff_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-diff"));
            cui_rect ctx_reveal_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-reveal"));
            cui_rect ctx_ext_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-ext"));
            cui_rect ctx_copy_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-copy-path"));
            cui_rect ctx_copy_rel_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-copy-rel"));
            CHECK(ctx_open_r.w > 100.0f && ctx_open_r.h > 16.0f);
            CHECK(ctx_diff_r.w > 100.0f && ctx_diff_r.h > 16.0f);
            CHECK(ctx_reveal_r.w > 100.0f && ctx_reveal_r.h > 16.0f);
            CHECK(ctx_ext_r.w > 100.0f && ctx_ext_r.h > 16.0f);
            CHECK(ctx_copy_r.w > 100.0f && ctx_copy_r.h > 16.0f);
            CHECK(ctx_copy_rel_r.w > 100.0f && ctx_copy_rel_r.h > 16.0f);

            /* Visual inspection of workspace chat file context menu (dark & light) */
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            save_screenshot(&h, "22_chat_file_ctx_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            save_screenshot(&h, "23_chat_file_ctx_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* 16b. Copy Path copies full path and closes menu */
            s_fake_clip_set_buf[0] = '\0';
            click_rect_center(&h, ctx_copy_r);
            CHECK(!h.mcode.file_ctx_open);
            CHECK(strstr(s_fake_clip_set_buf, "src/z_target_needle.c") != NULL &&
                  strcmp(s_fake_clip_set_buf, "src/z_target_needle.c") != 0);

            /* 16c. Re-open and test Copy Relative Path */
            REFRESH_CHAT_CTX_RECTS();
            right_click_point(&h, md0_r.x + 24.0f, md0_r.y + md0_r.h * 0.5f);
            CHECK(h.mcode.file_ctx_open);
            ctx_copy_rel_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-copy-rel"));
            s_fake_clip_set_buf[0] = '\0';
            click_rect_center(&h, ctx_copy_rel_r);
            CHECK(!h.mcode.file_ctx_open);
            CHECK_STR(s_fake_clip_set_buf, "src/z_target_needle.c");

            /* 16d. Escape closes context menu without closing Find in Chat bar */
            h.mcode.chat_find_open = true;
            step_frames(&h, 2);
            REFRESH_CHAT_CTX_RECTS();
            right_click_point(&h, md0_r.x + 24.0f, md0_r.y + md0_r.h * 0.5f);
            CHECK(h.mcode.file_ctx_open);
            press_key(&h, CUI_KEY_ESCAPE, 0);
            CHECK(!h.mcode.file_ctx_open);
            CHECK(h.mcode.chat_find_open);
            h.mcode.chat_find_open = false;
            step_frames(&h, 2);

            /* 16e. Open / Edit from context menu opens the file tab inside Mcode */
            REFRESH_CHAT_CTX_RECTS();
            right_click_point(&h, md0_r.x + 24.0f, md0_r.y + md0_r.h * 0.5f);
            CHECK(h.mcode.file_ctx_open);
            ctx_open_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-open"));
            click_rect_center(&h, ctx_open_r);
            CHECK(!h.mcode.file_ctx_open);
            CHECK(h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count);
            if (h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count) {
                CHECK(h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_FILE);
                CHECK_STR(h.mcode.tabs[h.mcode.active_tab].rel_path, "src/z_target_needle.c");
            }
            h.mcode.active_tab = -1;
            step_frames(&h, 3);

            /* 16f. View Diff from context menu opens the diff tab */
            REFRESH_CHAT_CTX_RECTS();
            right_click_point(&h, md0_r.x + 24.0f, md0_r.y + md0_r.h * 0.5f);
            CHECK(h.mcode.file_ctx_open);
            ctx_diff_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-diff"));
            click_rect_center(&h, ctx_diff_r);
            CHECK(!h.mcode.file_ctx_open);
            CHECK(h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count);
            if (h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count) {
                CHECK(h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_DIFF);
                CHECK_STR(h.mcode.tabs[h.mcode.active_tab].rel_path, "src/z_target_needle.c");
            }
            h.mcode.active_tab = -1;
            step_frames(&h, 3);

            /* 16g. Right-click inline image card -> Preview Image, outside click does not click-through */
            REFRESH_CHAT_CTX_RECTS();
            right_click_point(&h, img_r.x + img_r.w * 0.5f, img_r.y + img_r.h * 0.5f);
            CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_CHAT);
            CHECK(h.mcode.file_ctx_is_image && !h.mcode.file_ctx_is_dir);
            CHECK_STR(h.mcode.file_ctx_rel_path, "assets/logo.png");
            cui_rect ctx_prev_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-preview"));
            CHECK(ctx_prev_r.w > 100.0f && ctx_prev_r.h > 16.0f);

            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            save_screenshot(&h, "24_chat_img_ctx_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            save_screenshot(&h, "25_chat_img_ctx_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Left-clicking the image card outside the menu dismisses menu WITHOUT opening lightbox */
            cui_rect menu_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
            float safe_x = img_r.x + 8.0f;
            float safe_y = img_r.y + 8.0f;
            if (safe_x >= menu_r.x && safe_x <= menu_r.x + menu_r.w &&
                safe_y >= menu_r.y && safe_y <= menu_r.y + menu_r.h) {
                safe_x = img_r.x + img_r.w - 8.0f;
                safe_y = img_r.y + 8.0f;
            }
            cui_input_mouse_move(h.ui, safe_x, safe_y);
            step_frame(&h);
            cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
            step_frame(&h);
            cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
            step_frames(&h, 2);
            CHECK(!h.mcode.file_ctx_open);
            CHECK(!h.mcode.image_lightbox_open);

            /* Re-open image context menu and click Preview Image -> opens lightbox without bottom hint/footer */
            right_click_point(&h, img_r.x + img_r.w * 0.5f, img_r.y + img_r.h * 0.5f);
            CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_is_image);
            ctx_prev_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-preview"));
            click_rect_center(&h, ctx_prev_r);
            CHECK(!h.mcode.file_ctx_open);
            CHECK(h.mcode.image_lightbox_open);
            step_frames(&h, 12);
            {
                cui_push_id(h.ui, "image-lightbox-modal");
                cui_id dlg_id = cui_make_id(h.ui, "###image-lightbox") ^ 0xD1A106u;
                cui_rect panel_r = cui_get_rect(h.ui, dlg_id ^ 0x9A4Eu);
                cui_push_id_int(h.ui, (int)dlg_id);
                cui_rect close_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Close"));
                cui_rect open_ext_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Open Externally"));
                cui_push_id(h.ui, h.mcode.image_lightbox_path);
                cui_rect viewer_r = cui_get_rect(h.ui, cui_make_id(h.ui, "img-lightbox-viewer"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(panel_r.w > 300.0f && viewer_r.w > 300.0f && viewer_r.h >= 220.0f);
                CHECK(close_btn_r.w == 0.0f && open_ext_r.w == 0.0f);
                /* Compact single-line top header (~64px), no bottom hint/footer (~24px),
                 * and viewer matches the 96x96 image's 1:1 aspect ratio without letterbox bars. */
                float top_area = viewer_r.y - panel_r.y;
                float bottom_margin = (panel_r.y + panel_r.h) - (viewer_r.y + viewer_r.h);
                CHECK(top_area >= 56.0f && top_area <= 68.0f);
                CHECK(bottom_margin >= 20.0f && bottom_margin <= 30.0f);
                CHECK(fabsf(viewer_r.w - viewer_r.h) <= 2.0f);
            }
            save_screenshot(&h, "26_image_lightbox_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 4);
            save_screenshot(&h, "27_image_lightbox_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            /* Clicking outside the dialog panel dismisses the lightbox */
            cui_rect scrim_click = { 8.0f, 8.0f, 8.0f, 8.0f };
            click_rect_center(&h, scrim_click);
            step_frames(&h, 4);
            CHECK(!h.mcode.image_lightbox_open);

            /* Landscape image (220x138 ~= 1.594:1) trims viewer height to match aspect ratio */
            {
                char wide_img[MCODE_PATH_MAX];
                snprintf(wide_img, sizeof wide_img, "%s/assets/wide.png", repo_dir);
                enum { WW = 220, WH = 138 };
                uint8_t *wrgba = malloc((size_t)WW * WH * 4);
                CHECK(wrgba != NULL);
                if (wrgba) {
                    for (int y = 0; y < WH; ++y) {
                        for (int x = 0; x < WW; ++x) {
                            uint8_t *p = wrgba + (y * WW + x) * 4;
                            p[0] = (uint8_t)(40 + (x * 160) / WW);
                            p[1] = (uint8_t)(120 + (y * 100) / WH);
                            p[2] = (uint8_t)(220 - (y * 120) / WH);
                            p[3] = 255;
                        }
                    }
                    CHECK(cui_write_png(wide_img, wrgba, WW, WH, WW * 4));
                    free(wrgba);
                }
                mcode_ui_open_image_lightbox(&h.mcode, wide_img, "wide.png");
                /* Frame 1: dialog opens immediately at full size/opacity and the image fills
                 * edge-to-edge on the very first frame (no entrance or first-open zoom animation). */
                step_frame(&h);
                cui_push_id(h.ui, "image-lightbox-modal");
                cui_id dlg_id = cui_make_id(h.ui, "###image-lightbox") ^ 0xD1A106u;
                cui_push_id_int(h.ui, (int)dlg_id);
                cui_push_id(h.ui, h.mcode.image_lightbox_path);
                cui_rect wide_vr = cui_get_rect(h.ui, cui_make_id(h.ui, "img-lightbox-viewer"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(wide_vr.w > 800.0f && wide_vr.h > 500.0f && wide_vr.h < 600.0f);
                CHECK(fabsf((wide_vr.w / wide_vr.h) - ((float)WW / (float)WH)) < 0.02f);
                {
                    const cui_draw_data *dd = cui_get_draw_data(h.ui);
                    CHECK(dd != NULL);
                    if (dd) {
                        cui_sw_render(h.sw, dd, h.pixels, h.width, h.height, h.width * 4, CUI_SW_RGBA);
                        int sx = (int)(wide_vr.x + 12.0f);
                        int sy = (int)(wide_vr.y + wide_vr.h * 0.5f);
                        CHECK(sx >= 0 && sx < h.width && sy >= 0 && sy < h.height);
                        const uint8_t *px = h.pixels + ((size_t)sy * (size_t)h.width + (size_t)sx) * 4;
                        /* Expected cyan-green gradient pixel (~42, 170, 160), not dark background */
                        CHECK(px[1] > 130 && px[2] > 120);
                    }
                }
                step_frames(&h, 2);
                CHECK(h.mcode.image_lightbox_snap_frames == 0);
                save_screenshot(&h, "28_image_lightbox_wide_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 4);
                save_screenshot(&h, "29_image_lightbox_wide_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                press_key(&h, CUI_KEY_ESCAPE, 0);
                step_frames(&h, 4);
                CHECK(!h.mcode.image_lightbox_open);
            }

            /* 16h. External file link (outside workspace): no Copy Relative Path, Open / Edit works */
            REFRESH_CHAT_CTX_RECTS();
            right_click_point(&h, md2_r.x + 24.0f, md2_r.y + md2_r.h * 0.5f);
            CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_CHAT);
            CHECK(h.mcode.file_ctx_line == 2);
            CHECK_STR(h.mcode.file_ctx_rel_path, "");
            ctx_open_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-open"));
            ctx_copy_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-copy-path"));
            menu_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
            CHECK(ctx_open_r.w > 100.0f);
            /* Copy Path must be the last item (no Copy Relative Path below it) */
            CHECK(ctx_copy_r.w > 100.0f &&
                  (menu_r.y + menu_r.h) - (ctx_copy_r.y + ctx_copy_r.h) < 10.0f);
            click_rect_center(&h, ctx_open_r);
            CHECK(!h.mcode.file_ctx_open);
            CHECK(h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count);
            if (h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count) {
                CHECK(h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_FILE);
                CHECK_STR(h.mcode.tabs[h.mcode.active_tab].rel_path, "outside_note.txt");
            }
            h.mcode.active_tab = -1;
            step_frames(&h, 3);

            /* 16i. Remote web URL link does NOT open local file context menu */
            REFRESH_CHAT_CTX_RECTS();
            right_click_point(&h, md3_r.x + 24.0f, md3_r.y + md3_r.h * 0.5f);
            CHECK(!h.mcode.file_ctx_open);
#undef REFRESH_CHAT_CTX_RECTS

            /* 16j. Left-clicking code file links opens them inside Mcode and navigates to the line */
            {
                char go_file[MCODE_PATH_MAX];
                char go_dir[MCODE_PATH_MAX];
                snprintf(go_dir, sizeof go_dir, "%s/internal/backup", repo_dir);
                char mk_err[256] = "";
                CHECK(mcode_dir_create(repo_dir, "internal", mk_err, sizeof mk_err));
                CHECK(mcode_dir_create(repo_dir, "internal/backup", mk_err, sizeof mk_err));
                snprintf(go_file, sizeof go_file, "%s/service.go", go_dir);
                FILE *gf = fopen(go_file, "wb");
                CHECK(gf != NULL);
                if (gf) {
                    fprintf(gf, "package backup\n\n");
                    for (int ln = 3; ln <= 220; ++ln) {
                        if (ln == 42) {
                            fprintf(gf, "func earlierTarget() int { return 42 } // line 42\n");
                        } else if (ln == 125) {
                            fprintf(gf, "func backupMissingDir() error { return nil } // TARGET_LINE_125\n");
                        } else {
                            fprintf(gf, "var backupLine%d = %d\n", ln, ln);
                        }
                    }
                    fclose(gf);
                }

                mcode_ui_close_inspector(&h.mcode);
                mcode_thread *lt = mcode_store_add_thread(&h.mcode.store, p0, "Chat file link nav",
                                                          APP_AGENT_CLAUDE, "", false, p0->path, "main");
                CHECK(lt != NULL);
                if (lt) {
                    lt->is_draft = false;
                    mcode_turn *ltr = mcode_thread_add_turn(lt, "Inspect backup warning");
                    CHECK(ltr != NULL);
                    if (ltr) {
                        ltr->running = false;
                        mcode_block *lb0 = mcode_turn_add_block(ltr, MCODE_BLOCK_TEXT);
                        if (lb0) {
                            mcode_str_set(&lb0->text,
                                          "[Code](internal/backup/service.go#L125)");
                        }
                        mcode_block *lb1 = mcode_turn_add_block(ltr, MCODE_BLOCK_TEXT);
                        if (lb1) {
                            mcode_str_set(&lb1->text,
                                          "[Earlier](internal/backup/service.go:42:5)");
                        }
                        mcode_block *lb2 = mcode_turn_add_block(ltr, MCODE_BLOCK_TEXT);
                        char lmd2[MCODE_PATH_MAX + 128];
                        snprintf(lmd2, sizeof lmd2, "[Outside](%s:2)", outside_file);
                        if (lb2) mcode_str_set(&lb2->text, lmd2);

                        mcode_block *lb3 = mcode_turn_add_block(ltr, MCODE_BLOCK_TEXT);
                        char lmd3[MCODE_PATH_MAX + 128];
                        snprintf(lmd3, sizeof lmd3, "[Needle](file://%s#L2-L4)", repo_file_abs);
                        if (lb3) mcode_str_set(&lb3->text, lmd3);
                    }

                    mcode_ui_select_thread(&h.mcode, lt->id);
                    h.mcode.active_tab = -1;
                    step_frames(&h, 6);

                    cui_rect l0_r, l1_r, l2_r, l3_r;
#define REFRESH_CHAT_NAV_RECTS() do { \
                        cui_push_id(h.ui, "thread-transcript"); \
                        cui_push_id(h.ui, lt->id); \
                        cui_push_id_int(h.ui, 0); \
                        l0_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0")); \
                        l1_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-1")); \
                        l2_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-2")); \
                        l3_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-3")); \
                        cui_pop_id(h.ui); \
                        cui_pop_id(h.ui); \
                        cui_pop_id(h.ui); \
                    } while (0)

                    REFRESH_CHAT_NAV_RECTS();
                    CHECK(l0_r.w > 20.0f && l0_r.h > 10.0f);

                    /* Left-click relative link with #L125 -> opens in Mcode at line 125 */
                    click_rect_center(&h, (cui_rect){ l0_r.x + 12.0f, l0_r.y + l0_r.h * 0.5f, 4.0f, 4.0f });
                    step_frames(&h, 4);
                    CHECK(h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count);
                    if (h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count) {
                        const mcode_inspector_tab *tb = &h.mcode.tabs[h.mcode.active_tab];
                        CHECK(tb->kind == MCODE_TAB_FILE);
                        CHECK_STR(tb->rel_path, "internal/backup/service.go");
                        CHECK(tb->pending_goto_line == 0);
                        CHECK(tb->editor_line == 125);
                    }
                    int tabs_after_first = h.mcode.tab_count;

                    /* Visual inspection of opened file scrolled to line 125 (dark & light) */
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);
                    save_screenshot(&h, "108_chat_link_goto_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 2);
                    save_screenshot(&h, "109_chat_link_goto_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);

                    /* Left-click :42:5 link to same file -> reuses tab and navigates to line 42 */
                    h.mcode.active_tab = -1;
                    step_frames(&h, 3);
                    REFRESH_CHAT_NAV_RECTS();
                    click_rect_center(&h, (cui_rect){ l1_r.x + 12.0f, l1_r.y + l1_r.h * 0.5f, 4.0f, 4.0f });
                    step_frames(&h, 4);
                    CHECK(h.mcode.tab_count == tabs_after_first);
                    CHECK(h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count);
                    if (h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count) {
                        const mcode_inspector_tab *tb = &h.mcode.tabs[h.mcode.active_tab];
                        CHECK_STR(tb->rel_path, "internal/backup/service.go");
                        CHECK(tb->pending_goto_line == 0);
                        CHECK(tb->editor_line == 42);
                    }

                    /* Left-click outside-workspace file link with :2 -> opens in Mcode at line 2 */
                    h.mcode.active_tab = -1;
                    step_frames(&h, 3);
                    REFRESH_CHAT_NAV_RECTS();
                    click_rect_center(&h, (cui_rect){ l2_r.x + 12.0f, l2_r.y + l2_r.h * 0.5f, 4.0f, 4.0f });
                    step_frames(&h, 4);
                    CHECK(h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count);
                    if (h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count) {
                        const mcode_inspector_tab *tb = &h.mcode.tabs[h.mcode.active_tab];
                        CHECK(tb->kind == MCODE_TAB_FILE);
                        CHECK_STR(tb->rel_path, "outside_note.txt");
                        CHECK(tb->pending_goto_line == 0);
                        CHECK(tb->editor_line == 2);
                    }

                    /* Left-click file:// URI link with #L2-L4 -> opens workspace file at line 2 */
                    h.mcode.active_tab = -1;
                    step_frames(&h, 3);
                    REFRESH_CHAT_NAV_RECTS();
                    click_rect_center(&h, (cui_rect){ l3_r.x + 12.0f, l3_r.y + l3_r.h * 0.5f, 4.0f, 4.0f });
                    step_frames(&h, 4);
                    CHECK(h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count);
                    if (h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count) {
                        const mcode_inspector_tab *tb = &h.mcode.tabs[h.mcode.active_tab];
                        CHECK(tb->kind == MCODE_TAB_FILE);
                        CHECK_STR(tb->rel_path, "src/z_target_needle.c");
                        CHECK(tb->pending_goto_line == 0);
                        CHECK(tb->editor_line == 2);
                    }
#undef REFRESH_CHAT_NAV_RECTS
                }
            }
        }
    }

    /* TEST 17: Open file tab external-change auto-reload & dirty conflict protection */
    {
        char err[256] = "";
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        mcode_ui_close_inspector(&h.mcode);
        CHECK(mcode_file_write(repo_dir, "src/sync_guard.c", "int v = 1;\n", 11, err, sizeof err));
        mcode_ui_open_file_at_line(&h.mcode, h.ui, repo_dir, "src/sync_guard.c", 1);
        step_frames(&h, 3);
        CHECK(h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count);
        int gen0 = h.mcode.tabs[h.mcode.active_tab].reload_gen;

        /* 17a. Unchanged file on sync does NOT reload (preserves editor state/reload_gen) */
        mcode_ui_sync_open_file_tabs(&h.mcode, repo_dir);
        CHECK(h.mcode.tabs[h.mcode.active_tab].reload_gen == gen0);
        CHECK(!h.mcode.tabs[h.mcode.active_tab].disk_changed);

        /* 17b. External edit to a clean tab auto-reloads on sync (including equal-length edit) */
        CHECK(mcode_file_write(repo_dir, "src/sync_guard.c", "int v = 2;\n", 11, err, sizeof err));
        mcode_ui_sync_open_file_tabs(&h.mcode, repo_dir);
        step_frames(&h, 2);
        CHECK(h.mcode.tabs[h.mcode.active_tab].reload_gen > gen0);
        CHECK(!h.mcode.tabs[h.mcode.active_tab].dirty);
        CHECK(!h.mcode.tabs[h.mcode.active_tab].disk_changed);
        CHECK_STR(h.mcode.tabs[h.mcode.active_tab].text, "int v = 2;\n");

        /* 17c. External edit to a dirty tab blocks non-forced Cmd+S and displays conflict banner */
        snprintf(h.mcode.tabs[h.mcode.active_tab].text,
                 h.mcode.tabs[h.mcode.active_tab].buf_cap, "int v = 99; /* user */\n");
        h.mcode.tabs[h.mcode.active_tab].dirty = true;
        CHECK(mcode_file_write(repo_dir, "src/sync_guard.c", "int v = 3; /* agent */\n", 23, err, sizeof err));
        CHECK(!mcode_ui_save_inspector_tab(&h.mcode, h.ui, h.mcode.active_tab));
        CHECK(h.mcode.tabs[h.mcode.active_tab].dirty);
        CHECK(h.mcode.tabs[h.mcode.active_tab].disk_changed);
        check_file_contains(repo_dir, "src/sync_guard.c", "/* agent */");

        step_frames(&h, 4);
        save_screenshot(&h, "30_file_disk_conflict_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 4);
        save_screenshot(&h, "31_file_disk_conflict_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 3);

        /* 17d. Clicking "Reload from Disk" discards conflicting edit and loads agent content */
        cui_push_id(h.ui, "file-disk-conflict");
        cui_rect reload_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Reload from Disk"));
        cui_pop_id(h.ui);
        CHECK(reload_r.w > 40.0f && reload_r.h > 16.0f);
        click_rect_center(&h, reload_r);
        step_frames(&h, 2);
        CHECK(!h.mcode.tabs[h.mcode.active_tab].dirty);
        CHECK(!h.mcode.tabs[h.mcode.active_tab].disk_changed);
        CHECK_STR(h.mcode.tabs[h.mcode.active_tab].text, "int v = 3; /* agent */\n");

        /* 17e. Clicking "Overwrite" explicitly writes user buffer over external edit */
        snprintf(h.mcode.tabs[h.mcode.active_tab].text,
                 h.mcode.tabs[h.mcode.active_tab].buf_cap, "int v = 42; /* overwrite */\n");
        h.mcode.tabs[h.mcode.active_tab].dirty = true;
        CHECK(mcode_file_write(repo_dir, "src/sync_guard.c", "int v = 4; /* agent2 */\n", 24, err, sizeof err));
        mcode_ui_sync_open_file_tabs(&h.mcode, repo_dir);
        step_frames(&h, 3);
        CHECK(h.mcode.tabs[h.mcode.active_tab].disk_changed);
        cui_push_id(h.ui, "file-disk-conflict");
        cui_rect overwrite_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Overwrite"));
        cui_pop_id(h.ui);
        CHECK(overwrite_r.w > 40.0f && overwrite_r.h > 16.0f);
        click_rect_center(&h, overwrite_r);
        step_frames(&h, 2);
        CHECK(!h.mcode.tabs[h.mcode.active_tab].dirty);
        CHECK(!h.mcode.tabs[h.mcode.active_tab].disk_changed);
        check_file_contains(repo_dir, "src/sync_guard.c", "/* overwrite */");
    }

    /* TEST 18: Quit confirmation for dirty editors (cancel, conflict abort, Save & Quit) */
    {
        char err[256] = "";
        h.chrome.quit_confirmed = false;
        /* Clean state allows immediate quit */
        CHECK(app_chrome_request_quit(&h.chrome));
        CHECK(h.chrome.quit_confirmed);
        CHECK(!h.mcode.unsaved_dialog_open);
        h.chrome.quit_confirmed = false;

        /* Dirty open editor tab vetoes quit and opens Quit confirmation dialog */
        CHECK(h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count);
        snprintf(h.mcode.tabs[h.mcode.active_tab].text,
                 h.mcode.tabs[h.mcode.active_tab].buf_cap, "int v = 77; /* unsaved */\n");
        h.mcode.tabs[h.mcode.active_tab].dirty = true;
        CHECK(!app_chrome_request_quit(&h.chrome));
        CHECK(!h.chrome.quit_confirmed);
        CHECK(h.mcode.unsaved_dialog_open && h.mcode.unsaved_action == MCODE_UNSAVED_QUIT);
        step_frames(&h, 4);
        save_screenshot(&h, "32_quit_confirm_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 4);
        save_screenshot(&h, "33_quit_confirm_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Escape cancels quit */
        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 2);
        CHECK(!h.mcode.unsaved_dialog_open && !h.chrome.quit_confirmed);

        /* Save & Quit aborts quit if disk changed underneath dirty tab */
        CHECK(mcode_file_write(repo_dir, "src/sync_guard.c", "int v = 88; /* concurrent */\n", 29, err, sizeof err));
        CHECK(!app_chrome_request_quit(&h.chrome));
        step_frames(&h, 3);
        cui_id qdlg_id = cui_make_id(h.ui, "###unsaved-confirm") ^ 0xD1A106u;
        cui_push_id_int(h.ui, (int)qdlg_id);
        cui_rect sq_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Save & Quit"));
        cui_pop_id(h.ui);
        CHECK(sq_r.w > 40.0f && sq_r.h > 16.0f);
        click_rect_center(&h, sq_r);
        step_frames(&h, 2);
        CHECK(!h.chrome.quit_confirmed);
        CHECK(h.mcode.tabs[h.mcode.active_tab].disk_changed);
        check_file_contains(repo_dir, "src/sync_guard.c", "/* concurrent */");

        /* After reload + clean user edit, Save & Quit saves and confirms quit */
        mcode_ui_reload_inspector_tab(&h.mcode, h.ui, h.mcode.active_tab);
        snprintf(h.mcode.tabs[h.mcode.active_tab].text,
                 h.mcode.tabs[h.mcode.active_tab].buf_cap, "int v = 91; /* saved-on-quit */\n");
        h.mcode.tabs[h.mcode.active_tab].dirty = true;
        CHECK(!app_chrome_request_quit(&h.chrome));
        step_frames(&h, 3);
        cui_push_id_int(h.ui, (int)qdlg_id);
        sq_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Save & Quit"));
        cui_pop_id(h.ui);
        click_rect_center(&h, sq_r);
        step_frames(&h, 2);
        CHECK(h.chrome.quit_confirmed);
        CHECK(!h.mcode.tabs[h.mcode.active_tab].dirty);
        check_file_contains(repo_dir, "src/sync_guard.c", "/* saved-on-quit */");
        h.chrome.quit_confirmed = false;
        mcode_ui_close_inspector(&h.mcode);
        step_frames(&h, 2);
    }

    /* TEST 19: Manual thread rename dialog (open, Escape cancel, Enter submit, auto-title guard & SQLite persistence) */
    char renamed_tid[MCODE_ID_MAX] = "";
    {
        mcode_thread *t = mcode_store_selected_thread(&h.mcode.store);
        CHECK(t != NULL);
        if (t) {
            snprintf(renamed_tid, sizeof renamed_tid, "%s", t->id);
            snprintf(t->title_auto_fallback, sizeof t->title_auto_fallback, "%s", t->title);
            char orig_title[MCODE_NAME_MAX];
            snprintf(orig_title, sizeof orig_title, "%s", t->title);

            /* Open dialog and verify Escape cancels without mutating title */
            mcode_ui_open_rename_thread(&h.mcode, t);
            step_frames(&h, 4);
            CHECK(h.mcode.rename_thread_open);
            save_screenshot(&h, "34_rename_thread_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 4);
            save_screenshot(&h, "35_rename_thread_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            press_key(&h, CUI_KEY_ESCAPE, 0);
            step_frames(&h, 2);
            CHECK(!h.mcode.rename_thread_open);
            CHECK_STR(t->title, orig_title);

            /* Re-open, enter trimmed new title, submit with Enter */
            mcode_ui_open_rename_thread(&h.mcode, t);
            step_frames(&h, 3);
            CHECK(h.mcode.rename_thread_open);
            snprintf(h.mcode.rename_thread_buf, sizeof h.mcode.rename_thread_buf,
                     "  Refactored Auth Flow  ");
            press_key(&h, CUI_KEY_ENTER, 0);
            step_frames(&h, 3);
            CHECK(!h.mcode.rename_thread_open);
            CHECK_STR(t->title, "Refactored Auth Flow");
            CHECK(t->title_auto_fallback[0] == '\0');
        }
    }

    /* TEST 20: Markdown drag-selection starting from empty space, gutters, code padding, and table rows */
    {
        mcode_project *p0 = mcode_store_find_project_by_path(&h.mcode.store, repo_dir);
        CHECK(p0 != NULL);
        mcode_thread *mt = p0 ? mcode_store_add_thread(&h.mcode.store, p0, "Markdown drag selection",
                                                       APP_AGENT_CLAUDE, "", false, p0->path, "main") : NULL;
        CHECK(mt != NULL);
        if (mt) {
            mt->is_draft = false;
            mcode_turn *tr = mcode_thread_add_turn(mt, "Explain markdown selection");
            CHECK(tr != NULL);
            if (tr) {
                tr->running = false;
                mcode_block *b0 = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
                char repo_file_abs[MCODE_PATH_MAX];
                snprintf(repo_file_abs, sizeof repo_file_abs, "%s/src/z_target_needle.c", repo_dir);
                char md_body[MCODE_PATH_MAX + 512];
                snprintf(md_body, sizeof md_body,
                         "## Summary\n\n"
                         "Short first paragraph.\n\n"
                         "- Bullet item one\n"
                         "- Bullet item two\n\n"
                         "[src/z_target_needle.c](file://%s#L2)\n\n"
                         "```c\n"
                         "int answer = 42;\n"
                         "```\n\n"
                         "| Key | Value |\n"
                         "|---|---|\n"
                         "| mode | **ready** |",
                         repo_file_abs);
                if (b0) mcode_str_set(&b0->text, md_body);
            }

            mcode_ui_select_thread(&h.mcode, mt->id);
            h.mcode.active_tab = -1;
            h.mcode.store.show_diff_panel = false;
            h.mcode.store.show_terminal_panel = false;
            step_frames(&h, 6);

            cui_push_id(h.ui, "thread-transcript");
            cui_push_id(h.ui, mt->id);
            cui_push_id_int(h.ui, 0);
            cui_rect md_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0"));
            cui_push_id(h.ui, "blk-0-0");
            cui_rect code_r = cui_get_rect(h.ui, cui_make_id(h.ui, "code0"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);

            CHECK(md_r.w > 300.0f && md_r.h > 140.0f);
            CHECK(code_r.w > 200.0f && code_r.h > 50.0f);

            float right_empty_x = md_r.x + md_r.w - 16.0f;
            float heading_y = md_r.y + 12.0f;
            cui_input_mouse_move(h.ui, right_empty_x, heading_y);
            step_frames(&h, 2);
            CHECK(cui_get_cursor(h.ui) == CUI_CURSOR_TEXT);

            /* Drag from empty space right of heading */
            s_fake_clip_set_buf[0] = '\0';
            drag_mouse(&h, right_empty_x, heading_y, md_r.x + 1.0f, heading_y, 6);
            press_key(&h, CUI_KEY_C, CUI_MOD_PRIMARY);
            CHECK_STR(s_fake_clip_set_buf, "Summary");

            /* Drag from empty code area past left edge -> text cursor persists, multi-block selected */
            s_fake_clip_set_buf[0] = '\0';
            float code_right_x = code_r.x + code_r.w - 20.0f;
            float code_line_y = code_r.y + code_r.h - 24.0f;
            cui_input_mouse_move(h.ui, code_right_x, code_line_y);
            step_frame(&h);
            cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
            step_frame(&h);
            cui_input_mouse_move(h.ui, md_r.x - 16.0f, heading_y);
            step_frame(&h);
            CHECK(cui_get_cursor(h.ui) == CUI_CURSOR_TEXT);
            cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
            step_frame(&h);
            press_key(&h, CUI_KEY_C, CUI_MOD_PRIMARY);
            CHECK(strstr(s_fake_clip_set_buf, "Summary") != NULL);
            CHECK(strstr(s_fake_clip_set_buf, "Bullet item one") != NULL);
            CHECK(strstr(s_fake_clip_set_buf, "int answer = 42;") != NULL);

            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            save_screenshot(&h, "36_md_drag_select_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            save_screenshot(&h, "37_md_drag_select_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Code Copy button, link hover/right-click, list gutter, and table body-row empty padding */
            s_fake_clip_set_buf[0] = '\0';
            click_rect_center(&h, (cui_rect){ code_r.x + code_r.w - 30.0f, code_r.y + 8.0f, 22.0f, 24.0f });
            CHECK_STR(s_fake_clip_set_buf, "int answer = 42;");

            float link_y = code_r.y - 22.0f;
            cui_input_mouse_move(h.ui, md_r.x + 28.0f, link_y);
            step_frames(&h, 2);
            CHECK(cui_get_cursor(h.ui) == CUI_CURSOR_HAND);
            right_click_point(&h, md_r.x + 28.0f, link_y);
            CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_CHAT);
            press_key(&h, CUI_KEY_ESCAPE, 0);
            step_frames(&h, 2);

            s_fake_clip_set_buf[0] = '\0';
            drag_mouse(&h, md_r.x + 4.0f, link_y - 34.0f, right_empty_x, link_y - 34.0f, 6);
            press_key(&h, CUI_KEY_C, CUI_MOD_PRIMARY);
            CHECK_STR(s_fake_clip_set_buf, "Bullet item two");

            s_fake_clip_set_buf[0] = '\0';
            float tbl_row_y = md_r.y + md_r.h - 14.0f;
            drag_mouse(&h, md_r.x + md_r.w - 12.0f, tbl_row_y, md_r.x + 4.0f, tbl_row_y, 6);
            press_key(&h, CUI_KEY_C, CUI_MOD_PRIMARY);
            CHECK_STR(s_fake_clip_set_buf, "mode\tready");

            /* Horizontal mouse drag-selection auto-scrolls a wide chat code block to reveal off-screen text. */
            if (tr && tr->block_count > 0) {
                mcode_str_set(&tr->blocks[0].text,
                    "Wide prompt:\n\n```text\n"
                    "HSCROLL_START 0123456789 alpha beta gamma delta epsilon zeta eta theta iota kappa "
                    "lambda mu nu xi omicron pi rho sigma tau upsilon phi chi psi omega "
                    "HSCROLL_TAIL_END_999\n"
                    "short\n```");
                step_frames(&h, 6);
                cui_push_id(h.ui, "thread-transcript");
                cui_push_id(h.ui, mt->id);
                cui_push_id_int(h.ui, 0);
                cui_push_id(h.ui, "blk-0-0");
                cui_rect wide_code_r = cui_get_rect(h.ui, cui_make_id(h.ui, "code0"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(wide_code_r.w > 200.0f && wide_code_r.h > 60.0f);
                float wide_line_y = wide_code_r.y + 40.0f + 16.0f + 10.0f;
                step_frames(&h, 30); /* clear double-click window */
                cui_input_mouse_move(h.ui, wide_code_r.x + 12.0f, wide_line_y);
                step_frame(&h);
                cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
                step_frame(&h);
                cui_input_mouse_move(h.ui, wide_code_r.x + wide_code_r.w + 48.0f, wide_line_y);
                step_frames(&h, 120);
                cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
                step_frame(&h);
                s_fake_clip_set_buf[0] = '\0';
                press_key(&h, CUI_KEY_C, CUI_MOD_PRIMARY);
                CHECK(strstr(s_fake_clip_set_buf, "HSCROLL_START") != NULL);
                CHECK(strstr(s_fake_clip_set_buf, "HSCROLL_TAIL_END_999") != NULL);
            }
        }
    }

    /* New Project dialog always defaults Location to ~/.mcode/projects even when another
     * parent folder is remembered in store.default_project_dir or ~/Developer exists. */
    {
        char fake_home[MCODE_PATH_MAX], dev_dir[MCODE_PATH_MAX], expected_dir[MCODE_PATH_MAX];
        make_temp_dir(fake_home, sizeof fake_home, "proj-dlg-home");
#ifdef _WIN32
        for (char *p = fake_home; *p; ++p) if (*p == '/') *p = '\\';
        snprintf(dev_dir, sizeof dev_dir, "%s\\Developer", fake_home);
        (void)_mkdir(dev_dir);
        snprintf(expected_dir, sizeof expected_dir, "%s\\.mcode\\projects", fake_home);

        char saved_home[MCODE_PATH_MAX] = "";
        DWORD slen = GetEnvironmentVariableA("USERPROFILE", saved_home, sizeof saved_home);
        bool had_home = (slen > 0 && slen < sizeof saved_home);
        CHECK(SetEnvironmentVariableA("USERPROFILE", fake_home) != 0);
#else
        snprintf(dev_dir, sizeof dev_dir, "%s/Developer", fake_home);
        (void)mkdir(dev_dir, 0755);
        snprintf(expected_dir, sizeof expected_dir, "%s/.mcode/projects", fake_home);

        const char *orig_home = getenv("HOME");
        char saved_home[MCODE_PATH_MAX] = "";
        bool had_home = (orig_home != NULL);
        if (had_home) snprintf(saved_home, sizeof saved_home, "%s", orig_home);
        CHECK(setenv("HOME", fake_home, 1) == 0);
#endif
        snprintf(h.mcode.store.default_project_dir, sizeof h.mcode.store.default_project_dir,
                 "%s", dev_dir);

        /* Open in Open Folder mode, then click the New Project segment */
        mcode_ui_open_project_dialog(&h.mcode, MCODE_PROJ_DIALOG_OPEN);
        step_frames(&h, 3);
        CHECK(h.mcode.project_dialog_open && h.mcode.project_dialog_mode == MCODE_PROJ_DIALOG_OPEN);

        cui_id dlg_id = cui_make_id(h.ui, "Add Project") ^ 0xD1A106u;
        cui_push_id_int(h.ui, (int)dlg_id);
        cui_rect seg_r = cui_get_rect(h.ui, cui_make_id(h.ui, "proj-dialog-mode"));
        cui_pop_id(h.ui);
        CHECK(seg_r.w > 120.0f && seg_r.h > 16.0f);
        if (seg_r.w > 120.0f && seg_r.h > 16.0f) {
            cui_rect new_seg = { seg_r.x + seg_r.w / 4.0f, seg_r.y, seg_r.w / 4.0f, seg_r.h };
            cui_rect clone_seg = { seg_r.x + seg_r.w * 2.0f / 4.0f, seg_r.y, seg_r.w / 4.0f, seg_r.h };
            click_rect_center(&h, new_seg);
            step_frames(&h, 2);
            CHECK(h.mcode.project_dialog_mode == MCODE_PROJ_DIALOG_CREATE);
            CHECK_STR(h.mcode.new_proj_parent, expected_dir);

            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            save_screenshot(&h, "38_new_project_dialog_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            save_screenshot(&h, "39_new_project_dialog_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Clone tab retains remembered default_project_dir, switching back resets New Project */
            cui_push_id_int(h.ui, (int)dlg_id);
            seg_r = cui_get_rect(h.ui, cui_make_id(h.ui, "proj-dialog-mode"));
            cui_pop_id(h.ui);
            clone_seg = (cui_rect){ seg_r.x + seg_r.w * 2.0f / 4.0f, seg_r.y, seg_r.w / 4.0f, seg_r.h };
            click_rect_center(&h, clone_seg);
            step_frames(&h, 2);
            CHECK(h.mcode.project_dialog_mode == MCODE_PROJ_DIALOG_CLONE);
            CHECK_STR(h.mcode.new_proj_parent, dev_dir);

            /* GitHub tab: click 4th segment, exercise missing-token -> Settings flow, error, and repo list states */
            cui_push_id_int(h.ui, (int)dlg_id);
            seg_r = cui_get_rect(h.ui, cui_make_id(h.ui, "proj-dialog-mode"));
            cui_pop_id(h.ui);
            cui_rect gh_seg = { seg_r.x + seg_r.w * 3.0f / 4.0f, seg_r.y, seg_r.w / 4.0f, seg_r.h };
            h.mcode.github_state = MCODE_GITHUB_NO_TOKEN;
            click_rect_center(&h, gh_seg);
            step_frames(&h, 2);
            CHECK(h.mcode.project_dialog_mode == MCODE_PROJ_DIALOG_GITHUB);
            CHECK_STR(h.mcode.new_proj_parent, dev_dir);

            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            save_screenshot(&h, "100_github_tab_no_token_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            save_screenshot(&h, "101_github_tab_no_token_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Clicking Open Settings jumps straight to Settings -> General and focuses GitHub token */
            cui_push_id_int(h.ui, (int)dlg_id);
            cui_rect open_set_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Open Settings"));
            cui_pop_id(h.ui);
            CHECK(open_set_r.w > 60.0f && open_set_r.h >= 24.0f);
            if (open_set_r.w > 60.0f) {
                click_rect_center(&h, open_set_r);
                step_frames(&h, 4);
                CHECK(!h.mcode.project_dialog_open);
                CHECK(h.chrome.settings_open);
                CHECK(h.chrome.settings_section == SETTINGS_SECTION_GENERAL);

                cui_id set_dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
                cui_push_id_int(h.ui, (int)set_dlg_id);
                cui_id tok_id = cui_make_id(h.ui, "github-token");
                cui_pop_id(h.ui);
                CHECK(cui_is_focused(h.ui, tok_id));

                /* Typing a token with surrounding spaces trims on Enter and syncs to git runtime */
                type_text(&h, "  ghp_ui_test_token_123  ");
                press_key(&h, CUI_KEY_ENTER, 0);
                step_frames(&h, 3);
                CHECK_STR(h.chrome.settings.mcode.github_token, "ghp_ui_test_token_123");
                char active_tok[128] = "";
                CHECK(mcode_git_get_github_token(active_tok, sizeof active_tok));
                CHECK_STR(active_tok, "ghp_ui_test_token_123");

                /* Capture Settings -> General showing the GitHub token field in dark & light themes */
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 3);
                save_screenshot(&h, "102_settings_github_token_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "103_settings_github_token_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* Clear token and close Settings so test state stays clean */
                h.chrome.settings.mcode.github_token[0] = '\0';
                h.chrome.settings_dirty = true;
                h.chrome.settings_open = false;
                step_frames(&h, 3);
                CHECK(!mcode_git_get_github_token(active_tok, sizeof active_tok));
            }

            /* Re-open Add Project in GitHub mode and test error state */
            mcode_ui_open_project_dialog(&h.mcode, MCODE_PROJ_DIALOG_GITHUB);
            h.mcode.github_state = MCODE_GITHUB_ERROR;
            snprintf(h.mcode.github_err, sizeof h.mcode.github_err,
                     "GitHub token is invalid or expired. Check your token in Settings.");
            step_frames(&h, 2);
            save_screenshot(&h, "106_github_tab_error_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            save_screenshot(&h, "107_github_tab_error_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            cui_push_id_int(h.ui, (int)dlg_id);
            cui_rect retry_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Retry"));
            cui_rect err_set_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Open Settings"));
            cui_pop_id(h.ui);
            CHECK(retry_r.w > 40.0f && err_set_r.w > 60.0f);

            /* Ready state: populated GitHub repos, search filter, and clicking an already-added repo */
            if (!h.mcode.github_repos) {
                h.mcode.github_repos = calloc(8, sizeof *h.mcode.github_repos);
                h.mcode.github_repo_cap = h.mcode.github_repos ? 8 : 0;
            }
            CHECK(h.mcode.github_repos != NULL);
            if (h.mcode.github_repos) {
                const char *sample_repos =
                    "["
                    "{\"name\":\"mcode\",\"full_name\":\"mzgs/mcode\","
                    " \"description\":\"Native C99 coding workbench for AI agents.\","
                    " \"clone_url\":\"https://github.com/mzgs/mcode.git\","
                    " \"language\":\"C\",\"private\":false,\"archived\":false},"
                    "{\"name\":\"private-infra\",\"full_name\":\"acme/private-infra\","
                    " \"description\":\"Internal deployment scripts and Terraform modules.\","
                    " \"clone_url\":\"https://github.com/acme/private-infra.git\","
                    " \"language\":\"HCL\",\"private\":true,\"archived\":false},"
                    "{\"name\":\"legacy-cli\",\"full_name\":\"mzgs/legacy-cli\","
                    " \"description\":\"Archived command line prototype.\","
                    " \"clone_url\":\"https://github.com/mzgs/legacy-cli.git\","
                    " \"language\":\"Go\",\"private\":false,\"archived\":true}"
                    "]";
                h.mcode.github_repo_count = mcode_github_parse_repos_json(
                    sample_repos, strlen(sample_repos), h.mcode.github_repos, h.mcode.github_repo_cap);
                CHECK(h.mcode.github_repo_count == 3);
                snprintf(h.mcode.github_username, sizeof h.mcode.github_username, "mzgs");
                h.mcode.github_state = MCODE_GITHUB_READY;
                h.mcode.github_filter[0] = '\0';
                h.mcode.project_dialog_want_focus = true;

                /* Attach a matching GitHub remote_url to an existing project so "Open" badge renders */
                char saved_remote[512] = "";
                if (h.mcode.store.project_count > 0) {
                    snprintf(saved_remote, sizeof saved_remote, "%s",
                             h.mcode.store.projects[0].remote_url);
                    snprintf(h.mcode.store.projects[0].remote_url,
                             sizeof h.mcode.store.projects[0].remote_url,
                             "https://github.com/mzgs/mcode.git");
                }

                step_frames(&h, 3);
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);
                save_screenshot(&h, "104_github_tab_repos_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 2);
                save_screenshot(&h, "105_github_tab_repos_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* Search bar auto-focuses and filters GitHub repos */
                cui_push_id_int(h.ui, (int)dlg_id);
                cui_id github_search_id = cui_make_id(h.ui, "github-repo-filter");
                cui_pop_id(h.ui);
                CHECK(cui_is_focused(h.ui, github_search_id));
                type_text(&h, "private");
                step_frames(&h, 2);
                CHECK_STR(h.mcode.github_filter, "private");

                /* Clone validation rejects invalid folder names without spawning */
                mcode_github_repo bad_repo = {0};
                snprintf(bad_repo.name, sizeof bad_repo.name, "../escape");
                snprintf(bad_repo.full_name, sizeof bad_repo.full_name, "mzgs/escape");
                CHECK(!mcode_ui_start_github_clone(&h.mcode, h.ui, &bad_repo, dev_dir));
                CHECK(h.mcode.project_dialog_err[0] != '\0');
                h.mcode.project_dialog_err[0] = '\0';

                /* Clicking an already-added GitHub repo opens it and closes the dialog */
                h.mcode.github_filter[0] = '\0';
                step_frames(&h, 2);
                cui_push_id_int(h.ui, (int)dlg_id);
                cui_push_id_int(h.ui, 0);
                cui_rect first_repo_r = cui_get_rect(h.ui, cui_make_id(h.ui, "githubrepo"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(first_repo_r.w > 120.0f && first_repo_r.h > 20.0f);
                if (first_repo_r.w > 120.0f && first_repo_r.h > 20.0f) {
                    click_rect_center(&h, first_repo_r);
                    step_frames(&h, 2);
                    CHECK(!h.mcode.project_dialog_open);
                }

                if (h.mcode.store.project_count > 0) {
                    snprintf(h.mcode.store.projects[0].remote_url,
                             sizeof h.mcode.store.projects[0].remote_url,
                             "%s", saved_remote);
                }

                /* Re-open dialog in Clone mode to continue verifying New Project switch */
                mcode_ui_open_project_dialog(&h.mcode, MCODE_PROJ_DIALOG_CLONE);
                step_frames(&h, 2);
            }

            cui_push_id_int(h.ui, (int)dlg_id);
            seg_r = cui_get_rect(h.ui, cui_make_id(h.ui, "proj-dialog-mode"));
            cui_pop_id(h.ui);
            new_seg = (cui_rect){ seg_r.x + seg_r.w / 4.0f, seg_r.y, seg_r.w / 4.0f, seg_r.h };
            click_rect_center(&h, new_seg);
            step_frames(&h, 2);
            CHECK(h.mcode.project_dialog_mode == MCODE_PROJ_DIALOG_CREATE);
            CHECK_STR(h.mcode.new_proj_parent, expected_dir);

            /* Switching to New Project auto-focuses Project name so typing works immediately */
            cui_push_id_int(h.ui, (int)dlg_id);
            cui_id name_id = cui_make_id(h.ui, "new-proj-name");
            cui_rect name_r = cui_get_rect(h.ui, name_id);
            cui_rect create_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Create Project"));
            cui_pop_id(h.ui);
            CHECK(name_r.w > 100.0f && create_r.w > 60.0f);
            CHECK(cui_is_focused(h.ui, name_id));
            if (name_r.w > 100.0f && create_r.w > 60.0f) {
                type_text(&h, "sandbox-app");
                step_frames(&h, 1);
                CHECK_STR(h.mcode.new_proj_name, "sandbox-app");
                click_rect_center(&h, create_r);
                step_frames(&h, 2);
                CHECK(!h.mcode.project_dialog_open);

                char created_proj[MCODE_PATH_MAX];
#ifdef _WIN32
                snprintf(created_proj, sizeof created_proj, "%s\\sandbox-app", expected_dir);
#else
                snprintf(created_proj, sizeof created_proj, "%s/sandbox-app", expected_dir);
#endif
                CHECK(mcode_store_find_project_by_path(&h.mcode.store, created_proj) != NULL);
            }
        }

        /* Opening directly in New Project mode also ignores remembered default_project_dir */
        snprintf(h.mcode.store.default_project_dir, sizeof h.mcode.store.default_project_dir,
                 "%s", dev_dir);
        mcode_ui_open_project_dialog(&h.mcode, MCODE_PROJ_DIALOG_CREATE);
        step_frames(&h, 2);
        CHECK(h.mcode.project_dialog_open && h.mcode.project_dialog_mode == MCODE_PROJ_DIALOG_CREATE);
        CHECK_STR(h.mcode.new_proj_parent, expected_dir);
        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 2);
        CHECK(!h.mcode.project_dialog_open);

        /* Settings -> Keybindings: "Create New Project..." default shortcut and interactive rebind */
        {
            int kb_idx = app_settings_find_keybinding(&h.chrome.settings, "create_project");
            CHECK(kb_idx >= 0);
            if (kb_idx >= 0) {
                CHECK(h.chrome.settings.keybindings[kb_idx].combo.mods == (CUI_MOD_PRIMARY | CUI_MOD_SHIFT));
                CHECK(h.chrome.settings.keybindings[kb_idx].combo.key == CUI_KEY_N);
                CHECK(app_keybinding_conflict(&h.chrome.settings, kb_idx) == APP_CONFLICT_NONE);

                /* Default shortcut opens New Project mode directly with Project name focused */
                press_key(&h, CUI_KEY_N, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
                step_frames(&h, 3);
                CHECK(h.mcode.project_dialog_open && h.mcode.project_dialog_mode == MCODE_PROJ_DIALOG_CREATE);
                CHECK_STR(h.mcode.new_proj_parent, expected_dir);
                cui_push_id_int(h.ui, (int)dlg_id);
                cui_id direct_name_id = cui_make_id(h.ui, "new-proj-name");
                cui_pop_id(h.ui);
                CHECK(cui_is_focused(h.ui, direct_name_id));
                type_text(&h, "shortcut-proj");
                step_frames(&h, 1);
                CHECK_STR(h.mcode.new_proj_name, "shortcut-proj");
                press_key(&h, CUI_KEY_ESCAPE, 0);
                step_frames(&h, 2);
                CHECK(!h.mcode.project_dialog_open);

                /* Open Settings -> Keybindings and capture dark/light screenshots */
                h.chrome.settings_open = true;
                h.chrome.settings_section = SETTINGS_SECTION_KEYBINDINGS;
                h.chrome.keybinding_filter[0] = '\0';
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 3);
                save_screenshot(&h, "40_settings_keybindings_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "41_settings_keybindings_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* Rebind Create New Project shortcut interactively in Settings -> Keybindings */
                cui_id set_dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
                cui_push_id_int(h.ui, (int)set_dlg_id);
                cui_push_id(h.ui, "keybindings");
                cui_push_id_int(h.ui, kb_idx);
                cui_rect rec_r = cui_get_rect(h.ui, cui_make_id(h.ui, "create_project"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(rec_r.w > 60.0f && rec_r.h > 16.0f);
                if (rec_r.w > 60.0f && rec_r.h > 16.0f) {
                    click_rect_center(&h, rec_r);
                    step_frames(&h, 1);
                    press_key(&h, CUI_KEY_L, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
                    step_frames(&h, 2);
                    CHECK(h.chrome.settings.keybindings[kb_idx].combo.mods == (CUI_MOD_PRIMARY | CUI_MOD_SHIFT));
                    CHECK(h.chrome.settings.keybindings[kb_idx].combo.key == CUI_KEY_L);
                    CHECK(app_keybinding_conflict(&h.chrome.settings, kb_idx) == APP_CONFLICT_NONE);
                    check_file_contains(settings_dir, "settings.json", "\"create_project\"");
                }

                h.chrome.settings_open = false;
                step_frames(&h, 2);

                /* Old shortcut no longer opens it; rebound shortcut opens New Project mode */
                press_key(&h, CUI_KEY_N, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
                step_frames(&h, 2);
                CHECK(!h.mcode.project_dialog_open);

                press_key(&h, CUI_KEY_L, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
                step_frames(&h, 2);
                CHECK(h.mcode.project_dialog_open && h.mcode.project_dialog_mode == MCODE_PROJ_DIALOG_CREATE);
                press_key(&h, CUI_KEY_ESCAPE, 0);
                step_frames(&h, 2);
                CHECK(!h.mcode.project_dialog_open);

                /* Restore default keybinding cleanly */
                app_settings_reset_keybindings(&h.chrome.settings);
                CHECK(h.chrome.settings.keybindings[kb_idx].combo.mods == (CUI_MOD_PRIMARY | CUI_MOD_SHIFT));
                CHECK(h.chrome.settings.keybindings[kb_idx].combo.key == CUI_KEY_N);
            }
        }

#ifdef _WIN32
        SetEnvironmentVariableA("USERPROFILE", had_home ? saved_home : NULL);
#else
        if (had_home) setenv("HOME", saved_home, 1); else unsetenv("HOME");
#endif
    }

    /* Interactive Git Sync & Refresh notifications: Publish, Push, Pull/Update, Up-to-date, Refresh */
    {
        char bare_dir[MCODE_PATH_MAX], sync_local[MCODE_PATH_MAX], sync_peer[MCODE_PATH_MAX];
        char err[256] = "";
        make_temp_dir(bare_dir, sizeof bare_dir, "ui-sync-bare");
        make_temp_dir(sync_local, sizeof sync_local, "ui-sync-local");
        make_temp_dir(sync_peer, sizeof sync_peer, "ui-sync-peer");

        const char *init_bare[] = { "git", "init", "--bare", NULL };
        const char *set_main[] = { "git", "checkout", "-B", "main", NULL };
        const char *cfg_name[] = { "git", "config", "user.name", "Mcode UI Test", NULL };
        const char *cfg_mail[] = { "git", "config", "user.email", "ui@mcode.local", NULL };
        const char *cfg_rebase[] = { "git", "config", "pull.rebase", "false", NULL };
        const char *add_origin[] = { "git", "remote", "add", "origin", bare_dir, NULL };
        CHECK(run_git(bare_dir, init_bare));
        CHECK(mcode_git_init_repo(sync_local, err, sizeof err));
        CHECK(run_git(sync_local, set_main));
        CHECK(run_git(sync_local, cfg_name));
        CHECK(run_git(sync_local, cfg_mail));
        CHECK(run_git(sync_local, cfg_rebase));
        CHECK(run_git(sync_local, add_origin));
        CHECK(mcode_file_write(sync_local, "hello.txt", "initial\n", 8, err, sizeof err));
        CHECK(mcode_git_commit_all(sync_local, "initial", err, sizeof err));

        h.mcode.store.show_diff_panel = true;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        CHECK(mcode_ui_add_project_and_open(&h.mcode, h.ui, sync_local, NULL) != NULL);
        mcode_ui_refresh_workspace_git(&h.mcode);
        step_frames(&h, 3);

        /* Expire "Added project" toast so sync toasts stand alone */
        for (int ti = 0; ti < 10; ++ti) {
            cui_begin_frame(h.ui, 1.0f);
            app_chrome_begin_frame(&h.chrome, h.ui);
            mcode_app_frame(&h.mcode, h.ui);
            app_chrome_end_frame(&h.chrome, h.ui);
            cui_end_frame(h.ui);
        }

        /* 1. Click primary "Publish Branch" button -> notifies published branch & remote */
        cui_rect sync_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "###sc-primary-action"));
        CHECK(sync_btn_r.w > 120.0f && sync_btn_r.h > 20.0f);
        uint64_t seq0 = h.chrome.last_notify_seq;
        if (sync_btn_r.w > 120.0f && sync_btn_r.h > 20.0f) {
            click_rect_center(&h, sync_btn_r);
            for (int w = 0; w < 300 && (h.mcode.git_op != NULL || h.chrome.last_notify_seq == seq0); ++w) {
#ifdef _WIN32
                Sleep(10);
#else
                usleep(10000);
#endif
                step_frame(&h);
            }
            CHECK(h.mcode.git_op == NULL);
            CHECK(h.chrome.last_notify_seq > seq0);
            CHECK_STR(h.chrome.last_notify_message, "Published branch main to origin.");
            CHECK(h.chrome.last_notify_tone == CUI_TONE_SUCCESS);
            step_frames(&h, 4);
            cui_rect toast_r = cui_get_rect(h.ui, 0x70A57u);
            CHECK(toast_r.w > 120.0f && toast_r.h > 30.0f);
        }

        /* Expire toast before push test */
        for (int ti = 0; ti < 10; ++ti) {
            cui_begin_frame(h.ui, 1.0f);
            app_chrome_begin_frame(&h.chrome, h.ui);
            mcode_app_frame(&h.mcode, h.ui);
            app_chrome_end_frame(&h.chrome, h.ui);
            cui_end_frame(h.ui);
        }

        /* 2. Make 1 local commit -> click "Sync Changes 1↑" -> notifies pushed commit */
        CHECK(mcode_file_write(sync_local, "pushed.txt", "push me\n", 8, err, sizeof err));
        CHECK(mcode_git_commit_all(sync_local, "local feature", err, sizeof err));
        mcode_ui_refresh_workspace_git(&h.mcode);
        step_frames(&h, 3);
        CHECK(h.mcode.git_sync.valid && h.mcode.git_sync.has_upstream && h.mcode.git_sync.ahead == 1);

        sync_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "###sc-primary-action"));
        CHECK(sync_btn_r.w > 120.0f && sync_btn_r.h > 20.0f);
        seq0 = h.chrome.last_notify_seq;
        if (sync_btn_r.w > 120.0f && sync_btn_r.h > 20.0f) {
            click_rect_center(&h, sync_btn_r);
            for (int w = 0; w < 300 && (h.mcode.git_op != NULL || h.chrome.last_notify_seq == seq0); ++w) {
#ifdef _WIN32
                Sleep(10);
#else
                usleep(10000);
#endif
                step_frame(&h);
            }
            CHECK(h.mcode.git_op == NULL);
            CHECK(h.chrome.last_notify_seq > seq0);
            CHECK_STR(h.chrome.last_notify_message, "Pushed 1 commit to origin/main.");
            CHECK(h.chrome.last_notify_tone == CUI_TONE_SUCCESS);
            /* Move mouse away from toast so hover does not distort screenshot */
            cui_input_mouse_move(h.ui, 40.0f, 40.0f);
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 12);
            cui_rect dis_commit_r = cui_get_rect(h.ui, cui_make_id(h.ui, "###sc-primary-action"));
            CHECK(dis_commit_r.w > 100.0f && dis_commit_r.h > 20.0f);
            CHECK(rect_max_contrast(&h, dis_commit_r) >= 2.2f);
            save_screenshot(&h, "42_git_sync_pushed_dark.png");

            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 12);
            CHECK(rect_max_contrast(&h, dis_commit_r) >= 2.0f);
            save_screenshot(&h, "43_git_sync_pushed_light.png");

            /* Verify disabled Commit button readability across every concrete theme */
            cui_accent saved_accent = h.chrome.settings.appearance.accent;
            h.chrome.settings.appearance.accent = CUI_ACCENT_NEUTRAL;
            int theme_count = 0;
            const app_theme_mode *theme_order = app_theme_display_order(&theme_count);
            for (int ti = 0; ti < theme_count; ++ti) {
                app_theme_mode tm = theme_order[ti];
                if (tm == APP_THEME_SYSTEM) continue;
                const app_theme_spec *spec = app_theme_spec_get(tm);
                h.chrome.settings.appearance.theme_mode = tm;
                step_frames(&h, 12);
                dis_commit_r = cui_get_rect(h.ui, cui_make_id(h.ui, "###sc-primary-action"));
                CHECK(dis_commit_r.w > 100.0f && dis_commit_r.h > 20.0f);
                float cr = rect_max_contrast(&h, dis_commit_r);
                float min_cr = spec->is_dark ? 2.4f : 1.7f;
                if (cr < min_cr) {
                    fprintf(stderr, "Low disabled Commit contrast on %s: %.2fx (want >= %.2fx)\n",
                            spec->id, cr, min_cr);
                }
                CHECK(cr >= min_cr);
                if (tm == APP_THEME_TOKYO_NIGHT) {
                    uint64_t seq_dis = h.chrome.last_notify_seq;
                    click_rect_center(&h, dis_commit_r);
                    CHECK(h.chrome.last_notify_seq == seq_dis);
                    cui_input_mouse_move(h.ui, 40.0f, 40.0f);
                }
                char shot_name[96];
                snprintf(shot_name, sizeof shot_name, "42_theme_%s.png", spec->id);
                save_screenshot(&h, shot_name);
            }

            /* Also check Commit Changes dialog with disabled Commit & Commit & Push on key themes */
            mcode_app_action_commit(h.ui, &h.mcode);
            h.mcode.commit_msg[0] = '\0';
            static const app_theme_mode k_dlg_themes[] = {
                APP_THEME_TOKYO_NIGHT, APP_THEME_SOLARIZED_DARK,
                APP_THEME_SOLARIZED_LIGHT, APP_THEME_CATPPUCCIN_LATTE,
                APP_THEME_GRUVBOX_DARK, APP_THEME_NORD,
            };
            cui_id commit_dlg_id = cui_make_id(h.ui, "Commit Changes") ^ 0xD1A106u;
            for (size_t di = 0; di < sizeof k_dlg_themes / sizeof k_dlg_themes[0]; ++di) {
                const app_theme_spec *spec = app_theme_spec_get(k_dlg_themes[di]);
                h.chrome.settings.appearance.theme_mode = k_dlg_themes[di];
                step_frames(&h, 12);
                cui_push_id_int(h.ui, (int)commit_dlg_id);
                cui_rect push_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Commit & Push"));
                cui_pop_id(h.ui);
                CHECK(push_r.w > 80.0f && push_r.h > 20.0f);
                float cr = rect_max_contrast(&h, push_r);
                float min_cr = spec->is_dark ? 2.4f : 1.7f;
                if (cr < min_cr) {
                    fprintf(stderr, "Low disabled Commit & Push contrast on %s: %.2fx (want >= %.2fx)\n",
                            spec->id, cr, min_cr);
                }
                CHECK(cr >= min_cr);
                char shot_name[96];
                snprintf(shot_name, sizeof shot_name, "42_commit_dlg_%s.png", spec->id);
                save_screenshot(&h, shot_name);
            }
            h.mcode.git_dialog_open = false;
            step_frames(&h, 4);

            h.chrome.settings.appearance.accent = saved_accent;
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        }

        /* Expire toast before pull/update test */
        for (int ti = 0; ti < 10; ++ti) {
            cui_begin_frame(h.ui, 1.0f);
            app_chrome_begin_frame(&h.chrome, h.ui);
            mcode_app_frame(&h.mcode, h.ui);
            app_chrome_end_frame(&h.chrome, h.ui);
            cui_end_frame(h.ui);
        }

        /* 3. Peer pushes 1 remote commit -> fetch -> click "Sync Changes 1↓" -> notifies updated */
        const char *clone_peer[] = { "git", "clone", bare_dir, sync_peer, NULL };
        const char *peer_co[] = { "git", "checkout", "main", NULL };
        const char *peer_push[] = { "git", "push", "origin", "main", NULL };
        const char *local_fetch[] = { "git", "fetch", NULL };
        CHECK(run_git(bare_dir, clone_peer));
        CHECK(run_git(sync_peer, cfg_name));
        CHECK(run_git(sync_peer, cfg_mail));
        CHECK(run_git(sync_peer, peer_co));
        CHECK(mcode_file_write(sync_peer, "remote.txt", "from peer\n", 10, err, sizeof err));
        CHECK(mcode_git_commit_all(sync_peer, "remote update", err, sizeof err));
        CHECK(run_git(sync_peer, peer_push));
        CHECK(run_git(sync_local, local_fetch));
        mcode_ui_refresh_workspace_git(&h.mcode);
        step_frames(&h, 3);
        CHECK(h.mcode.git_sync.valid && h.mcode.git_sync.behind == 1 && h.mcode.git_sync.ahead == 0);

        sync_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "###sc-primary-action"));
        CHECK(sync_btn_r.w > 120.0f && sync_btn_r.h > 20.0f);
        seq0 = h.chrome.last_notify_seq;
        if (sync_btn_r.w > 120.0f && sync_btn_r.h > 20.0f) {
            click_rect_center(&h, sync_btn_r);
            for (int w = 0; w < 300 && (h.mcode.git_op != NULL || h.chrome.last_notify_seq == seq0); ++w) {
#ifdef _WIN32
                Sleep(10);
#else
                usleep(10000);
#endif
                step_frame(&h);
            }
            CHECK(h.mcode.git_op == NULL);
            CHECK(h.chrome.last_notify_seq > seq0);
            CHECK_STR(h.chrome.last_notify_message, "Updated: pulled 1 commit from origin/main.");
            CHECK(h.chrome.last_notify_tone == CUI_TONE_SUCCESS);
            cui_input_mouse_move(h.ui, 40.0f, 40.0f);
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            save_screenshot(&h, "44_git_sync_updated_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            save_screenshot(&h, "45_git_sync_updated_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        }

        /* 4. Click "Sync Changes" from dropdown when already up to date -> notifies up to date */
        cui_popover_open(h.ui, "sc-commit-more-pop");
        step_frames(&h, 2);
        cui_id pop_id = cui_make_id(h.ui, "sc-commit-more-pop");
        cui_push_id_int(h.ui, (int)pop_id);
        cui_rect drop_sync_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sc-act-sync"));
        cui_pop_id(h.ui);
        CHECK(drop_sync_r.w > 80.0f && drop_sync_r.h > 16.0f);
        seq0 = h.chrome.last_notify_seq;
        if (drop_sync_r.w > 80.0f && drop_sync_r.h > 16.0f) {
            click_rect_center(&h, drop_sync_r);
            for (int w = 0; w < 300 && (h.mcode.git_op != NULL || h.chrome.last_notify_seq == seq0); ++w) {
#ifdef _WIN32
                Sleep(10);
#else
                usleep(10000);
#endif
                step_frame(&h);
            }
            CHECK(h.mcode.git_op == NULL);
            CHECK(h.chrome.last_notify_seq > seq0);
            CHECK_STR(h.chrome.last_notify_message, "Already up to date.");
            CHECK(h.chrome.last_notify_tone == CUI_TONE_SUCCESS);
        }

        /* 5. Click Changes header refresh icon button when up to date -> notifies refreshed without duplicate fetch toast */
        cui_rect br_r = cui_get_rect(h.ui, cui_make_id(h.ui, "###sc-branch-btn"));
        CHECK(br_r.w > 20.0f && br_r.h > 14.0f);
        if (br_r.w > 20.0f && br_r.h > 14.0f) {
            seq0 = h.chrome.last_notify_seq;
            cui_rect ref_r = { (float)h.width - 32.0f, br_r.y, 24.0f, br_r.h };
            click_rect_center(&h, ref_r);
            for (int w = 0; w < 300 && h.mcode.git_op != NULL; ++w) {
#ifdef _WIN32
                Sleep(10);
#else
                usleep(10000);
#endif
                step_frame(&h);
            }
            step_frames(&h, 2);
            CHECK(h.mcode.git_op == NULL);
            CHECK(h.mcode.git_sync.valid && h.mcode.git_sync.behind == 0 && h.mcode.git_sync.ahead == 0);
            CHECK(h.chrome.last_notify_seq == seq0 + 1);
            CHECK_STR(h.chrome.last_notify_message, "Changes and files refreshed.");
            CHECK(h.chrome.last_notify_tone == CUI_TONE_INFO);

            /* 6. Peer pushes another commit -> clicking Refresh Changes & Files fetches remote state and shows Sync Changes 1↓ */
            CHECK(mcode_file_write(sync_peer, "remote2.txt", "second peer push\n", 17, err, sizeof err));
            CHECK(mcode_git_commit_all(sync_peer, "second remote update", err, sizeof err));
            CHECK(run_git(sync_peer, peer_push));
            CHECK(h.mcode.git_sync.behind == 0);

            seq0 = h.chrome.last_notify_seq;
            click_rect_center(&h, ref_r);
            for (int w = 0; w < 300 && (h.mcode.git_op != NULL || h.mcode.git_sync.behind == 0); ++w) {
#ifdef _WIN32
                Sleep(10);
#else
                usleep(10000);
#endif
                step_frame(&h);
            }
            CHECK(h.mcode.git_op == NULL);
            CHECK(h.mcode.git_sync.valid && h.mcode.git_sync.has_upstream &&
                  h.mcode.git_sync.behind == 1 && h.mcode.git_sync.ahead == 0);
            CHECK(h.chrome.last_notify_seq > seq0);
            CHECK_STR(h.chrome.last_notify_message, "Fetched: 1 commit to pull from origin/main.");
            CHECK(h.chrome.last_notify_tone == CUI_TONE_INFO);

            cui_input_mouse_move(h.ui, 40.0f, 40.0f);
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 6);
            save_screenshot(&h, "45b_git_refresh_sync_detected_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 6);
            save_screenshot(&h, "45b_git_refresh_sync_detected_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Clicking the revealed Sync Changes 1↓ button pulls the newly detected commit */
            sync_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "###sc-primary-action"));
            CHECK(sync_btn_r.w > 120.0f && sync_btn_r.h > 20.0f);
            seq0 = h.chrome.last_notify_seq;
            if (sync_btn_r.w > 120.0f && sync_btn_r.h > 20.0f) {
                click_rect_center(&h, sync_btn_r);
                for (int w = 0; w < 300 && (h.mcode.git_op != NULL || h.chrome.last_notify_seq == seq0); ++w) {
#ifdef _WIN32
                    Sleep(10);
#else
                    usleep(10000);
#endif
                    step_frame(&h);
                }
                CHECK(h.mcode.git_op == NULL);
                CHECK(h.mcode.git_sync.behind == 0);
                CHECK_STR(h.chrome.last_notify_message, "Updated: pulled 1 commit from origin/main.");
                CHECK(h.chrome.last_notify_tone == CUI_TONE_SUCCESS);
            }

            /* 7. Unreachable remote -> Refresh still completes local refresh and warns about failed remote check */
            char missing_remote[MCODE_PATH_MAX];
            snprintf(missing_remote, sizeof missing_remote, "%s/missing-origin.git", tmp_base);
            const char *set_bad_origin[] = { "git", "remote", "set-url", "origin", missing_remote, NULL };
            const char *restore_origin[] = { "git", "remote", "set-url", "origin", bare_dir, NULL };
            CHECK(run_git(sync_local, set_bad_origin));
            seq0 = h.chrome.last_notify_seq;
            click_rect_center(&h, ref_r);
            for (int w = 0; w < 300 && (h.mcode.git_op != NULL || h.chrome.last_notify_tone != CUI_TONE_WARNING); ++w) {
#ifdef _WIN32
                Sleep(10);
#else
                usleep(10000);
#endif
                step_frame(&h);
            }
            CHECK(h.mcode.git_op == NULL);
            CHECK(h.chrome.last_notify_seq > seq0);
            CHECK(strncmp(h.chrome.last_notify_message, "Remote check failed:", 20) == 0);
            CHECK(h.chrome.last_notify_tone == CUI_TONE_WARNING);
            CHECK(run_git(sync_local, restore_origin));

            /* 8. Local async commit from sidebar & Commit Changes dialog (loading/disabled + follow-up push) */
            CHECK(mcode_file_write(sync_local, "local_async.txt", "async local commit\n", 19, err, sizeof err));
            mcode_ui_refresh_workspace_git(&h.mcode);
            snprintf(h.mcode.sidebar_commit_msg, sizeof h.mcode.sidebar_commit_msg,
                     "Local async sidebar commit");
            step_frames(&h, 3);
            CHECK(h.mcode.git_file_count >= 1);
            cui_rect lc_btn = cui_get_rect(h.ui, cui_make_id(h.ui, "Commit###sc-primary-action"));
            CHECK(lc_btn.w > 40.0f && lc_btn.h >= 20.0f);
            if (lc_btn.w > 40.0f && lc_btn.h >= 20.0f) {
                seq0 = h.chrome.last_notify_seq;
                click_rect_center(&h, lc_btn);
                CHECK(h.mcode.git_op != NULL);
                CHECK(mcode_git_op_kind_of(h.mcode.git_op) == MCODE_GIT_OP_COMMIT);
                CHECK(mcode_ui_is_git_op_running(&h.mcode, h.mcode.git_workdir));
                CHECK(mcode_ui_active_git_op_kind(&h.mcode, h.mcode.git_workdir) == MCODE_GIT_OP_COMMIT);
                for (int w = 0; w < 300 && (h.mcode.git_op != NULL || h.chrome.last_notify_seq == seq0); ++w) {
#ifdef _WIN32
                    Sleep(10);
#else
                    usleep(10000);
#endif
                    step_frame(&h);
                }
                CHECK(h.mcode.git_op == NULL);
                CHECK(h.mcode.git_file_count == 0);
                CHECK(h.mcode.sidebar_commit_msg[0] == '\0');
                CHECK(h.mcode.git_sync.ahead == 1);
                CHECK_STR(h.chrome.last_notify_message, "Changes committed.");
                CHECK(h.chrome.last_notify_tone == CUI_TONE_SUCCESS);
            }

            /* Local Commit Changes dialog: Commit */
            CHECK(mcode_file_write(sync_local, "local_dlg.txt", "async dialog commit\n", 20, err, sizeof err));
            mcode_ui_refresh_workspace_git(&h.mcode);
            mcode_app_action_commit(h.ui, &h.mcode);
            snprintf(h.mcode.commit_msg, sizeof h.mcode.commit_msg, "Local async dialog commit");
            step_frames(&h, 3);
            {
                cui_id cdlg_id = cui_make_id(h.ui, "Commit Changes") ^ 0xD1A106u;
                cui_push_id_int(h.ui, (int)cdlg_id);
                cui_rect r_dlg_commit = cui_get_rect(h.ui, cui_make_id(h.ui, "Commit"));
                cui_pop_id(h.ui);
                CHECK(r_dlg_commit.w > 40.0f && r_dlg_commit.h >= 20.0f);
                if (r_dlg_commit.w > 40.0f && r_dlg_commit.h >= 20.0f) {
                    seq0 = h.chrome.last_notify_seq;
                    click_rect_center(&h, r_dlg_commit);
                    CHECK(h.mcode.git_op != NULL);
                    CHECK(mcode_git_op_kind_of(h.mcode.git_op) == MCODE_GIT_OP_COMMIT);
                    CHECK(h.mcode.git_op_commit_from_dialog);
                    CHECK(h.mcode.git_op_commit_followup == MCODE_POST_COMMIT_NONE);
                    for (int w = 0; w < 300 && (h.mcode.git_op != NULL || h.chrome.last_notify_seq == seq0); ++w) {
#ifdef _WIN32
                        Sleep(10);
#else
                        usleep(10000);
#endif
                        step_frame(&h);
                    }
                    CHECK(h.mcode.git_op == NULL);
                    CHECK(!h.mcode.git_dialog_open);
                    CHECK(h.mcode.commit_msg[0] == '\0');
                    CHECK(h.mcode.git_file_count == 0);
                    CHECK(h.mcode.git_sync.ahead == 2);
                    CHECK_STR(h.chrome.last_notify_message, "Changes committed.");
                }
            }

            /* Local Commit Changes dialog: Commit & Push -> async commit then async push */
            CHECK(mcode_file_write(sync_local, "local_dlg_push.txt", "async dialog push\n", 18, err, sizeof err));
            mcode_ui_refresh_workspace_git(&h.mcode);
            mcode_app_action_commit(h.ui, &h.mcode);
            snprintf(h.mcode.commit_msg, sizeof h.mcode.commit_msg, "Local async dialog commit & push");
            step_frames(&h, 3);
            {
                cui_id cdlg_id = cui_make_id(h.ui, "Commit Changes") ^ 0xD1A106u;
                cui_push_id_int(h.ui, (int)cdlg_id);
                cui_rect r_dlg_push = cui_get_rect(h.ui, cui_make_id(h.ui, "Commit & Push"));
                cui_pop_id(h.ui);
                CHECK(r_dlg_push.w > 60.0f && r_dlg_push.h >= 20.0f);
                if (r_dlg_push.w > 60.0f && r_dlg_push.h >= 20.0f) {
                    seq0 = h.chrome.last_notify_seq;
                    click_rect_center(&h, r_dlg_push);
                    CHECK(h.mcode.git_op != NULL);
                    CHECK(mcode_git_op_kind_of(h.mcode.git_op) == MCODE_GIT_OP_COMMIT);
                    CHECK(h.mcode.git_op_commit_from_dialog);
                    CHECK(h.mcode.git_op_commit_followup == MCODE_POST_COMMIT_PUSH);
                    for (int w = 0; w < 400 && (h.mcode.git_op != NULL || h.mcode.git_sync.ahead > 0 ||
                                                h.chrome.last_notify_seq == seq0); ++w) {
#ifdef _WIN32
                        Sleep(10);
#else
                        usleep(10000);
#endif
                        step_frame(&h);
                    }
                    CHECK(h.mcode.git_op == NULL);
                    CHECK(!h.mcode.git_dialog_open);
                    CHECK(h.mcode.commit_msg[0] == '\0');
                    CHECK(h.mcode.git_file_count == 0);
                    CHECK(h.mcode.git_sync.ahead == 0);
                    CHECK(h.chrome.last_notify_tone == CUI_TONE_SUCCESS);
                }
            }
        }
    }

    /* TEST 20: Provider-native slash commands retrieved from AGY, Claude Code, and Codex */
    {
        char prev_claude[sizeof h.chrome.settings.mcode.claude_bin];
        char prev_codex[sizeof h.chrome.settings.mcode.codex_bin];
        char prev_agy[sizeof h.chrome.settings.mcode.agy_bin];
        snprintf(prev_claude, sizeof prev_claude, "%s", h.chrome.settings.mcode.claude_bin);
        snprintf(prev_codex, sizeof prev_codex, "%s", h.chrome.settings.mcode.codex_bin);
        snprintf(prev_agy, sizeof prev_agy, "%s", h.chrome.settings.mcode.agy_bin);

        char mock_claude[MCODE_PATH_MAX], mock_codex[MCODE_PATH_MAX], mock_agy[MCODE_PATH_MAX];
#ifdef _WIN32
        snprintf(mock_claude, sizeof mock_claude, "%s/mock-claude-cmd.cmd", tmp_base);
        snprintf(mock_codex, sizeof mock_codex, "%s/mock-codex-cmd.cmd", tmp_base);
        snprintf(mock_agy, sizeof mock_agy, "%s/mock-agy-cmd.cmd", tmp_base);
        write_text_file(mock_claude, "@more >nul\r\n");
        write_text_file(mock_codex, "@more >nul\r\n");
        write_text_file(mock_agy, "@more >nul\r\n");
#else
        snprintf(mock_claude, sizeof mock_claude, "%s/mock-claude-cmd.sh", tmp_base);
        snprintf(mock_codex, sizeof mock_codex, "%s/mock-codex-cmd.sh", tmp_base);
        snprintf(mock_agy, sizeof mock_agy, "%s/mock-agy-cmd.sh", tmp_base);

        write_text_file(mock_claude,
            "#!/bin/sh\n"
            "while IFS= read -r line; do\n"
            "  case \"$line\" in\n"
            "    *'\"subtype\":\"initialize\"'*)\n"
            "      printf '%s\\n' '{\"type\":\"control_response\",\"response\":{\"subtype\":\"success\",\"request_id\":\"mcode_cmds\",\"response\":{\"commands\":["
            "{\"name\":\"code-review\",\"description\":\"Review the current diff, PR, or path for bugs and regressions\",\"argumentHint\":\"[low|medium|high|xhigh|max] [--fix] [--comment] [<target>]\",\"builtin\":true},"
            "{\"name\":\"compact\",\"description\":\"Free up context by summarizing the conversation so far\",\"argumentHint\":\"<optional instructions>\",\"builtin\":true},"
            "{\"name\":\"simplify\",\"description\":\"Review changed code for reuse, quality, and efficiency\",\"argumentHint\":\"[<target>]\",\"builtin\":true},"
            "{\"name\":\"security-review\",\"description\":\"Complete a security review of pending changes\",\"argumentHint\":\"\",\"builtin\":true},"
            "{\"name\":\"context\",\"description\":\"Show current context usage\",\"argumentHint\":\"\",\"builtin\":true},"
            "{\"name\":\"doctor\",\"description\":\"Health-check your Claude Code setup\",\"argumentHint\":\"\",\"builtin\":true},"
            "{\"name\":\"__remote-workflow\",\"description\":\"Internal server command\",\"argumentHint\":\"\",\"builtin\":true}"
            "]}}}'\n"
            "      exit 0\n"
            "      ;;\n"
            "  esac\n"
            "done\n");
        (void)chmod(mock_claude, 0755);

        write_text_file(mock_codex,
            "#!/bin/sh\n"
            "while IFS= read -r line; do\n"
            "  case \"$line\" in\n"
            "    *'\"method\":\"initialize\"'*)\n"
            "      printf '%s\\n' '{\"id\":1,\"result\":{\"userAgent\":\"mock\"}}'\n"
            "      ;;\n"
            "    *'\"method\":\"skills/list\"'*)\n"
            "      printf '%s\\n' '{\"id\":2,\"result\":{\"data\":[{\"cwd\":\".\",\"skills\":["
            "{\"name\":\"animate\",\"description\":\"Build smooth animations from scratch\",\"path\":\"/tmp/skills/animate/SKILL.md\",\"enabled\":true},"
            "{\"name\":\"rust-review\",\"description\":\"Audit Rust code for idiom and safety\",\"path\":\"/tmp/skills/rust-review/SKILL.md\",\"enabled\":true}"
            "]}]}}'\n"
            "      exit 0\n"
            "      ;;\n"
            "  esac\n"
            "done\n");
        (void)chmod(mock_codex, 0755);

        write_text_file(mock_agy,
            "#!/bin/sh\n"
            "while IFS= read -r line; do\n"
            "  case \"$line\" in\n"
            "    *'\"method\":\"initialize\"'*)\n"
            "      printf '%s\\n' '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":1}}'\n"
            "      ;;\n"
            "    *'\"method\":\"session/new\"'*)\n"
            "      printf '%s\\n' '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"sessionId\":\"agy_ui_1\"}}'\n"
            "      printf '%s\\n' '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"agy_ui_1\",\"update\":{\"sessionUpdate\":\"available_commands_update\",\"availableCommands\":["
            "{\"name\":\"goal\",\"description\":\"Run until the specified goal is completely finished.\"},"
            "{\"name\":\"compact\",\"description\":\"Compact the conversation now to free up context.\"},"
            "{\"name\":\"schedule\",\"description\":\"Run an instruction on a recurring schedule or timer.\"},"
            "{\"name\":\"browser\",\"description\":\"Invoke a browser agent for web tasks.\"},"
            "{\"name\":\"plan\",\"description\":\"Plan carefully before executing a task.\"},"
            "{\"name\":\"grill-me\",\"description\":\"Interview me to align on a plan.\"},"
            "{\"name\":\"teamwork\",\"description\":\"Invoke a team of agents to tackle large projects.\"},"
            "{\"name\":\"learn\",\"description\":\"Capture reusable skills or rules from recent work.\"},"
            "{\"name\":\"boost\",\"description\":\"Invoke the Boost multi-agent orchestrator.\"},"
            "{\"name\":\"animate\",\"description\":\"Build fluid UI transitions and springs.\"}"
            "]}}}'\n"
            "      ;;\n"
            "    *'\"method\":\"session/close\"'*)\n"
            "      exit 0\n"
            "      ;;\n"
            "  esac\n"
            "done\n");
        (void)chmod(mock_agy, 0755);
#endif

        snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin, "%s", mock_claude);
        snprintf(h.chrome.settings.mcode.codex_bin, sizeof h.chrome.settings.mcode.codex_bin, "%s", mock_codex);
        snprintf(h.chrome.settings.mcode.agy_bin, sizeof h.chrome.settings.mcode.agy_bin, "%s", mock_agy);
        h.chrome.settings.mcode.busy_submit_mode = APP_BUSY_SUBMIT_QUEUE;
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);

#ifndef _WIN32
        mcode_command_catalog_refresh(&h.mcode.commands, &h.mcode.cli_status, APP_AGENT_AGY, repo_dir);
        mcode_command_catalog_refresh(&h.mcode.commands, &h.mcode.cli_status, APP_AGENT_CLAUDE, repo_dir);
        mcode_command_catalog_refresh(&h.mcode.commands, &h.mcode.cli_status, APP_AGENT_CODEX, repo_dir);
        for (int w = 0; w < 400 && mcode_command_catalog_is_loading(&h.mcode.commands); ++w) {
            usleep(10000);
            step_frame(&h);
        }
        CHECK(!mcode_command_catalog_is_loading(&h.mcode.commands));
        CHECK(h.mcode.commands.count[APP_AGENT_AGY] == 10);
        CHECK(h.mcode.commands.count[APP_AGENT_CLAUDE] == 6);
        int cx_builtins = mcode_agent_codex_builtin_commands(NULL, 0);
        CHECK(h.mcode.commands.count[APP_AGENT_CODEX] == cx_builtins + 2);
#else
        static const mcode_provider_cmd k_win_agy[] = {
            { "/goal", "Run until the specified goal is completely finished.", "", "" },
            { "/compact", "Compact the conversation now to free up context.", "", "" },
            { "/schedule", "Run an instruction on a recurring schedule or timer.", "", "" },
            { "/browser", "Invoke a browser agent for web tasks.", "", "" },
            { "/plan", "Plan carefully before executing a task.", "", "" },
            { "/grill-me", "Interview me to align on a plan.", "", "" },
            { "/teamwork", "Invoke a team of agents to tackle large projects.", "", "" },
            { "/learn", "Capture reusable skills or rules from recent work.", "", "" },
            { "/boost", "Invoke the Boost multi-agent orchestrator.", "", "" },
            { "/animate", "Build fluid UI transitions and springs.", "", "" },
        };
        static const mcode_provider_cmd k_win_cl[] = {
            { "/code-review", "Review the current diff, PR, or path for bugs and regressions", "[low|medium|high|xhigh|max] [--fix]", "" },
            { "/compact", "Free up context by summarizing the conversation so far", "<optional instructions>", "" },
        };
        mcode_provider_cmd win_cx[24];
        int win_cx_n = mcode_agent_codex_builtin_commands(win_cx, 22);
        win_cx[win_cx_n++] = (mcode_provider_cmd){
            "/animate", "Build smooth animations from scratch", "", "/tmp/skills/animate/SKILL.md"
        };
        win_cx[win_cx_n++] = (mcode_provider_cmd){
            "/rust-review", "Audit Rust code for idiom and safety", "", "/tmp/skills/rust-review/SKILL.md"
        };
        mcode_command_catalog_set(&h.mcode.commands, APP_AGENT_AGY, repo_dir, k_win_agy, 10);
        mcode_command_catalog_set(&h.mcode.commands, APP_AGENT_CLAUDE, repo_dir, k_win_cl, 2);
        mcode_command_catalog_set(&h.mcode.commands, APP_AGENT_CODEX, repo_dir, win_cx, win_cx_n);
#endif

        mcode_project *p0 = mcode_store_find_project_by_path(&h.mcode.store, repo_dir);
        CHECK(p0 != NULL);
        mcode_thread *pt = p0 ? mcode_store_add_thread(&h.mcode.store, p0, "Provider slash test",
                                                       APP_AGENT_AGY, "", false, p0->path, "main") : NULL;
        CHECK(pt != NULL);
        if (pt) {
            snprintf(h.mcode.store.selected_thread_id, sizeof h.mcode.store.selected_thread_id, "%s", pt->id);
            h.mcode.active_tab = -1;
            h.mcode.store.show_diff_panel = false;
            h.mcode.store.show_terminal_panel = false;
            step_frames(&h, 3);

            test_settings_skills(&h);

            /* 1. AGY thread: bare "/" shows AGY's original commands in provider order + sliding window */
            focus_composer_and_type(&h, pt, "/");
            CHECK(h.mcode.chat_autocomplete_open);
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            save_screenshot(&h, "26_slash_provider_agy_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "27_slash_provider_agy_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            for (int k = 0; k < 9; ++k) press_key(&h, CUI_KEY_DOWN, 0);
            CHECK(h.mcode.chat_autocomplete_idx == 9);
            CHECK(h.mcode.chat_autocomplete_scroll == 2);

            /* 2. Tab completes "/goal ", user adds args, Enter sends original "/goal ship v2" to AGY */
            focus_composer_and_type(&h, pt, "/go");
            CHECK(h.mcode.chat_autocomplete_open);
            press_key(&h, CUI_KEY_TAB, 0);
            CHECK_STR(mcode_str_cstr(&pt->composer_draft), "/goal ");
            CHECK(!h.mcode.chat_autocomplete_open);
            type_text(&h, "ship v2");
            CHECK_STR(mcode_str_cstr(&pt->composer_draft), "/goal ship v2");
            press_key(&h, CUI_KEY_ENTER, 0);
            step_frames(&h, 4);
            CHECK_STR(mcode_str_cstr(&pt->composer_draft), "");
            CHECK(pt->turn_count == 1);
            if (pt->turn_count == 1) {
                CHECK_STR(mcode_str_cstr(&pt->turns[0].prompt), "/goal ship v2");
            }
            if (pt->active_run) {
                mcode_agent_destroy_timeout(pt->active_run, 200);
                pt->active_run = NULL;
            }

            /* 3. Switch to Claude Code thread: "/" shows Claude's original commands (not AGY's!) */
            pt->agent = APP_AGENT_CLAUDE;
            step_frames(&h, 2);
            focus_composer_and_type(&h, pt, "/");
            CHECK(h.mcode.chat_autocomplete_open);
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            save_screenshot(&h, "28_slash_provider_claude_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "29_slash_provider_claude_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* AGY-only "/grill-me" must NOT appear on Claude thread */
            focus_composer_and_type(&h, pt, "/grill");
            CHECK(!h.mcode.chat_autocomplete_open);

            /* Clicking "/code-review" sends "/code-review" straight to Claude; clicking "/compact" while busy queues it */
            focus_composer_and_type(&h, pt, "/code-");
            CHECK(h.mcode.chat_autocomplete_open);
            cui_rect cl_row_r = { 0 };
            get_indexed_id(h.ui, 0, "sac-row", &cl_row_r);
            CHECK(cl_row_r.w > 0.0f && cl_row_r.h > 0.0f);
            if (cl_row_r.w > 0.0f) {
                click_rect_center(&h, cl_row_r);
                step_frames(&h, 4);
                CHECK_STR(mcode_str_cstr(&pt->composer_draft), "");
                CHECK(pt->turn_count == 2);
                if (pt->turn_count == 2) {
                    CHECK_STR(mcode_str_cstr(&pt->turns[1].prompt), "/code-review");
                }
            }
            if (pt->active_run) {
                focus_composer_and_type(&h, pt, "/comp");
                CHECK(h.mcode.chat_autocomplete_open);
                press_key(&h, CUI_KEY_ENTER, 0);
                step_frames(&h, 3);
                CHECK_STR(mcode_str_cstr(&pt->composer_draft), "");
                CHECK(pt->queued_count == 1);
                if (pt->queued_count == 1) {
                    CHECK_STR(mcode_str_cstr(&pt->queued_msgs[0].text), "/compact");
                }
                mcode_agent_destroy_timeout(pt->active_run, 200);
                pt->active_run = NULL;
                mcode_thread_queue_clear(pt);
            }

            /* 4. Switch to Codex thread: "/" shows Codex's full native commands + live skills */
            pt->agent = APP_AGENT_CODEX;
            step_frames(&h, 2);
            focus_composer_and_type(&h, pt, "/");
            CHECK(h.mcode.chat_autocomplete_open);
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            save_screenshot(&h, "30_slash_provider_codex_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "31_slash_provider_codex_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Codex mode commands execute natively on Codex thread */
            focus_composer_and_type(&h, pt, "/plan");
            CHECK(h.mcode.chat_autocomplete_open);
            press_key(&h, CUI_KEY_ENTER, 0);
            step_frames(&h, 2);
            CHECK(pt->perm_mode == MCODE_PERM_PLAN);
            CHECK_STR(mcode_str_cstr(&pt->composer_draft), "");

            focus_composer_and_type(&h, pt, "/fast on");
            press_key(&h, CUI_KEY_ENTER, 0);
            step_frames(&h, 2);
            CHECK(pt->speed_mode == MCODE_SPEED_FAST);

            focus_composer_and_type(&h, pt, "/fast off");
            press_key(&h, CUI_KEY_ENTER, 0);
            step_frames(&h, 2);
            CHECK(pt->speed_mode == MCODE_SPEED_STANDARD);

            /* Bare /shell prepares "/shell " in composer so user can type the command */
            focus_composer_and_type(&h, pt, "/sh");
            CHECK(h.mcode.chat_autocomplete_open);
            press_key(&h, CUI_KEY_ENTER, 0);
            step_frames(&h, 2);
            CHECK_STR(mcode_str_cstr(&pt->composer_draft), "/shell ");

            /* Live Codex skills still complete right alongside native commands */
            focus_composer_and_type(&h, pt, "/an");
            CHECK(h.mcode.chat_autocomplete_open);
            press_key(&h, CUI_KEY_TAB, 0);
            CHECK_STR(mcode_str_cstr(&pt->composer_draft), "/animate ");
            mcode_str_clear(&pt->composer_draft);
            step_frames(&h, 1);

            /* 5. Loading indicator renders cleanly when provider catalog is loading and empty */
            free(h.mcode.commands.items[APP_AGENT_CODEX]);
            h.mcode.commands.items[APP_AGENT_CODEX] = NULL;
            h.mcode.commands.count[APP_AGENT_CODEX] = 0;
            h.mcode.commands.loading[APP_AGENT_CODEX] = true;
            focus_composer_and_type(&h, pt, "/");
            CHECK(!h.mcode.chat_autocomplete_open);
            cui_rect load_box = cui_get_rect(h.ui, cui_make_id(h.ui, "slash-ac-box"));
            CHECK(load_box.w > 100.0f && load_box.h > 20.0f);
            h.mcode.commands.loading[APP_AGENT_CODEX] = false;
            mcode_str_clear(&pt->composer_draft);
            step_frames(&h, 1);
        }

        snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin, "%s", prev_claude);
        snprintf(h.chrome.settings.mcode.codex_bin, sizeof h.chrome.settings.mcode.codex_bin, "%s", prev_codex);
        snprintf(h.chrome.settings.mcode.agy_bin, sizeof h.chrome.settings.mcode.agy_bin, "%s", prev_agy);
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);
    }

    /* TEST: Dedicated Background Text Generation popover UI + end-to-end commit msg dispatch */
    {
        h.chrome.settings.mcode.text_gen_agent = APP_TEXT_GEN_FOLLOW_THREAD;
        h.chrome.settings.mcode.text_gen_model[0] = '\0';
        h.chrome.settings_open = true;
        h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 3);

        cui_id set_dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;

        /* Scroll Settings -> General so Background Text Generation is cleanly in view */
        cui_push_id_int(h.ui, (int)set_dlg_id);
        cui_rect page_r = cui_get_rect(h.ui, cui_make_id(h.ui, "settings-page"));
        cui_rect content_r = cui_get_rect(h.ui, cui_make_id(h.ui, "settings-page-content"));
        cui_rect tg_init_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tg-model-btn"));
        if (page_r.h > 80.0f && content_r.h > 0.0f && tg_init_r.h > 0.0f) {
            float target_y = tg_init_r.y - content_r.y - 60.0f;
            if (target_y < 0.0f) target_y = 0.0f;
            cui_scroll_to(h.ui, "settings-page", target_y);
        }
        cui_pop_id(h.ui);
        CHECK(page_r.w > 200.0f && page_r.h > 200.0f);
        step_frames(&h, 6);

        cui_push_id_int(h.ui, (int)set_dlg_id);
        cui_rect tg_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tg-model-btn"));
        cui_id tg_pop_id = cui_make_id(h.ui, "tg-model-picker-pop");
        cui_pop_id(h.ui);
        CHECK(tg_btn_r.w > 120.0f && tg_btn_r.h >= 24.0f);

        if (tg_btn_r.w > 120.0f && tg_btn_r.h >= 24.0f) {
            /* 1. Open popover -> Escape closes only the popover, keeping Settings open */
            click_rect_center(&h, tg_btn_r);
            step_frames(&h, 3);
            cui_push_id_int(h.ui, (int)set_dlg_id);
            CHECK(cui_popover_is_open(h.ui, "tg-model-picker-pop"));
            cui_pop_id(h.ui);
            press_key(&h, CUI_KEY_ESCAPE, 0);
            step_frames(&h, 3);
            CHECK(h.chrome.settings_open);
            cui_push_id_int(h.ui, (int)set_dlg_id);
            CHECK(!cui_popover_is_open(h.ui, "tg-model-picker-pop"));
            cui_pop_id(h.ui);

            /* 2. Reopen popover, switch to Codex rail, pick model + effort, capture dark/light */
            click_rect_center(&h, tg_btn_r);
            step_frames(&h, 3);
            cui_push_id_int(h.ui, (int)set_dlg_id);
            cui_push_id_int(h.ui, (int)tg_pop_id);
            cui_push_id_int(h.ui, (int)APP_AGENT_CODEX);
            cui_rect codex_rail_r = cui_get_rect(h.ui, cui_make_id(h.ui, "prail"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(codex_rail_r.w > 20.0f && codex_rail_r.h > 20.0f);
            if (codex_rail_r.w > 20.0f) {
                click_rect_center(&h, codex_rail_r);
                step_frames(&h, 3);
                CHECK(h.mcode.text_gen_browse_agent == APP_AGENT_CODEX);

                /* Pick first Codex model row (index 0) and Reasoning effort row 2 ("high") */
                cui_push_id_int(h.ui, (int)set_dlg_id);
                cui_push_id_int(h.ui, (int)tg_pop_id);
                cui_push_id_int(h.ui, 0);
                cui_rect codex_m0 = cui_get_rect(h.ui, cui_make_id(h.ui, "mrow"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(codex_m0.w > 60.0f && codex_m0.h >= 24.0f);
                if (codex_m0.w > 60.0f) {
                    click_rect_center(&h, codex_m0);
                    step_frames(&h, 3);
                    CHECK(h.chrome.settings.mcode.text_gen_agent == APP_TEXT_GEN_CODEX);
                    CHECK(h.chrome.settings.mcode.text_gen_model[0] != '\0');
                    /* Popover stays open so Reasoning effort can be chosen immediately */
                    cui_push_id_int(h.ui, (int)set_dlg_id);
                    CHECK(cui_popover_is_open(h.ui, "tg-model-picker-pop"));
                    cui_pop_id(h.ui);

                    cui_push_id_int(h.ui, (int)set_dlg_id);
                    cui_push_id_int(h.ui, (int)tg_pop_id);
                    cui_push_id_int(h.ui, 2);
                    cui_rect codex_eff_r = cui_get_rect(h.ui, cui_make_id(h.ui, "erow"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(codex_eff_r.w > 60.0f && codex_eff_r.h >= 24.0f);
                    if (codex_eff_r.w > 60.0f) {
                        click_rect_center(&h, codex_eff_r);
                        step_frames(&h, 3);
                        CHECK(h.chrome.settings.mcode.text_gen_effort[0] != '\0');
                        check_file_contains(settings_dir, "settings.json", "\"text_gen_agent\": \"codex\"");
                        check_file_contains(settings_dir, "settings.json", "\"text_gen_effort\": \"");
                    }
                }
            }

            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            save_screenshot(&h, "42_settings_text_gen_popover_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "43_settings_text_gen_popover_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* 3. Switch to Claude rail, search "haiku", press Enter, pick effort */
            cui_push_id_int(h.ui, (int)set_dlg_id);
            cui_push_id_int(h.ui, (int)tg_pop_id);
            cui_push_id_int(h.ui, (int)APP_AGENT_CLAUDE);
            cui_rect claude_rail_r = cui_get_rect(h.ui, cui_make_id(h.ui, "prail"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(claude_rail_r.w > 20.0f && claude_rail_r.h > 20.0f);
            if (claude_rail_r.w > 20.0f) {
                click_rect_center(&h, claude_rail_r);
                step_frames(&h, 2);
            }
            cui_push_id_int(h.ui, (int)set_dlg_id);
            cui_push_id_int(h.ui, (int)tg_pop_id);
            cui_rect search_r = cui_get_rect(h.ui, cui_make_id(h.ui, "model-filter"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(search_r.w > 100.0f && search_r.h >= 20.0f);
            if (search_r.w > 100.0f) {
                click_rect_center(&h, search_r);
                step_frames(&h, 1);
                type_text(&h, "haiku");
                step_frames(&h, 2);
                press_key(&h, CUI_KEY_ENTER, 0);
                step_frames(&h, 3);
                CHECK(h.chrome.settings.mcode.text_gen_agent == APP_TEXT_GEN_CLAUDE);
                CHECK_STR(h.chrome.settings.mcode.text_gen_model, "haiku");
                CHECK_STR(h.chrome.settings.mcode.text_gen_effort, "");
                check_file_contains(settings_dir, "settings.json", "\"text_gen_agent\": \"claude\"");
                check_file_contains(settings_dir, "settings.json", "\"text_gen_model\": \"haiku\"");
            }

            /* 4. Switch to Antigravity rail -> Reasoning column shows AGY tiers */
            cui_push_id_int(h.ui, (int)set_dlg_id);
            cui_push_id_int(h.ui, (int)tg_pop_id);
            cui_push_id_int(h.ui, (int)APP_AGENT_AGY);
            cui_rect agy_rail_r = cui_get_rect(h.ui, cui_make_id(h.ui, "prail"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(agy_rail_r.w > 20.0f && agy_rail_r.h > 20.0f);
            if (agy_rail_r.w > 20.0f) {
                click_rect_center(&h, agy_rail_r);
                step_frames(&h, 3);
                CHECK(h.mcode.text_gen_browse_agent == APP_AGENT_AGY);

                /* Filter for "3.8 Flash", submit to pick Low default, then pick Medium in Reasoning column */
                cui_push_id_int(h.ui, (int)set_dlg_id);
                cui_push_id_int(h.ui, (int)tg_pop_id);
                search_r = cui_get_rect(h.ui, cui_make_id(h.ui, "model-filter"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                if (search_r.w > 100.0f) {
                    click_rect_center(&h, search_r);
                    step_frames(&h, 1);
                    type_text(&h, "3.8 Flash");
                    step_frames(&h, 2);
                    press_key(&h, CUI_KEY_ENTER, 0);
                    step_frames(&h, 3);
                    CHECK(h.chrome.settings.mcode.text_gen_agent == APP_TEXT_GEN_AGY);
                    CHECK_STR(h.chrome.settings.mcode.text_gen_model, "gemini-3.8-flash-low");
                    cui_push_id_int(h.ui, (int)set_dlg_id);
                    CHECK(cui_popover_is_open(h.ui, "tg-model-picker-pop"));
                    cui_pop_id(h.ui);

                    /* Click Medium tier (index 1) in Column 3 */
                    cui_push_id_int(h.ui, (int)set_dlg_id);
                    cui_push_id_int(h.ui, (int)tg_pop_id);
                    cui_push_id_int(h.ui, 1);
                    cui_rect med_tier_r = cui_get_rect(h.ui, cui_make_id(h.ui, "vrow"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(med_tier_r.w > 60.0f && med_tier_r.h >= 24.0f);
                    if (med_tier_r.w > 60.0f) {
                        click_rect_center(&h, med_tier_r);
                        step_frames(&h, 3);
                        CHECK_STR(h.chrome.settings.mcode.text_gen_model, "gemini-3.8-flash-medium");
                        check_file_contains(settings_dir, "settings.json",
                                            "\"text_gen_model\": \"gemini-3.8-flash-medium\"");
                    }

                    /* Clear filter so full AGY list + Reasoning column are shown cleanly */
                    h.mcode.text_gen_model_search[0] = '\0';
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 3);
                    save_screenshot(&h, "44_settings_text_gen_agy_popover_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 3);
                    save_screenshot(&h, "45_settings_text_gen_agy_popover_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);

                    /* Close popover and capture closed Settings button state */
                    press_key(&h, CUI_KEY_ESCAPE, 0);
                    step_frames(&h, 3);
                    save_screenshot(&h, "46_settings_text_gen_closed_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 3);
                    save_screenshot(&h, "47_settings_text_gen_closed_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);
                }
            }

            /* 5. Inline custom model ID via search box on Claude rail */
            click_rect_center(&h, tg_btn_r);
            step_frames(&h, 3);
            cui_push_id_int(h.ui, (int)set_dlg_id);
            cui_push_id_int(h.ui, (int)tg_pop_id);
            cui_push_id_int(h.ui, (int)APP_AGENT_CLAUDE);
            claude_rail_r = cui_get_rect(h.ui, cui_make_id(h.ui, "prail"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            if (claude_rail_r.w > 20.0f) {
                click_rect_center(&h, claude_rail_r);
                step_frames(&h, 2);
            }
            cui_push_id_int(h.ui, (int)set_dlg_id);
            cui_push_id_int(h.ui, (int)tg_pop_id);
            search_r = cui_get_rect(h.ui, cui_make_id(h.ui, "model-filter"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            if (search_r.w > 100.0f) {
                click_rect_center(&h, search_r);
                step_frames(&h, 1);
                type_text(&h, "claude-haiku-4-5-20251001");
                step_frames(&h, 2);
                press_key(&h, CUI_KEY_ENTER, 0);
                step_frames(&h, 3);
                CHECK(h.chrome.settings.mcode.text_gen_agent == APP_TEXT_GEN_CLAUDE);
                CHECK_STR(h.chrome.settings.mcode.text_gen_model, "claude-haiku-4-5-20251001");
                check_file_contains(settings_dir, "settings.json",
                                    "\"text_gen_model\": \"claude-haiku-4-5-20251001\"");
            }

            /* 6. Reopen and click "Follow active thread" to reset */
            click_rect_center(&h, tg_btn_r);
            step_frames(&h, 3);
            cui_push_id_int(h.ui, (int)set_dlg_id);
            cui_push_id_int(h.ui, (int)tg_pop_id);
            cui_rect follow_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tg-follow-row"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(follow_r.w > 100.0f && follow_r.h >= 24.0f);
            if (follow_r.w > 100.0f) {
                click_rect_center(&h, follow_r);
                step_frames(&h, 3);
                CHECK(h.chrome.settings.mcode.text_gen_agent == APP_TEXT_GEN_FOLLOW_THREAD);
                CHECK_STR(h.chrome.settings.mcode.text_gen_model, "");
                CHECK_STR(h.chrome.settings.mcode.text_gen_effort, "");
                check_file_contains(settings_dir, "settings.json", "\"text_gen_agent\": \"auto\"");
            }
        }

        h.chrome.settings_open = false;
        step_frames(&h, 2);

#ifndef _WIN32
        /* End-to-end UI dispatch: active Claude thread uses configured Codex text-gen for commit msg */
        {
            char mock_codex[MCODE_PATH_MAX];
            snprintf(mock_codex, sizeof mock_codex, "%s/mock-codex-commit.sh", tmp_base);
            write_text_file(mock_codex,
                "#!/bin/sh\n"
                "cat >/dev/null\n"
                "printf '{\"type\":\"item.completed\",\"item\":{\"type\":\"agent_message\",\"text\":\"chore: generated by codex text-gen\"}}\\n'\n");
            (void)chmod(mock_codex, 0755);

            char prev_codex[sizeof h.chrome.settings.mcode.codex_bin];
            snprintf(prev_codex, sizeof prev_codex, "%s", h.chrome.settings.mcode.codex_bin);
            snprintf(h.chrome.settings.mcode.codex_bin, sizeof h.chrome.settings.mcode.codex_bin,
                     "%s", mock_codex);
            h.chrome.settings.mcode.text_gen_agent = APP_TEXT_GEN_CODEX;
            snprintf(h.chrome.settings.mcode.text_gen_model,
                     sizeof h.chrome.settings.mcode.text_gen_model, "o4-mini");
            mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);

            mcode_thread *sel = mcode_store_selected_thread(&h.mcode.store);
            if (sel) {
                sel->agent = APP_AGENT_CLAUDE;
                snprintf(h.mcode.git_workdir, sizeof h.mcode.git_workdir, "%s", repo_dir);
                h.mcode.sidebar_commit_msg[0] = '\0';
                mcode_ui_start_commit_msg_gen(&h.mcode, h.ui, repo_dir, false,
                                              MCODE_COMMIT_GEN_SIDEBAR);
                CHECK(h.mcode.commit_gen_run != NULL);
                if (h.mcode.commit_gen_run) {
                    CHECK(mcode_agent_commit_msg_agent(h.mcode.commit_gen_run) == APP_AGENT_CODEX);
                    for (int w = 0; w < 200 && h.mcode.commit_gen_run; ++w) {
                        usleep(10000);
                        step_frame(&h);
                    }
                    CHECK(h.mcode.commit_gen_run == NULL);
                    CHECK_STR(h.mcode.sidebar_commit_msg, "chore: generated by codex text-gen");
                }
            }

            snprintf(h.chrome.settings.mcode.codex_bin, sizeof h.chrome.settings.mcode.codex_bin,
                     "%s", prev_codex);
            h.chrome.settings.mcode.text_gen_agent = APP_TEXT_GEN_FOLLOW_THREAD;
            h.chrome.settings.mcode.text_gen_model[0] = '\0';
            mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);
        }

        /* End-to-end UI fallback: failing dedicated Codex model falls back to active Claude thread at low effort */
        {
            char fail_codex[MCODE_PATH_MAX], fb_claude[MCODE_PATH_MAX], fb_claude_args[MCODE_PATH_MAX];
            snprintf(fail_codex, sizeof fail_codex, "%s/mock-codex-fail.sh", tmp_base);
            snprintf(fb_claude, sizeof fb_claude, "%s/mock-claude-fb.sh", tmp_base);
            snprintf(fb_claude_args, sizeof fb_claude_args, "%s/claude-ui-fb.args", tmp_base);
            write_text_file(fail_codex,
                "#!/bin/sh\n"
                "cat >/dev/null\n"
                "echo 'bad dedicated model' >&2\n"
                "exit 1\n");
            (void)chmod(fail_codex, 0755);

            char claude_script[1024];
            snprintf(claude_script, sizeof claude_script,
                "#!/bin/sh\n"
                "printf '%%s\\n' \"$@\" > '%s'\n"
                "cat >/dev/null\n"
                "printf '{\"type\":\"result\",\"result\":\"fix: ui fallback to chat model\"}\\n'\n",
                fb_claude_args);
            write_text_file(fb_claude, claude_script);
            (void)chmod(fb_claude, 0755);

            char prev_codex[sizeof h.chrome.settings.mcode.codex_bin];
            char prev_claude[sizeof h.chrome.settings.mcode.claude_bin];
            snprintf(prev_codex, sizeof prev_codex, "%s", h.chrome.settings.mcode.codex_bin);
            snprintf(prev_claude, sizeof prev_claude, "%s", h.chrome.settings.mcode.claude_bin);
            snprintf(h.chrome.settings.mcode.codex_bin, sizeof h.chrome.settings.mcode.codex_bin,
                     "%s", fail_codex);
            snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin,
                     "%s", fb_claude);
            h.chrome.settings.mcode.text_gen_agent = APP_TEXT_GEN_CODEX;
            snprintf(h.chrome.settings.mcode.text_gen_model,
                     sizeof h.chrome.settings.mcode.text_gen_model, "bad-codex");
            snprintf(h.chrome.settings.mcode.text_gen_effort,
                     sizeof h.chrome.settings.mcode.text_gen_effort, "high");
            mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);

            mcode_thread *sel = mcode_store_selected_thread(&h.mcode.store);
            if (sel) {
                char prev_model[sizeof sel->model];
                snprintf(prev_model, sizeof prev_model, "%s", sel->model);
                sel->agent = APP_AGENT_CLAUDE;
                snprintf(sel->model, sizeof sel->model, "opus");
                snprintf(h.mcode.git_workdir, sizeof h.mcode.git_workdir, "%s", repo_dir);
                h.mcode.sidebar_commit_msg[0] = '\0';
                (void)remove(fb_claude_args);
                mcode_ui_start_commit_msg_gen(&h.mcode, h.ui, repo_dir, false,
                                              MCODE_COMMIT_GEN_SIDEBAR);
                CHECK(h.mcode.commit_gen_run != NULL);
                if (h.mcode.commit_gen_run) {
                    CHECK(mcode_agent_commit_msg_agent(h.mcode.commit_gen_run) == APP_AGENT_CODEX);
                    for (int w = 0; w < 300 && h.mcode.commit_gen_run; ++w) {
                        usleep(10000);
                        step_frame(&h);
                    }
                    CHECK(h.mcode.commit_gen_run == NULL);
                    CHECK_STR(h.mcode.sidebar_commit_msg, "fix: ui fallback to chat model");

                    FILE *af = fopen(fb_claude_args, "rb");
                    CHECK(af != NULL);
                    if (af) {
                        char buf[1024] = "";
                        size_t nr = fread(buf, 1, sizeof buf - 1, af);
                        buf[nr] = '\0';
                        fclose(af);
                        CHECK(strstr(buf, "--model\nopus\n") != NULL);
                        CHECK(strstr(buf, "--effort\nlow\n") != NULL);
                    }
                }
                snprintf(sel->model, sizeof sel->model, "%s", prev_model);
            }

        snprintf(h.chrome.settings.mcode.codex_bin, sizeof h.chrome.settings.mcode.codex_bin,
                     "%s", prev_codex);
            snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin,
                     "%s", prev_claude);
            h.chrome.settings.mcode.text_gen_agent = APP_TEXT_GEN_FOLLOW_THREAD;
            h.chrome.settings.mcode.text_gen_model[0] = '\0';
            h.chrome.settings.mcode.text_gen_effort[0] = '\0';
            mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);
        }
#endif
    }

    /* TEST 22: External Editor settings UI and shortcut/context-menu launch */
    {
        char editor_repo[MCODE_PATH_MAX];
        char err[256] = "";
        make_temp_dir(editor_repo, sizeof editor_repo, "ui-editor");
        const char *cfg_name[] = { "git", "config", "user.name", "Mcode UI", NULL };
        const char *cfg_mail[] = { "git", "config", "user.email", "ui@mcode.local", NULL };
        CHECK(mcode_git_init_repo(editor_repo, err, sizeof err));
        CHECK(run_git(editor_repo, cfg_name));
        CHECK(run_git(editor_repo, cfg_mail));
        CHECK(mcode_file_write(editor_repo, "clean.c", "int clean = 1;\n", 15, err, sizeof err));
        CHECK(mcode_git_commit_all(editor_repo, "initial commit", err, sizeof err));

        h.mcode.store.show_diff_panel = true;
        h.mcode.store.show_terminal_panel = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        mcode_project *ep = mcode_ui_add_project_and_open(&h.mcode, h.ui, editor_repo, "EditorDemo");
        CHECK(ep != NULL);
        mcode_ui_refresh_workspace_git(&h.mcode);
        step_frames(&h, 3);

        /* 1. Settings -> General: External Editor selector & Custom command input */
        h.chrome.settings.mcode.external_editor = APP_EDITOR_AUTO;
        h.chrome.settings.mcode.external_editor_cmd[0] = '\0';
        h.chrome.settings_open = true;
        h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
        step_frames(&h, 3);

        cui_id set_dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
        cui_push_id_int(h.ui, (int)set_dlg_id);
        cui_rect page_r = cui_get_rect(h.ui, cui_make_id(h.ui, "settings-page"));
        cui_pop_id(h.ui);
        if (page_r.w > 200.0f && page_r.h > 200.0f) {
            cui_input_mouse_move(h.ui, page_r.x + page_r.w * 0.5f, page_r.y + page_r.h * 0.5f);
            step_frame(&h);
            for (int si = 0; si < 9; ++si) {
                cui_input_scroll(h.ui, 0.0f, -6.0f);
                step_frame(&h);
            }
            step_frames(&h, 2);
        }

        cui_push_id_int(h.ui, (int)set_dlg_id);
        cui_rect ed_sel_r = cui_get_rect(h.ui, cui_make_id(h.ui, "external-editor"));
        cui_pop_id(h.ui);
        CHECK(ed_sel_r.w > 120.0f && ed_sel_r.h >= 24.0f);

        /* Switch to Custom via keyboard navigation on the select widget */
        if (ed_sel_r.w > 120.0f && ed_sel_r.h >= 24.0f) {
            click_rect_center(&h, ed_sel_r);
            step_frames(&h, 2);
            for (int k = 0; k < 5; ++k) press_key(&h, CUI_KEY_DOWN, 0);
            press_key(&h, CUI_KEY_ENTER, 0);
            step_frames(&h, 3);
            CHECK(h.chrome.settings.mcode.external_editor == APP_EDITOR_CUSTOM);
            check_file_contains(settings_dir, "settings.json", "\"external_editor\": \"custom\"");

            /* Capture Settings -> General showing External Editor (Custom command visible) */
            cui_input_mouse_move(h.ui, 40.0f, 40.0f);
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            save_screenshot(&h, "48_settings_external_editor_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "49_settings_external_editor_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
        }

        h.chrome.settings_open = false;
        step_frames(&h, 2);

#ifndef _WIN32
        /* 2. End-to-end Open in External Editor via shortcut (Cmd+Shift+E) & chat file context menu */
        {
            char mock_ed[MCODE_PATH_MAX], ed_log[MCODE_PATH_MAX];
            snprintf(mock_ed, sizeof mock_ed, "%s/mock-ext-editor.sh", tmp_base);
            snprintf(ed_log, sizeof ed_log, "%s/ext-editor-call.txt", tmp_base);
            char script_buf[1024];
            snprintf(script_buf, sizeof script_buf,
                "#!/bin/sh\n"
                "printf '%%s\\n' \"$@\" > '%s.tmp' && mv '%s.tmp' '%s'\n",
                ed_log, ed_log, ed_log);
            write_text_file(mock_ed, script_buf);
            (void)chmod(mock_ed, 0755);

            h.chrome.settings.mcode.external_editor = APP_EDITOR_CUSTOM;
            snprintf(h.chrome.settings.mcode.external_editor_cmd,
                     sizeof h.chrome.settings.mcode.external_editor_cmd,
                     "'%s' --target {path} --line {line}", mock_ed);
            step_frames(&h, 2);

            /* 2a. On Chat tab, Cmd+Shift+E opens the active workspace folder */
            h.mcode.active_tab = -1;
            (void)remove(ed_log);
            uint64_t seq_ed = h.chrome.last_notify_seq;
            press_key(&h, CUI_KEY_E, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
            step_frames(&h, 2);
            CHECK(h.chrome.last_notify_seq > seq_ed);
            CHECK_STR(h.chrome.last_notify_message, "Opened in External Editor.");
            bool got_dir = false;
            for (int w = 0; w < 200; ++w) {
                char *txt = read_text_file(ed_log);
                if (txt) {
                    CHECK(strstr(txt, editor_repo) != NULL);
                    free(txt);
                    got_dir = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(got_dir);

            /* 2b. On an active File tab, Cmd+Shift+E opens that exact file */
            mcode_ui_open_file_preview(&h.mcode, h.ui, editor_repo, "clean.c");
            step_frames(&h, 2);
            CHECK(h.mcode.active_tab >= 0);
            (void)remove(ed_log);
            press_key(&h, CUI_KEY_E, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
            step_frames(&h, 2);
            bool got_file = false;
            for (int w = 0; w < 200; ++w) {
                char *txt = read_text_file(ed_log);
                if (txt) {
                    CHECK(strstr(txt, "clean.c") != NULL);
                    free(txt);
                    got_file = true;
                    break;
                }
                usleep(10000);
            }
            CHECK(got_file);

            /* 2c. Chat file link context menu opens file with line number 42 */
            char clean_full[MCODE_PATH_MAX + 32];
            snprintf(clean_full, sizeof clean_full, "%s/clean.c", editor_repo);
            cui_input_mouse_move(h.ui, 420.0f, 260.0f);
            step_frame(&h);
            CHECK(mcode_ui_open_chat_file_context_menu(&h.mcode, h.ui, clean_full, editor_repo,
                                                       42, false, "clean.c:42"));
            step_frames(&h, 3);
            cui_rect ctx_ed_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-editor"));
            CHECK(ctx_ed_r.w > 100.0f && ctx_ed_r.h >= 20.0f);

            /* Capture dark & light screenshots with VS Code preset label visible on toolbar & context menu */
            h.chrome.settings.mcode.external_editor = APP_EDITOR_VSCODE;
            step_frames(&h, 3);
            save_screenshot(&h, "50_editor_ctx_menu_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "51_editor_ctx_menu_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            h.chrome.settings.mcode.external_editor = APP_EDITOR_CUSTOM;
            step_frames(&h, 2);

            if (ctx_ed_r.w > 100.0f && ctx_ed_r.h >= 20.0f) {
                (void)remove(ed_log);
                click_rect_center(&h, ctx_ed_r);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                bool got_line = false;
                for (int w = 0; w < 200; ++w) {
                    char *txt = read_text_file(ed_log);
                    if (txt) {
                        CHECK(strstr(txt, "clean.c") != NULL);
                        CHECK(strstr(txt, "--line\n42\n") != NULL);
                        free(txt);
                        got_line = true;
                        break;
                    }
                    usleep(10000);
                }
                CHECK(got_line);
            }
        }
#endif

        h.chrome.settings.mcode.external_editor = APP_EDITOR_AUTO;
        h.chrome.settings.mcode.external_editor_cmd[0] = '\0';
        step_frames(&h, 2);
    }

    /* TEST 27: Cross-thread attention bar, hotkey cycling, inline approval/question popover,
     *          sidebar question badge, and unsaved-tab guard */
    {
        /* 0. Idle workspace: pill is hidden and active counts are 0 */
        int rc0 = -1, wc0 = -1;
        mcode_ui_count_active_runs(&h.mcode.store, &rc0, &wc0);
        CHECK(rc0 == 0 && wc0 == 0);
        CHECK(mcode_ui_find_next_attention_thread(&h.mcode.store,
                                                  h.mcode.store.selected_thread_id, false) == -1);
        cui_push_id(h.ui, "mcode-status");
        cui_rect idle_pill_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-attention-pill"));
        cui_pop_id(h.ui);
        if (idle_pill_r.w > 0.0f && idle_pill_r.h > 0.0f) {
            /* CUI retains hoverable card rects up to 300 frames until state GC;
             * verify an unrendered stale rect from an earlier test does not respond. */
            click_rect_center(&h, idle_pill_r);
            step_frames(&h, 2);
            cui_push_id(h.ui, "mcode-status");
            bool idle_open = cui_popover_is_open(h.ui, "mcode-attention-pop");
            /* Clean up if another status-bar item (e.g. a missing-CLI badge) occupies that slot. */
            cui_popover_close(h.ui, "mcode-usage-pop");
            cui_pop_id(h.ui);
            CHECK(!idle_open);
            h.chrome.settings_open = false;
            step_frames(&h, 2);
        }

        char attn_cli[MCODE_PATH_MAX];
        char attn_log[MCODE_PATH_MAX];
        snprintf(attn_log, sizeof attn_log, "%s/attn_stdin.log", tmp_base);
        (void)remove(attn_log);
#ifdef _WIN32
        snprintf(attn_cli, sizeof attn_cli, "%s/mock-attn-claude.cmd", tmp_base);
        write_text_file(attn_cli, "@more >nul\r\n");
#else
        snprintf(attn_cli, sizeof attn_cli, "%s/mock-attn-claude.sh", tmp_base);
        char script[2048];
        snprintf(script, sizeof script,
                 "#!/bin/sh\n"
                 "printf 'ARGV: %%s\\n' \"$*\" >> '%s'\n"
                 "while IFS= read -r line; do\n"
                 "  printf '%%s\\n' \"$line\" >> '%s'\n"
                 "  case \"$line\" in\n"
                 "    *NEED_APPROVAL*)\n"
                 "      printf '{\"type\":\"control_request\",\"request_id\":\"req_appr_1\",\"request\":{\"subtype\":\"can_use_tool\",\"tool_name\":\"Bash\",\"decision_reason\":\"Run build and test suite\",\"input\":{\"command\":\"cmake --build build && ctest --test-dir build\"}}}\\n'\n"
                 "      ;;\n"
                 "    *NEED_QUESTION*)\n"
                 "      printf '{\"type\":\"control_request\",\"request_id\":\"req_q_1\",\"request\":{\"subtype\":\"can_use_tool\",\"tool_name\":\"AskUserQuestion\",\"input\":{\"questions\":[{\"header\":\"Storage\",\"question\":\"Which storage backend should this module use?\",\"options\":[{\"label\":\"SQLite\",\"description\":\"Embedded local file\"},{\"label\":\"PostgreSQL\",\"description\":\"Client-server DB\"}]}]}}}\\n'\n"
                 "      ;;\n"
                 "  esac\n"
                 "done\n",
                 attn_log, attn_log);
        write_text_file(attn_cli, script);
        (void)chmod(attn_cli, 0755);
#endif

        char prev_claude[sizeof h.chrome.settings.mcode.claude_bin];
        snprintf(prev_claude, sizeof prev_claude, "%s", h.chrome.settings.mcode.claude_bin);
        snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin,
                 "%s", attn_cli);
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);

        mcode_project *ap = mcode_store_find_project(&h.mcode.store, h.mcode.store.selected_project_id);
        if (!ap && h.mcode.store.project_count > 0) ap = &h.mcode.store.projects[0];
        CHECK(ap != NULL);
        if (ap) {
            char proj_id[MCODE_ID_MAX];
            snprintf(proj_id, sizeof proj_id, "%s", ap->id);

            mcode_thread *ta = mcode_store_add_thread(&h.mcode.store, ap, "Refactor API Client",
                                                      APP_AGENT_CLAUDE, "", false, ap->path, "main");
            ap = mcode_store_find_project(&h.mcode.store, proj_id);
            mcode_thread *tb = ap ? mcode_store_add_thread(&h.mcode.store, ap, "Fix Build Pipeline",
                                                           APP_AGENT_CLAUDE, "", false, ap->path, "fix-ci") : NULL;
            ap = mcode_store_find_project(&h.mcode.store, proj_id);
            mcode_thread *tc = ap ? mcode_store_add_thread(&h.mcode.store, ap, "Choose Cache Layer",
                                                           APP_AGENT_CLAUDE, "", false, ap->path, "cache-opt") : NULL;
            CHECK(ta != NULL && tb != NULL && tc != NULL);
            if (ta && tb && tc) {
                char tid_a[MCODE_ID_MAX], tid_b[MCODE_ID_MAX], tid_c[MCODE_ID_MAX];
                snprintf(tid_a, sizeof tid_a, "%s", ta->id);
                snprintf(tid_b, sizeof tid_b, "%s", tb->id);
                snprintf(tid_c, sizeof tid_c, "%s", tc->id);
                tb->is_worktree = true;
                tc->is_worktree = true;

                h.mcode.store.show_sidebar = true;
                h.mcode.store.show_diff_panel = false;
                h.mcode.store.show_terminal_panel = false;
                mcode_ui_select_thread(&h.mcode, tid_a);
                step_frames(&h, 2);

                ta = mcode_store_find_thread(&h.mcode.store, tid_a);
                tb = mcode_store_find_thread(&h.mcode.store, tid_b);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                mcode_ui_send_prompt_ex(&h.mcode, h.ui, ta, "JUST_RUN background refactor", NULL, 0);
                tb = mcode_store_find_thread(&h.mcode.store, tid_b);
                mcode_ui_send_prompt_ex(&h.mcode, h.ui, tb, "NEED_APPROVAL verify tests", NULL, 0);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                mcode_ui_send_prompt_ex(&h.mcode, h.ui, tc, "NEED_QUESTION pick storage", NULL, 0);

#ifdef _WIN32
                step_frames(&h, 4);
                tb = mcode_store_find_thread(&h.mcode.store, tid_b);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                if (tb) {
                    tb->pending_approval.active = true;
                    snprintf(tb->pending_approval.title, sizeof tb->pending_approval.title, "Allow Bash?");
                    snprintf(tb->pending_approval.tool_name, sizeof tb->pending_approval.tool_name, "Bash");
                    snprintf(tb->pending_approval.command, sizeof tb->pending_approval.command,
                             "cmake --build build && ctest --test-dir build");
                }
                if (tc) {
                    tc->pending_question.active = true;
                    tc->pending_question.count = 1;
                    snprintf(tc->pending_question.items[0].header, sizeof tc->pending_question.items[0].header, "Storage");
                    snprintf(tc->pending_question.items[0].question, sizeof tc->pending_question.items[0].question,
                             "Which storage backend should this module use?");
                }
#else
                for (int w = 0; w < 150; ++w) {
                    step_frame(&h);
                    tb = mcode_store_find_thread(&h.mcode.store, tid_b);
                    tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                    if (tb && tb->pending_approval.active &&
                        tc && tc->pending_question.active && tc->pending_question.count > 0) {
                        break;
                    }
                    usleep(10000);
                }
#endif
                step_frames(&h, 3);

                /* 1. Verify active counts (3 running, 2 waiting) and visible bottom-bar left pill */
                int rc = 0, wc = 0;
                mcode_ui_count_active_runs(&h.mcode.store, &rc, &wc);
                CHECK(rc == 3 && wc == 2);
                cui_push_id(h.ui, "mcode-status");
                cui_rect pill_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-attention-pill"));
                cui_rect usage_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-usage-track"));
                cui_pop_id(h.ui);
                CHECK(pill_r.w > 80.0f && pill_r.h >= 20.0f);
                CHECK(pill_r.y > 700.0f && pill_r.x < 500.0f);
                CHECK(usage_r.w > 0.0f && usage_r.x + usage_r.w <= pill_r.x);

                /* Sidebar renders status glyphs for both approval (tb) and question (tc) threads */
                cui_push_id(h.ui, proj_id);
                cui_push_id(h.ui, tid_b);
                cui_rect tb_glyph = cui_get_rect(h.ui, cui_make_id(h.ui, "tglyph"));
                cui_pop_id(h.ui);
                cui_push_id(h.ui, tid_c);
                cui_rect tc_glyph = cui_get_rect(h.ui, cui_make_id(h.ui, "tglyph"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(tb_glyph.w >= 13.5f && tc_glyph.w >= 13.5f);

                /* 2. Hotkey Cmd/Ctrl+Shift+J cycles A -> B (approval) -> C (question) -> wraps to B */
                CHECK_STR(h.mcode.store.selected_thread_id, tid_a);
                press_key(&h, CUI_KEY_J, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
                step_frames(&h, 2);
                CHECK_STR(h.mcode.store.selected_thread_id, tid_b);
                CHECK(h.mcode.active_tab == -1);

                /* From an inspector tab on waiting thread B, hotkey first returns to B's Chat tab */
                ap = mcode_store_find_project(&h.mcode.store, proj_id);
                if (ap) mcode_ui_open_file_preview(&h.mcode, h.ui, ap->path, "clean.c");
                step_frames(&h, 2);
                CHECK(h.mcode.tab_count > 0 && h.mcode.active_tab >= 0);
                if (h.mcode.tab_count > 0) {
                    press_key(&h, CUI_KEY_J, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
                    step_frames(&h, 2);
                    CHECK_STR(h.mcode.store.selected_thread_id, tid_b);
                    CHECK(h.mcode.active_tab == -1);
                }

                /* Next press advances from B to C (question), then wraps back to B */
                press_key(&h, CUI_KEY_J, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
                step_frames(&h, 2);
                CHECK_STR(h.mcode.store.selected_thread_id, tid_c);
                press_key(&h, CUI_KEY_J, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
                step_frames(&h, 2);
                CHECK_STR(h.mcode.store.selected_thread_id, tid_b);

                /* 3. Switch back to Thread A, open Attention Popover, inspect Dark & Light renders */
                mcode_ui_select_thread(&h.mcode, tid_a);
                step_frames(&h, 3);
                cui_push_id(h.ui, "mcode-status");
                pill_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-attention-pill"));
                cui_pop_id(h.ui);
                click_rect_center(&h, pill_r);
                step_frames(&h, 4);
                cui_push_id(h.ui, "mcode-status");
                bool attn_open = cui_popover_is_open(h.ui, "mcode-attention-pop");
                cui_id pop_id = cui_make_id(h.ui, "mcode-attention-pop");
                cui_pop_id(h.ui);
                CHECK(attn_open);

                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 3);
                save_screenshot(&h, "52_attention_popover_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "53_attention_popover_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* 4. Click inline Approve on Thread B inside popover while staying on Thread A */
                cui_push_id(h.ui, "mcode-status");
                cui_push_id_int(h.ui, (int)pop_id);
                cui_push_id(h.ui, tid_b);
                cui_rect approve_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Approve###attn-approve"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(approve_r.w > 40.0f && approve_r.h >= 20.0f);
                if (approve_r.w > 0.0f) {
                    click_rect_center(&h, approve_r);
                    step_frames(&h, 3);
                }
                tb = mcode_store_find_thread(&h.mcode.store, tid_b);
                CHECK(tb && !tb->pending_approval.active);
                CHECK_STR(h.mcode.store.selected_thread_id, tid_a);
                cui_push_id(h.ui, "mcode-status");
                attn_open = cui_popover_is_open(h.ui, "mcode-attention-pop");
                cui_pop_id(h.ui);
                CHECK(attn_open);
                mcode_ui_count_active_runs(&h.mcode.store, &rc, &wc);
                CHECK(rc == 3 && wc == 1);
#ifndef _WIN32
                {
                    bool saw_allow = false;
                    bool saw_stdio_flag = false;
                    for (int w = 0; w < 100; ++w) {
                        char *txt = read_text_file(attn_log);
                        if (txt) {
                            if (strstr(txt, "--permission-prompt-tool stdio")) {
                                saw_stdio_flag = true;
                            }
                            if (strstr(txt, "\"req_appr_1\"") && strstr(txt, "\"allow\"")) {
                                saw_allow = true;
                            }
                            free(txt);
                            if (saw_allow && saw_stdio_flag) break;
                        }
                        usleep(10000);
                    }
                    CHECK(saw_stdio_flag);
                    CHECK(saw_allow);
                }
#endif

                /* 5. Click Answer on Thread C inside popover -> jumps to Thread C and closes popover */
                cui_push_id(h.ui, "mcode-status");
                cui_push_id_int(h.ui, (int)pop_id);
                cui_push_id(h.ui, tid_c);
                cui_rect answer_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Answer###attn-answer"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(answer_r.w > 40.0f && answer_r.h >= 20.0f);
                if (answer_r.w > 0.0f) {
                    click_rect_center(&h, answer_r);
                    step_frames(&h, 3);
                }
                CHECK_STR(h.mcode.store.selected_thread_id, tid_c);
                cui_push_id(h.ui, "mcode-status");
                attn_open = cui_popover_is_open(h.ui, "mcode-attention-pop");
                cui_pop_id(h.ui);
                CHECK(!attn_open);

                /* 6. Cmd/Ctrl+Shift+J jumps cleanly to next attention thread while preserving dirty tab in worktree */
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                if (tc && tc->active_run) {
                    mcode_agent_respond_question(tc->active_run, tc, false);
                }
                step_frames(&h, 2);
                ap = mcode_store_find_project(&h.mcode.store, proj_id);
                if (ap) mcode_ui_open_file_preview(&h.mcode, h.ui, ap->path, "clean.c");
                step_frames(&h, 2);
                CHECK(h.mcode.tab_count > 0);
                if (h.mcode.tab_count > 0) {
                    h.mcode.tabs[0].dirty = true;
                    h.mcode.active_tab = -1;
                    step_frames(&h, 2);
                    press_key(&h, CUI_KEY_J, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
                    step_frames(&h, 2);
                    CHECK(!h.mcode.unsaved_dialog_open);
                    CHECK(strcmp(h.mcode.store.selected_thread_id, tid_c) != 0);
                    CHECK(h.mcode.active_tab == -1);
                    /* Switching back to tc restores its dirty clean.c tab */
                    mcode_ui_select_thread(&h.mcode, tid_c);
                    step_frames(&h, 2);
                    CHECK(h.mcode.tab_count > 0 && h.mcode.tabs[0].dirty);
                    h.mcode.tabs[0].dirty = false;
                    mcode_ui_close_inspector(&h.mcode);
                    step_frames(&h, 2);
                }

                /* Clean up running mock threads and verify pill is no longer active/clickable */
                ta = mcode_store_find_thread(&h.mcode.store, tid_a);
                tb = mcode_store_find_thread(&h.mcode.store, tid_b);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                if (ta && ta->active_run) mcode_ui_stop_thread(&h.mcode, h.ui, ta);
                if (tb && tb->active_run) mcode_ui_stop_thread(&h.mcode, h.ui, tb);
                if (tc && tc->active_run) mcode_ui_stop_thread(&h.mcode, h.ui, tc);
                for (int w = 0; w < 150; ++w) {
                    step_frame(&h);
                    mcode_ui_count_active_runs(&h.mcode.store, &rc, &wc);
                    if (rc == 0) break;
#ifdef _WIN32
                    Sleep(10);
#else
                    usleep(10000);
#endif
                }
                step_frames(&h, 3);
                mcode_ui_count_active_runs(&h.mcode.store, &rc, &wc);
                CHECK(rc == 0 && wc == 0);
                /* Clicking the former pill location does nothing because the pill is not rendered */
                click_rect_center(&h, pill_r);
                step_frames(&h, 2);
                cui_push_id(h.ui, "mcode-status");
                attn_open = cui_popover_is_open(h.ui, "mcode-attention-pop");
                cui_pop_id(h.ui);
                CHECK(!attn_open);
            }
        }

        snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin,
                 "%s", prev_claude);
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);
        step_frames(&h, 2);
    }

    /* TEST 28: Antigravity ACP elicitation/create interactive question card (single + multi + other + dismiss) */
    {
        char agy_cli[MCODE_PATH_MAX];
        char agy_log[MCODE_PATH_MAX];
        snprintf(agy_log, sizeof agy_log, "%s/agy_elicit_stdin.log", tmp_base);
        (void)remove(agy_log);
#ifdef _WIN32
        snprintf(agy_cli, sizeof agy_cli, "%s/mock-agy-elicit.cmd", tmp_base);
        write_text_file(agy_cli, "@more >nul\r\n");
#else
        snprintf(agy_cli, sizeof agy_cli, "%s/mock-agy-elicit.sh", tmp_base);
        char script[4096];
        snprintf(script, sizeof script,
                 "#!/bin/sh\n"
                 "if [ \"$1\" = \"--version\" ]; then echo '1.5.20'; exit 0; fi\n"
                 "while IFS= read -r line; do\n"
                 "  printf '%%s\\n' \"$line\" >> '%s'\n"
                 "  case \"$line\" in\n"
                 "    *'\"method\":\"initialize\"'*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":1}}\\n'\n"
                 "      ;;\n"
                 "    *'\"method\":\"session/new\"'*|*'\"method\":\"session/load\"'*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"sessionId\":\"ses_elicit_1\"}}\\n'\n"
                 "      ;;\n"
                 "    *'\"method\":\"session/prompt\"'*DISMISS_ME*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":\"elicit_2\",\"method\":\"elicitation/create\",\"params\":{\"sessionId\":\"ses_elicit_1\",\"toolCallId\":\"call_q2\",\"mode\":\"form\",\"message\":\"The agent has a question.\",\"requestedSchema\":{\"type\":\"object\",\"properties\":{\"q1\":{\"type\":\"string\",\"title\":\"Pick one to dismiss:\",\"oneOf\":[{\"const\":\"1\",\"title\":\"Alpha\"},{\"const\":\"2\",\"title\":\"Beta\"}]},\"q1_other\":{\"type\":\"string\",\"title\":\"Other\"}}}}}\\n'\n"
                 "      ;;\n"
                 "    *'\"method\":\"session/prompt\"'*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"ses_elicit_1\",\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"call_q1\",\"name\":\"ask_question\",\"title\":\"Run ask_question\",\"status\":\"in_progress\",\"rawInput\":{\"questions\":[{\"question\":\"Which option would you like to go with?\",\"is_multi_select\":false,\"options\":[\"(Recommended) Turn test.html into an interactive mini-app\",\"Style test.html into a responsive landing page\"]}]}}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":\"elicit_1\",\"method\":\"elicitation/create\",\"params\":{\"sessionId\":\"ses_elicit_1\",\"toolCallId\":\"call_q1\",\"mode\":\"form\",\"message\":\"The agent has 2 questions.\",\"requestedSchema\":{\"type\":\"object\",\"properties\":{\"q1\":{\"type\":\"string\",\"title\":\"Which option would you like to go with?\",\"oneOf\":[{\"const\":\"1\",\"title\":\"(Recommended) Turn test.html into an interactive mini-app\"},{\"const\":\"2\",\"title\":\"Style test.html into a responsive landing page\"}]},\"q1_other\":{\"type\":\"string\",\"title\":\"Other\"},\"q2\":{\"type\":\"array\",\"title\":\"Include extras?\",\"items\":{\"anyOf\":[{\"const\":\"1\",\"title\":\"Dark/light theme toggle\"},{\"const\":\"2\",\"title\":\"Automated smoke test\"}]}},\"q2_other\":{\"type\":\"string\",\"title\":\"Other\"}}}}}\\n'\n"
                 "      ;;\n"
                 "    *'\"id\":\"elicit_1\"'*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"ses_elicit_1\",\"update\":{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"call_q1\",\"name\":\"ask_question\",\"status\":\"completed\"}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"ses_elicit_1\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"Proceeding with your selected options.\"}}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":{\"stopReason\":\"end_turn\"}}\\n'\n"
                 "      ;;\n"
                 "    *'\"id\":\"elicit_2\"'*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"ses_elicit_1\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"Question dismissed.\"}}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":{\"stopReason\":\"end_turn\"}}\\n'\n"
                 "      ;;\n"
                 "  esac\n"
                 "done\n",
                 agy_log);
        write_text_file(agy_cli, script);
        (void)chmod(agy_cli, 0755);
#endif

        char prev_agy[sizeof h.chrome.settings.mcode.agy_bin];
        snprintf(prev_agy, sizeof prev_agy, "%s", h.chrome.settings.mcode.agy_bin);
        snprintf(h.chrome.settings.mcode.agy_bin, sizeof h.chrome.settings.mcode.agy_bin,
                 "%s", agy_cli);
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);

        mcode_project *ap = mcode_store_find_project(&h.mcode.store, h.mcode.store.selected_project_id);
        if (!ap && h.mcode.store.project_count > 0) ap = &h.mcode.store.projects[0];
        CHECK(ap != NULL);
        if (ap) {
            mcode_thread *tq = mcode_store_add_thread(&h.mcode.store, ap, "AGY Elicitation",
                                                      APP_AGENT_AGY, "", false, ap->path, "main");
            CHECK(tq != NULL);
            if (tq) {
                char tid_q[MCODE_ID_MAX];
                snprintf(tid_q, sizeof tid_q, "%s", tq->id);
                mcode_ui_select_thread(&h.mcode, tid_q);
                step_frames(&h, 2);

                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                mcode_ui_send_prompt_ex(&h.mcode, h.ui, tq, "recommend me options", NULL, 0);

#ifdef _WIN32
                step_frames(&h, 4);
                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                if (tq) {
                    tq->pending_question.active = true;
                    tq->pending_question.count = 2;
                    snprintf(tq->pending_question.items[0].id, sizeof tq->pending_question.items[0].id, "q1");
                    snprintf(tq->pending_question.items[0].other_id, sizeof tq->pending_question.items[0].other_id, "q1_other");
                    snprintf(tq->pending_question.items[0].question, sizeof tq->pending_question.items[0].question,
                             "Which option would you like to go with?");
                    tq->pending_question.items[0].allow_other = true;
                    tq->pending_question.items[0].option_count = 2;
                    snprintf(tq->pending_question.items[0].options[0].label, sizeof tq->pending_question.items[0].options[0].label,
                             "(Recommended) Turn test.html into an interactive mini-app");
                    snprintf(tq->pending_question.items[0].options[0].value, sizeof tq->pending_question.items[0].options[0].value, "1");
                    snprintf(tq->pending_question.items[0].options[1].label, sizeof tq->pending_question.items[0].options[1].label,
                             "Style test.html into a responsive landing page");
                    snprintf(tq->pending_question.items[0].options[1].value, sizeof tq->pending_question.items[0].options[1].value, "2");
                    snprintf(tq->pending_question.items[1].id, sizeof tq->pending_question.items[1].id, "q2");
                    snprintf(tq->pending_question.items[1].other_id, sizeof tq->pending_question.items[1].other_id, "q2_other");
                    snprintf(tq->pending_question.items[1].question, sizeof tq->pending_question.items[1].question,
                             "Include extras?");
                    tq->pending_question.items[1].multi_select = true;
                    tq->pending_question.items[1].allow_other = true;
                    tq->pending_question.items[1].option_count = 2;
                    snprintf(tq->pending_question.items[1].options[0].label, sizeof tq->pending_question.items[1].options[0].label,
                             "Dark/light theme toggle");
                    snprintf(tq->pending_question.items[1].options[0].value, sizeof tq->pending_question.items[1].options[0].value, "1");
                    snprintf(tq->pending_question.items[1].options[1].label, sizeof tq->pending_question.items[1].options[1].label,
                             "Automated smoke test");
                    snprintf(tq->pending_question.items[1].options[1].value, sizeof tq->pending_question.items[1].options[1].value, "2");
                }
#else
                for (int w = 0; w < 150; ++w) {
                    step_frame(&h);
                    tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                    if (tq && tq->pending_question.active && tq->pending_question.count == 2) {
                        break;
                    }
                    usleep(10000);
                }
#endif
                step_frames(&h, 4);
                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                CHECK(tq && tq->pending_question.active && tq->pending_question.count == 2);

                /* Locate question card and option controls inside the active turn scope */
                cui_push_id(h.ui, "thread-transcript");
                cui_push_id(h.ui, tid_q);
                cui_push_id_int(h.ui, 0);
                cui_rect qcard_r = cui_get_rect(h.ui, cui_make_id(h.ui, "question-card"));
                cui_push_id_int(h.ui, 0);
                cui_push_id_int(h.ui, 0);
                cui_rect q1_opt0_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qopt"));
                cui_pop_id(h.ui);
                cui_push_id_int(h.ui, 1);
                cui_rect q1_opt1_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qopt"));
                cui_pop_id(h.ui);
                cui_rect q1_other_r = cui_get_rect(h.ui, cui_make_id(h.ui, "q-other"));
                cui_pop_id(h.ui);
                cui_push_id_int(h.ui, 1);
                cui_push_id_int(h.ui, 0);
                cui_rect q2_opt0_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qopt"));
                cui_pop_id(h.ui);
                cui_push_id_int(h.ui, 1);
                cui_rect q2_opt1_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qopt"));
                cui_pop_id(h.ui);
                cui_rect q2_other_r = cui_get_rect(h.ui, cui_make_id(h.ui, "q-other"));
                cui_pop_id(h.ui);
                cui_rect submit_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Submit Answer"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);

                CHECK(qcard_r.w > 200.0f && qcard_r.h > 120.0f);
                CHECK(q1_opt0_r.w > 100.0f && q1_opt1_r.w > 100.0f && q1_other_r.w > 100.0f);
                CHECK(q2_opt0_r.w > 100.0f && q2_opt1_r.w > 100.0f && q2_other_r.w > 100.0f);
                CHECK(submit_r.w > 60.0f && submit_r.h >= 24.0f);

                /* Single-select toggle + typing in q1_other clears radio selection */
                click_rect_center(&h, q1_opt0_r);
                step_frames(&h, 2);
                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                CHECK(tq && tq->pending_question.items[0].selected_mask == 1u);
                click_rect_center(&h, q1_other_r);
                type_text(&h, "Temp");
                step_frames(&h, 2);
                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                CHECK(tq && tq->pending_question.items[0].selected_mask == 0u);

                /* Now select Q1 option 2, Q2 options 1 & 2, and type "Custom" in Q2 other */
                click_rect_center(&h, q1_opt1_r);
                click_rect_center(&h, q2_opt0_r);
                click_rect_center(&h, q2_opt1_r);
                click_rect_center(&h, q2_other_r);
                type_text(&h, "Custom");
                step_frames(&h, 3);
                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                CHECK(tq && tq->pending_question.items[0].selected_mask == 2u);
                CHECK(tq && tq->pending_question.items[0].other_text[0] == '\0');
                CHECK(tq && tq->pending_question.items[1].selected_mask == 3u);
                CHECK(tq && strcmp(tq->pending_question.items[1].other_text, "Custom") == 0);

                /* Capture dark & light screenshots of the interactive question card */
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 3);
                save_screenshot(&h, "54_agy_question_card_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "55_agy_question_card_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* Re-query Submit button rect after theme frames and click it */
                cui_push_id(h.ui, "thread-transcript");
                cui_push_id(h.ui, tid_q);
                cui_push_id_int(h.ui, 0);
                submit_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Submit Answer"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                click_rect_center(&h, submit_r);
                step_frames(&h, 3);

                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                CHECK(tq && !tq->pending_question.active);

#ifndef _WIN32
                /* Wait for mock AGY turn to finish and verify exact ACP JSON-RPC payloads */
                for (int w = 0; w < 150; ++w) {
                    step_frame(&h);
                    tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                    if (tq && !tq->active_run) break;
                    usleep(10000);
                }
                step_frames(&h, 2);
                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                CHECK(tq && !tq->active_run && tq->turn_count == 1);
                {
                    char *txt = read_text_file(agy_log);
                    CHECK(txt != NULL);
                    if (txt) {
                        CHECK(strstr(txt, "\"elicitation\":{\"form\":{}}") != NULL);
                        CHECK(strstr(txt, "\"id\":\"elicit_1\"") != NULL);
                        CHECK(strstr(txt, "\"action\":\"accept\"") != NULL);
                        CHECK(strstr(txt, "\"q1\":\"2\"") != NULL);
                        CHECK(strstr(txt, "\"q2\":[\"1\",\"2\"]") != NULL);
                        CHECK(strstr(txt, "\"q2_other\":\"Custom\"") != NULL);
                        free(txt);
                    }
                }

                /* Second turn: Dismiss sends {"action":"cancel"} */
                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                mcode_ui_send_prompt_ex(&h.mcode, h.ui, tq, "DISMISS_ME", NULL, 0);
                for (int w = 0; w < 150; ++w) {
                    step_frame(&h);
                    tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                    if (tq && tq->pending_question.active && tq->pending_question.count == 1) break;
                    usleep(10000);
                }
                step_frames(&h, 4);
                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                CHECK(tq && tq->pending_question.active && tq->pending_question.count == 1);
                cui_push_id(h.ui, "thread-transcript");
                cui_push_id(h.ui, tid_q);
                cui_push_id_int(h.ui, 1);
                cui_rect dismiss_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Dismiss"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(dismiss_r.w > 50.0f && dismiss_r.h >= 24.0f);
                click_rect_center(&h, dismiss_r);
                for (int w = 0; w < 150; ++w) {
                    step_frame(&h);
                    tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                    if (tq && !tq->active_run) break;
                    usleep(10000);
                }
                step_frames(&h, 2);
                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                CHECK(tq && !tq->active_run && !tq->pending_question.active);
                {
                    char *txt = read_text_file(agy_log);
                    CHECK(txt != NULL);
                    if (txt) {
                        CHECK(strstr(txt, "\"id\":\"elicit_2\"") != NULL);
                        CHECK(strstr(txt, "\"action\":\"cancel\"") != NULL);
                        free(txt);
                    }
                }
#else
                tq = mcode_store_find_thread(&h.mcode.store, tid_q);
                if (tq && tq->active_run) mcode_ui_stop_thread(&h.mcode, h.ui, tq);
                step_frames(&h, 4);
#endif
            }
        }

        snprintf(h.chrome.settings.mcode.agy_bin, sizeof h.chrome.settings.mcode.agy_bin,
                 "%s", prev_agy);
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);
        step_frames(&h, 2);
    }

    /* Interactive test: "Collapse projects only with caret" setting & sidebar project header */
    {
        h.mcode.store.show_sidebar = true;
        h.mcode.thread_search[0] = '\0';
        h.chrome.settings_open = false;
        h.chrome.settings.mcode.project_collapse_caret_only = false;
        step_frames(&h, 3);

        /* Scroll sidebar back to top so the first project header is visible */
        cui_rect sb_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sidebar-threads"));
        CHECK(sb_r.w > 100.0f && sb_r.h > 200.0f);
        if (sb_r.w > 100.0f && sb_r.h > 200.0f) {
            cui_input_mouse_move(h.ui, sb_r.x + sb_r.w * 0.5f, sb_r.y + sb_r.h * 0.5f);
            for (int sc = 0; sc < 25; ++sc) {
                cui_input_scroll(h.ui, 0.0f, 240.0f);
                step_frame(&h);
            }
            step_frames(&h, 2);
        }

        CHECK(h.mcode.store.project_count >= 1);
        if (h.mcode.store.project_count >= 1) {
            char proj_id[MCODE_ID_MAX];
            snprintf(proj_id, sizeof proj_id, "%s", h.mcode.store.projects[0].id);
            h.mcode.store.projects[0].collapsed = false;
            step_frames(&h, 3);

            /* 1. Default mode (setting OFF): clicking project header toggles collapsed */
            cui_push_id(h.ui, proj_id);
            cui_rect phdr_def = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);
            CHECK(phdr_def.w > 80.0f && phdr_def.h >= 20.0f);
            if (phdr_def.w > 80.0f && phdr_def.h >= 20.0f) {
                click_rect_center(&h, phdr_def);
                step_frames(&h, 3);
                mcode_project *p = mcode_store_find_project(&h.mcode.store, proj_id);
                CHECK(p && p->collapsed);
                /* Clicking again expands it back */
                click_rect_center(&h, phdr_def);
                step_frames(&h, 3);
                p = mcode_store_find_project(&h.mcode.store, proj_id);
                CHECK(p && !p->collapsed);
            }

            /* 2. Enable setting via Settings -> General switch and verify persistence */
            h.chrome.settings_open = true;
            h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
            step_frames(&h, 3);
            cui_id dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
            cui_push_id_int(h.ui, (int)dlg_id);
            cui_rect page_r = cui_get_rect(h.ui, cui_make_id(h.ui, "settings-page"));
            cui_pop_id(h.ui);
            if (page_r.w > 200.0f && page_r.h > 200.0f) {
                cui_input_mouse_move(h.ui, page_r.x + page_r.w * 0.5f, page_r.y + page_r.h * 0.5f);
                for (int si = 0; si < 20; ++si) {
                    cui_input_scroll(h.ui, 0.0f, 12.0f);
                    step_frame(&h);
                }
                step_frames(&h, 2);
            }
            cui_push_id_int(h.ui, (int)dlg_id);
            cui_rect cc_r = cui_get_rect(
                h.ui, cui_make_id(h.ui, "Collapse projects only with caret") ^ 0x5D17C002u);
            cui_pop_id(h.ui);
            CHECK(cc_r.w > 100.0f && cc_r.h >= 20.0f);
            if (cc_r.w > 100.0f && cc_r.h >= 20.0f) {
                click_rect_center(&h, cc_r);
                step_frames(&h, 3);
                CHECK(h.chrome.settings.mcode.project_collapse_caret_only);

                app_settings saved_cc;
                memset(&saved_cc, 0, sizeof saved_cc);
                CHECK(app_settings_load(&saved_cc, settings_path));
                CHECK(saved_cc.mcode.project_collapse_caret_only);

                cui_push_id_int(h.ui, (int)dlg_id);
                cui_rect counts_r = cui_get_rect(
                    h.ui, cui_make_id(h.ui, "Always show line counts in Changes") ^ 0x5D17C002u);
                cui_pop_id(h.ui);
                CHECK(counts_r.w > 100.0f && counts_r.h >= 20.0f);
                CHECK(!h.chrome.settings.mcode.always_show_change_counts);
                click_rect_center(&h, counts_r);
                step_frames(&h, 3);
                CHECK(h.chrome.settings.mcode.always_show_change_counts);
                CHECK(app_settings_load(&saved_cc, settings_path));
                CHECK(saved_cc.mcode.always_show_change_counts);

                /* Capture Settings -> General screenshots in dark and light themes */
                cui_input_mouse_move(h.ui, 40.0f, 40.0f);
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 3);
                save_screenshot(&h, "56_settings_caret_only_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "57_settings_caret_only_light.png");
                press_key(&h, CUI_KEY_SPACE, 0);
                step_frames(&h, 2);
                CHECK(!h.chrome.settings.mcode.always_show_change_counts);
                CHECK(app_settings_load(&saved_cc, settings_path));
                CHECK(!saved_cc.mcode.always_show_change_counts);
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);
            }
            h.chrome.settings_open = false;
            step_frames(&h, 3);

            /* 3. Caret-only mode: verify pcaret, phdr, and padd interactions */
            cui_push_id(h.ui, proj_id);
            cui_rect pcaret_r = cui_get_rect(h.ui, cui_make_id(h.ui, "pcaret"));
            cui_rect phdr_r = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_rect padd_r = cui_get_rect(h.ui, cui_make_id(h.ui, "padd"));
            cui_pop_id(h.ui);
            CHECK(pcaret_r.w >= 20.0f && pcaret_r.h >= 20.0f);
            CHECK(phdr_r.w > 60.0f && phdr_r.h >= 20.0f);
            CHECK(padd_r.w >= 20.0f && padd_r.h >= 20.0f);
            /* pcaret sits to the left of phdr without overlapping */
            CHECK(pcaret_r.x + pcaret_r.w <= phdr_r.x + 0.5f);

            /* Select a non-draft thread so we can verify caret click does NOT switch threads */
            char active_tid[MCODE_ID_MAX] = "";
            for (int i = h.mcode.store.thread_count - 1; i >= 0; --i) {
                if (!h.mcode.store.threads[i].is_draft &&
                    h.mcode.store.threads[i].state != MCODE_THREAD_SETTLED) {
                    snprintf(active_tid, sizeof active_tid, "%s", h.mcode.store.threads[i].id);
                    break;
                }
            }
            CHECK(active_tid[0] != '\0');
            if (active_tid[0]) {
                mcode_ui_select_thread(&h.mcode, active_tid);
                step_frames(&h, 2);
            }

            /* Hover caret button and capture expanded sidebar screenshots in dark & light */
            cui_input_mouse_move(h.ui, pcaret_r.x + pcaret_r.w * 0.5f,
                                 pcaret_r.y + pcaret_r.h * 0.5f);
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            save_screenshot(&h, "58_sidebar_caret_only_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "59_sidebar_caret_only_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* 3a. Clicking project title while expanded does NOT collapse, and opens project */
            click_rect_center(&h, phdr_r);
            step_frames(&h, 3);
            {
                mcode_project *p = mcode_store_find_project(&h.mcode.store, proj_id);
                CHECK(p && !p->collapsed);
                CHECK_STR(h.mcode.store.selected_project_id, proj_id);
            }

            /* 3b. Clicking caret button collapses project WITHOUT changing active thread */
            if (active_tid[0]) {
                mcode_ui_select_thread(&h.mcode, active_tid);
                step_frames(&h, 2);
            }
            click_rect_center(&h, pcaret_r);
            step_frames(&h, 3);
            {
                mcode_project *p = mcode_store_find_project(&h.mcode.store, proj_id);
                CHECK(p && p->collapsed);
                if (active_tid[0]) CHECK_STR(h.mcode.store.selected_thread_id, active_tid);
            }

            /* 3c. Clicking project title while collapsed does NOT expand, and opens project */
            click_rect_center(&h, phdr_r);
            step_frames(&h, 3);
            {
                mcode_project *p = mcode_store_find_project(&h.mcode.store, proj_id);
                CHECK(p && p->collapsed);
                CHECK_STR(h.mcode.store.selected_project_id, proj_id);
            }

            /* 3d. Clicking caret button while filtering does NOT mutate collapsed state */
            snprintf(h.mcode.thread_search, sizeof h.mcode.thread_search, "%s",
                     h.mcode.store.projects[0].name);
            step_frames(&h, 3);
            cui_push_id(h.ui, proj_id);
            cui_rect pcaret_filt = cui_get_rect(h.ui, cui_make_id(h.ui, "pcaret"));
            cui_pop_id(h.ui);
            click_rect_center(&h, pcaret_filt);
            step_frames(&h, 3);
            {
                mcode_project *p = mcode_store_find_project(&h.mcode.store, proj_id);
                CHECK(p && p->collapsed);
            }
            h.mcode.thread_search[0] = '\0';
            step_frames(&h, 3);

            /* 3e. Clicking caret button expands project WITHOUT switching active thread */
            if (active_tid[0]) {
                mcode_ui_select_thread(&h.mcode, active_tid);
                step_frames(&h, 2);
            }
            cui_push_id(h.ui, proj_id);
            pcaret_r = cui_get_rect(h.ui, cui_make_id(h.ui, "pcaret"));
            padd_r = cui_get_rect(h.ui, cui_make_id(h.ui, "padd"));
            cui_pop_id(h.ui);
            click_rect_center(&h, pcaret_r);
            step_frames(&h, 3);
            {
                mcode_project *p = mcode_store_find_project(&h.mcode.store, proj_id);
                CHECK(p && !p->collapsed);
                if (active_tid[0]) CHECK_STR(h.mcode.store.selected_thread_id, active_tid);
            }

            /* 3f. Keyboard Space on focused caret button toggles collapse */
            press_key(&h, CUI_KEY_SPACE, 0);
            step_frames(&h, 3);
            {
                mcode_project *p = mcode_store_find_project(&h.mcode.store, proj_id);
                CHECK(p && p->collapsed);
            }

            /* 3g. Clicking "+" button on a collapsed project still expands it */
            click_rect_center(&h, padd_r);
            step_frames(&h, 3);
            {
                mcode_project *p = mcode_store_find_project(&h.mcode.store, proj_id);
                CHECK(p && !p->collapsed);
            }

            /* Reset setting back to default */
            h.chrome.settings.mcode.project_collapse_caret_only = false;
            (void)app_settings_save(&h.chrome.settings, settings_path);
            step_frames(&h, 2);
        }
    }

    /* Interactive test: Settings -> General "Status bar" provider checkboxes & bottom status bar */
    {
        mcode_cli_status prev_clis = h.mcode.cli_status;
        for (int i = 0; i < APP_AGENT_COUNT; ++i) {
            h.mcode.cli_status.available[i] = true;
            CHECK(h.chrome.settings.mcode.status_bar_providers[i]);
        }
        h.chrome.settings_open = false;
        step_frames(&h, 3);

        /* 1. All 3 providers visible in status bar by default */
        cui_push_id(h.ui, "mcode-status");
        cui_rect sb_all3 = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-usage-track"));
        cui_push_id_int(h.ui, (int)APP_AGENT_CLAUDE);
        cui_rect seg_claude = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-prov"));
        cui_pop_id(h.ui);
        cui_push_id_int(h.ui, (int)APP_AGENT_CODEX);
        cui_rect seg_codex = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-prov"));
        cui_pop_id(h.ui);
        cui_push_id_int(h.ui, (int)APP_AGENT_AGY);
        cui_rect seg_agy = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-prov"));
        cui_pop_id(h.ui);
        cui_pop_id(h.ui);
        CHECK(sb_all3.w > 60.0f && sb_all3.h >= 20.0f);
        CHECK(seg_claude.w > 12.0f && seg_codex.w > 12.0f && seg_agy.w > 12.0f);
        CHECK(seg_claude.x + seg_claude.w < seg_codex.x);
        CHECK(seg_codex.x + seg_codex.w < seg_agy.x);

        /* Codex reset credits do not render in the bottom bar (shown in popover on click) */
        {
            int64_t prev_resets = h.mcode.usage.quotas[APP_AGENT_CODEX].reset_credits_available;
            h.mcode.usage.quotas[APP_AGENT_CODEX].reset_credits_available = 0;
            step_frames(&h, 2);
            cui_push_id(h.ui, "mcode-status");
            cui_push_id_int(h.ui, (int)APP_AGENT_CODEX);
            cui_rect codex_no_resets = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-prov"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);

            h.mcode.usage.quotas[APP_AGENT_CODEX].reset_credits_available = 5;
            step_frames(&h, 2);
            cui_push_id(h.ui, "mcode-status");
            cui_push_id_int(h.ui, (int)APP_AGENT_CODEX);
            cui_rect codex_with_resets = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-prov"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(fabsf(codex_with_resets.w - codex_no_resets.w) < 0.5f);

            h.mcode.usage.quotas[APP_AGENT_CODEX].reset_credits_available = prev_resets;
            step_frames(&h, 2);
        }

        /* 2. Open Settings -> General and inspect the 3 provider checkboxes */
        h.chrome.settings_open = true;
        h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
        step_frames(&h, 3);
        cui_id dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
        cui_push_id_int(h.ui, (int)dlg_id);
        cui_rect page_r = cui_get_rect(h.ui, cui_make_id(h.ui, "settings-page"));
        cui_pop_id(h.ui);
        if (page_r.w > 200.0f && page_r.h > 200.0f) {
            cui_input_mouse_move(h.ui, page_r.x + page_r.w * 0.5f, page_r.y + page_r.h * 0.5f);
            for (int si = 0; si < 20; ++si) {
                cui_input_scroll(h.ui, 0.0f, 12.0f);
                step_frame(&h);
            }
            step_frames(&h, 2);
        }

        cui_push_id_int(h.ui, (int)dlg_id);
        cui_rect cb_claude = cui_get_rect(
            h.ui, cui_make_id(h.ui, "Claude###sb-prov-claude") ^ 0xC0EC0001u);
        cui_rect cb_codex = cui_get_rect(
            h.ui, cui_make_id(h.ui, "Codex###sb-prov-codex") ^ 0xC0EC0001u);
        cui_rect cb_agy = cui_get_rect(
            h.ui, cui_make_id(h.ui, "Antigravity###sb-prov-agy") ^ 0xC0EC0001u);
        cui_pop_id(h.ui);
        CHECK(cb_claude.w > 40.0f && cb_claude.h >= 18.0f);
        CHECK(cb_codex.w > 40.0f && cb_codex.h >= 18.0f);
        CHECK(cb_agy.w > 60.0f && cb_agy.h >= 18.0f);
        /* Non-overlapping single row */
        CHECK(cb_claude.x + cb_claude.w <= cb_codex.x);
        CHECK(cb_codex.x + cb_codex.w <= cb_agy.x);
        CHECK(fabsf(cb_claude.y - cb_codex.y) <= 2.0f && fabsf(cb_codex.y - cb_agy.y) <= 2.0f);

        if (cb_claude.w > 40.0f && cb_codex.w > 40.0f && cb_agy.w > 60.0f) {
            /* 3. Click Codex checkbox -> unchecks, persists, and narrows status bar */
            click_rect_center(&h, cb_codex);
            step_frames(&h, 3);
            CHECK(h.chrome.settings.mcode.status_bar_providers[APP_AGENT_CLAUDE]);
            CHECK(!h.chrome.settings.mcode.status_bar_providers[APP_AGENT_CODEX]);
            CHECK(h.chrome.settings.mcode.status_bar_providers[APP_AGENT_AGY]);

            app_settings saved_sb;
            memset(&saved_sb, 0, sizeof saved_sb);
            CHECK(app_settings_load(&saved_sb, settings_path));
            CHECK(saved_sb.mcode.status_bar_providers[APP_AGENT_CLAUDE]);
            CHECK(!saved_sb.mcode.status_bar_providers[APP_AGENT_CODEX]);
            CHECK(saved_sb.mcode.status_bar_providers[APP_AGENT_AGY]);

            cui_push_id(h.ui, "mcode-status");
            cui_rect sb_2 = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-usage-track"));
            cui_pop_id(h.ui);
            CHECK(sb_2.w > 20.0f && sb_2.w < sb_all3.w - 10.0f);

            /* 4. Space on focused Codex checkbox toggles it back ON, then Space toggles it OFF */
            press_key(&h, CUI_KEY_SPACE, 0);
            step_frames(&h, 3);
            CHECK(h.chrome.settings.mcode.status_bar_providers[APP_AGENT_CODEX]);
            press_key(&h, CUI_KEY_SPACE, 0);
            step_frames(&h, 3);
            CHECK(!h.chrome.settings.mcode.status_bar_providers[APP_AGENT_CODEX]);

            /* 5. Also uncheck Antigravity -> only Claude remains; capture Settings dark/light */
            click_rect_center(&h, cb_agy);
            step_frames(&h, 3);
            CHECK(h.chrome.settings.mcode.status_bar_providers[APP_AGENT_CLAUDE]);
            CHECK(!h.chrome.settings.mcode.status_bar_providers[APP_AGENT_CODEX]);
            CHECK(!h.chrome.settings.mcode.status_bar_providers[APP_AGENT_AGY]);

            cui_input_mouse_move(h.ui, 40.0f, 40.0f);
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            save_screenshot(&h, "60_settings_status_bar_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "61_settings_status_bar_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Close Settings and inspect filtered status bar (Claude only) in dark/light */
            h.chrome.settings_open = false;
            step_frames(&h, 3);
            cui_push_id(h.ui, "mcode-status");
            cui_rect sb_1 = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-usage-track"));
            cui_pop_id(h.ui);
            CHECK(sb_1.w > 18.0f && sb_1.w < sb_2.w - 10.0f);

            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            save_screenshot(&h, "62_status_bar_filtered_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "63_status_bar_filtered_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* 6. Uncheck all 3 -> falls back to compact "Usage" trigger that still opens popover */
            h.chrome.settings.mcode.status_bar_providers[APP_AGENT_CLAUDE] = false;
            step_frames(&h, 3);
            cui_push_id(h.ui, "mcode-status");
            cui_rect sb_0 = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-usage-track"));
            cui_pop_id(h.ui);
            CHECK(sb_0.w > 40.0f && sb_0.w < sb_all3.w);
            click_rect_center(&h, sb_0);
            step_frames(&h, 3);
            cui_push_id(h.ui, "mcode-status");
            bool pop_open_0 = cui_popover_is_open(h.ui, "mcode-usage-pop");
            cui_pop_id(h.ui);
            CHECK(pop_open_0);
            press_key(&h, CUI_KEY_ESCAPE, 0);
            step_frames(&h, 3);

            /* 7. Missing CLI badges are also hidden when that provider is unchecked */
            h.mcode.cli_status.available[APP_AGENT_CLAUDE] = true;
            h.mcode.cli_status.available[APP_AGENT_CODEX] = false;
            h.mcode.cli_status.available[APP_AGENT_AGY] = false;
            h.chrome.settings.mcode.status_bar_providers[APP_AGENT_CLAUDE] = true;
            h.chrome.settings.mcode.status_bar_providers[APP_AGENT_CODEX] = true;
            h.chrome.settings.mcode.status_bar_providers[APP_AGENT_AGY] = false;
            step_frames(&h, 3);
            cui_push_id(h.ui, "mcode-status");
            cui_rect miss_codex_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Codex###cli-1"));
            cui_pop_id(h.ui);
            CHECK(miss_codex_r.w > 30.0f && miss_codex_r.h >= 18.0f);
            /* Uncheck Codex -> clicking where missing Codex badge was does NOT open Settings */
            h.chrome.settings.mcode.status_bar_providers[APP_AGENT_CODEX] = false;
            step_frames(&h, 3);
            click_rect_center(&h, miss_codex_r);
            step_frames(&h, 3);
            CHECK(!h.chrome.settings_open);
            /* Re-check Codex -> clicking missing Codex badge opens Settings */
            h.chrome.settings.mcode.status_bar_providers[APP_AGENT_CODEX] = true;
            step_frames(&h, 3);
            click_rect_center(&h, miss_codex_r);
            step_frames(&h, 3);
            CHECK(h.chrome.settings_open);
            h.chrome.settings_open = false;
            step_frames(&h, 2);
        }

        /* Restore defaults */
        for (int i = 0; i < APP_AGENT_COUNT; ++i) {
            h.chrome.settings.mcode.status_bar_providers[i] = true;
        }
        (void)app_settings_save(&h.chrome.settings, settings_path);
        h.mcode.cli_status = prev_clis;
        step_frames(&h, 2);
    }

    /* 26. Send to Chat from Editor, Diff, and Files/Changes */
    {
        /* 26a. Pure unit checks for selection line extraction & snippet formatting */
        {
            const char *sample = "line1\nline2\nline3\nline4\n";
            int s0 = 0, s1 = 0, l0 = 0, l1 = 0;
            CHECK(!mcode_ui_extract_selection_lines(sample, 6, 6, &s0, &s1, &l0, &l1));
            /* Forward selection covering full lines 2..3 including trailing '\n' -> L2-L3 (not L4) */
            CHECK(mcode_ui_extract_selection_lines(sample, 6, 18, &s0, &s1, &l0, &l1));
            CHECK(s0 == 6 && s1 == 18 && l0 == 2 && l1 == 3);
            /* Reversed selection within single line 2 */
            CHECK(mcode_ui_extract_selection_lines(sample, 10, 6, &s0, &s1, &l0, &l1));
            CHECK(s0 == 6 && s1 == 10 && l0 == 2 && l1 == 2);
            /* Out-of-bounds clamping */
            CHECK(mcode_ui_extract_selection_lines(sample, -5, 999, &s0, &s1, &l0, &l1));
            CHECK(s0 == 0 && s1 == (int)strlen(sample) && l0 == 1 && l1 == 4);

            char buf[512] = "";
            bool trunc = false;
            CHECK(!mcode_ui_append_chat_snippet(buf, sizeof buf, "Hdr", "c", "  \n\t ", 5, &trunc));
            CHECK(buf[0] == '\0');
            /* Nested triple backticks escalate outer fence to 4 backticks */
            const char *nested = "```js\nconsole.log(1);\n```\n";
            CHECK(mcode_ui_append_chat_snippet(buf, sizeof buf, "@docs/a.md:L1-L3", "markdown",
                                               nested, strlen(nested), &trunc));
            CHECK(!trunc);
            CHECK(strstr(buf, "@docs/a.md:L1-L3\n````markdown\n") != NULL);
            CHECK(strstr(buf, "\n````\n") != NULL);
            /* Inline append (snippet == NULL) */
            CHECK(mcode_ui_append_chat_snippet(buf, sizeof buf, "commit deadbeef", NULL, NULL, 0, &trunc));
            CHECK(strstr(buf, "commit deadbeef ") != NULL);

            /* UTF-8-safe truncation inside tight buffer */
            char tight[96] = "Fix this:";
            const char *utf8_long = "alpha \xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9 "
                                    "beta gamma delta epsilon zeta eta theta iota kappa";
            CHECK(mcode_ui_append_chat_snippet(tight, sizeof tight, "@src/a.c:L1-L2", "c",
                                               utf8_long, strlen(utf8_long), &trunc));
            CHECK(trunc);
            CHECK(strstr(tight, "Fix this:\n\n@src/a.c:L1-L2\n```c\n") != NULL);
            CHECK(strstr(tight, "\n... (truncated)\n```\n") != NULL);
            /* Full buffer refuses cleanly without corrupting content */
            char full_buf[24] = "01234567890123456789";
            CHECK(!mcode_ui_append_chat_snippet(full_buf, sizeof full_buf, "H", "c", "x", 1, &trunc));
            CHECK_STR(full_buf, "01234567890123456789");
        }

        /* Select a thread belonging to repo_dir so git_files & file_tree point at repo_dir */
        for (int ti = 0; ti < h.mcode.store.thread_count; ++ti) {
            if (strcmp(h.mcode.store.threads[ti].workdir, repo_dir) == 0) {
                mcode_ui_select_thread(&h.mcode, h.mcode.store.threads[ti].id);
                break;
            }
        }
        mcode_thread *st = mcode_store_selected_thread(&h.mcode.store);
        CHECK(st != NULL && strcmp(st->workdir, repo_dir) == 0);
        if (st) {
            mcode_str_clear(&st->composer_draft);
            mcode_image_list_clear(&st->composer_images);
            h.mcode.store.show_diff_panel = true;
            h.mcode.store.changes_expanded = true;
            h.mcode.store.files_expanded = true;
            h.mcode.store.show_terminal_panel = false;
            mcode_ui_close_inspector(&h.mcode);
            mcode_ui_refresh_workspace_git(&h.mcode);
            step_frames(&h, 3);

            /* 26b. Open a clean multi-line file, select lines 3..5, capture screenshots, test right-click Copy & Send */
            char demo_path[MCODE_PATH_MAX];
            snprintf(demo_path, sizeof demo_path, "%s/src/send_demo.c", repo_dir);
            write_text_file(demo_path,
                            "#include <stdio.h>\n\n"
                            "static int helper_a(int x) {\n"
                            "    return x + 1;\n"
                            "}\n\n"
                            "int demo_entry(void) {\n"
                            "    return helper_a(41);\n"
                            "}\n");
            mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/send_demo.c");
            step_frames(&h, 3);
            CHECK(h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count);
            mcode_inspector_tab *ftab = (h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count)
                ? &h.mcode.tabs[h.mcode.active_tab] : NULL;
            CHECK(ftab != NULL && ftab->kind == MCODE_TAB_FILE && ftab->text != NULL);

            const char *sel_start_p = (ftab && ftab->text) ? strstr(ftab->text, "static int helper_a") : NULL;
            const char *sel_end_p = sel_start_p ? strstr(sel_start_p, "}\n") : NULL;
            CHECK(sel_start_p != NULL && sel_end_p != NULL);
            if (ftab && sel_start_p && sel_end_p) {
                int sel_a = (int)(sel_start_p - ftab->text);
                int sel_b = (int)((sel_end_p + 2) - ftab->text);
                cui_push_id_int(h.ui, ftab->id ? ftab->id : 1);
                cui_push_id_int(h.ui, ftab->reload_gen);
                cui_code_editor_select(h.ui, "mcode-file-editor", sel_a, sel_b);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                step_frames(&h, 3);
                CHECK(ftab->editor_anchor == sel_a && ftab->editor_cursor == sel_b);

                /* Right-click inside editor opens MCODE_FILE_CTX_EDITOR while preserving selection */
                cui_push_id_int(h.ui, ftab->id ? ftab->id : 1);
                cui_push_id_int(h.ui, ftab->reload_gen);
                cui_rect ed_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-editor"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(ed_r.w > 200.0f && ed_r.h > 100.0f);
                right_click_point(&h, ed_r.x + 120.0f, ed_r.y + 80.0f);
                step_frames(&h, 2);
                CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_EDITOR);
                CHECK(ftab->editor_anchor == sel_a && ftab->editor_cursor == sel_b);

                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);
                save_screenshot(&h, "64_editor_send_to_chat_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 2);
                save_screenshot(&h, "65_editor_send_to_chat_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* Click Copy in editor context menu */
                s_fake_clip_set_buf[0] = '\0';
                cui_rect ed_copy_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ed-copy"));
                CHECK(ed_copy_r.w > 80.0f && ed_copy_r.h >= 18.0f);
                click_rect_center(&h, ed_copy_r);
                CHECK(!h.mcode.file_ctx_open);
                CHECK(strstr(s_fake_clip_set_buf, "static int helper_a") != NULL);

                /* Re-open editor context menu and click Send Selection to Chat */
                right_click_point(&h, ed_r.x + 120.0f, ed_r.y + 80.0f);
                step_frames(&h, 2);
                cui_rect ed_send_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ed-send-chat"));
                CHECK(ed_send_r.w > 80.0f && ed_send_r.h >= 18.0f);
                click_rect_center(&h, ed_send_r);
                step_frames(&h, 3);
                CHECK(!h.mcode.file_ctx_open);
                CHECK(h.mcode.active_tab == -1);
                CHECK(strstr(mcode_str_cstr(&st->composer_draft), "@src/send_demo.c:L3-L5\n```c\n") != NULL);
                CHECK(strstr(mcode_str_cstr(&st->composer_draft), "static int helper_a") != NULL);
                CHECK(cui_wants_keyboard(h.ui));

                /* Click toolbar "Send to Chat" button directly from File tab while selection is active */
                mcode_str_clear(&st->composer_draft);
                mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/send_demo.c");
                step_frames(&h, 2);
                cui_rect tb_send_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Send to Chat"));
                CHECK(tb_send_r.w > 70.0f && tb_send_r.h >= 20.0f);
                if (tb_send_r.w > 70.0f) {
                    click_rect_center(&h, tb_send_r);
                    step_frames(&h, 3);
                    CHECK(h.mcode.active_tab == -1);
                    CHECK(strstr(mcode_str_cstr(&st->composer_draft), "@src/send_demo.c:L3-L5\n```c\n") != NULL);
                }
            }
            mcode_ui_close_inspector(&h.mcode);
            (void)remove(demo_path);
            mcode_ui_refresh_workspace_git(&h.mcode);
            step_frames(&h, 2);

            /* 26c. Primary+L in File tab without selection mentions @src/z_target_needle.c and leaks no 'l' */
            mcode_str_clear(&st->composer_draft);
            mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/z_target_needle.c");
            step_frames(&h, 2);
            ftab = (h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count)
                ? &h.mcode.tabs[h.mcode.active_tab] : NULL;
            if (ftab) {
                cui_push_id_int(h.ui, ftab->id ? ftab->id : 1);
                cui_push_id_int(h.ui, ftab->reload_gen);
                cui_code_editor_select(h.ui, "mcode-file-editor", 0, 0);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                step_frames(&h, 2);
                cui_input_key(h.ui, CUI_KEY_L, true, CUI_MOD_PRIMARY);
                cui_input_text(h.ui, "l");
                step_frame(&h);
                cui_input_key(h.ui, CUI_KEY_L, false, 0);
                step_frames(&h, 3);
                CHECK(h.mcode.active_tab == -1);
                CHECK_STR(mcode_str_cstr(&st->composer_draft), "@src/z_target_needle.c ");
            }

            /* 26d. Diff tab Primary+L mentions the diffed file in Chat */
            int target_diff_idx = -1;
            int logo_diff_idx = -1;
            for (int i = 0; i < h.mcode.git_file_count; ++i) {
                if (strcmp(h.mcode.git_files[i].path, "src/z_target_needle.c") == 0) target_diff_idx = i;
                if (strcmp(h.mcode.git_files[i].path, "assets/logo.png") == 0) logo_diff_idx = i;
            }
            CHECK(target_diff_idx >= 0 && logo_diff_idx >= 0);
            if (target_diff_idx >= 0) {
                mcode_str_clear(&st->composer_draft);
                mcode_ui_open_diff_file(&h.mcode, target_diff_idx);
                step_frames(&h, 3);
                CHECK(h.mcode.active_tab >= 0 &&
                      h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_DIFF);

                /* Drag-select text in the Git Changes diff view and copy via Primary+C */
                if (h.mcode.active_tab >= 0 &&
                    h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_DIFF) {
                    int tab_id = h.mcode.tabs[h.mcode.active_tab].id;
                    cui_push_id_int(h.ui, tab_id ? tab_id : 1);
                    cui_rect dvr = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-diff-view"));
                    cui_pop_id(h.ui);
                    CHECK(dvr.w > 200.0f && dvr.h > 100.0f);
                    if (dvr.w > 200.0f && dvr.h > 100.0f) {
                        float row_h = roundf(12.0f * 1.75f);
                        float body_y = dvr.y + 1.0f + 32.0f + 4.0f;
                        /* Drag across rows 0..4 on the right (new) side of the split diff (skipping fillers) */
                        float x0 = dvr.x + dvr.w * 0.54f;
                        float y0 = body_y + row_h * 0.5f;
                        float x1 = dvr.x + dvr.w * 0.92f;
                        float y1 = body_y + row_h * 4.5f;
                        cui_input_mouse_move(h.ui, x0, y0);
                        step_frame(&h);
                        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
                        step_frame(&h);
                        cui_input_mouse_move(h.ui, x1, y1);
                        step_frame(&h);
                        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
                        step_frames(&h, 2);

                        s_fake_clip_set_buf[0] = '\0';
                        press_key(&h, CUI_KEY_C, CUI_MOD_PRIMARY);
                        CHECK(strstr(s_fake_clip_set_buf, "int z_target_needle(int x) {") != NULL);
                        CHECK(strstr(s_fake_clip_set_buf, "return x + 99;") != NULL);
                        CHECK(strstr(s_fake_clip_set_buf, "#include <stdio.h>") == NULL);

                        app_theme_mode prev_tm = h.chrome.settings.appearance.theme_mode;
                        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                        step_frames(&h, 2);
                        save_screenshot(&h, "26d_diff_selection_dark.png");
                        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                        step_frames(&h, 2);
                        save_screenshot(&h, "26d_diff_selection_light.png");
                        h.chrome.settings.appearance.theme_mode = prev_tm;
                        step_frames(&h, 1);

                        /* Escape clears text selection without closing the tab */
                        press_key(&h, CUI_KEY_ESCAPE, 0);
                        s_fake_clip_set_buf[0] = '\0';
                        press_key(&h, CUI_KEY_C, CUI_MOD_PRIMARY);
                        CHECK(s_fake_clip_set_buf[0] == '\0');
                    }
                }

                press_key(&h, CUI_KEY_L, CUI_MOD_PRIMARY);
                step_frames(&h, 2);
                CHECK(h.mcode.active_tab == -1);
                CHECK_STR(mcode_str_cstr(&st->composer_draft), "@src/z_target_needle.c ");
            }

            /* 26e. Right-click Source Control change -> Mention in Chat (text) & Attach to Chat (image) */
            if (target_diff_idx >= 0) {
                mcode_str_clear(&st->composer_draft);
                cui_push_id(h.ui, "chg");
                cui_push_id_int(h.ui, target_diff_idx);
                cui_rect chg_r = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(chg_r.w > 60.0f && chg_r.h >= 18.0f);
                if (chg_r.w > 60.0f) {
                    right_click_point(&h, chg_r.x + chg_r.w * 0.4f, chg_r.y + chg_r.h * 0.5f);
                    step_frames(&h, 2);
                    CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_CHANGE);
                    cui_rect send_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chg-send-chat"));
                    CHECK(send_r.w > 80.0f && send_r.h >= 18.0f);
                    click_rect_center(&h, send_r);
                    step_frames(&h, 2);
                    CHECK(!h.mcode.file_ctx_open);
                    CHECK_STR(mcode_str_cstr(&st->composer_draft), "@src/z_target_needle.c ");
                }
            }
            if (logo_diff_idx >= 0) {
                mcode_image_list_clear(&st->composer_images);
                cui_push_id(h.ui, "chg");
                cui_push_id_int(h.ui, logo_diff_idx);
                cui_rect img_chg_r = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(img_chg_r.w > 60.0f && img_chg_r.h >= 18.0f);
                if (img_chg_r.w > 60.0f) {
                    right_click_point(&h, img_chg_r.x + img_chg_r.w * 0.4f,
                                      img_chg_r.y + img_chg_r.h * 0.5f);
                    step_frames(&h, 2);
                    CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_CHANGE);
                    cui_rect send_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chg-send-chat"));
                    CHECK(send_r.w > 80.0f && send_r.h >= 18.0f);
                    click_rect_center(&h, send_r);
                    step_frames(&h, 2);
                    CHECK(!h.mcode.file_ctx_open);
                    CHECK(st->composer_images.count == 1 &&
                          strstr(st->composer_images.items[0], "assets/logo.png") != NULL);
                    mcode_image_list_clear(&st->composer_images);
                }
            }

            /* 26f. Right-click File Explorer node -> Mention in Chat */
            if (h.mcode.file_tree.count > 0) {
                mcode_str_clear(&st->composer_draft);
                cui_push_id(h.ui, "src");
                cui_rect node_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-row"));
                cui_pop_id(h.ui);
                CHECK(node_r.w > 60.0f && node_r.h >= 18.0f);
                if (node_r.w > 60.0f) {
                    right_click_point(&h, node_r.x + node_r.w * 0.4f, node_r.y + node_r.h * 0.5f);
                    step_frames(&h, 2);
                    CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TREE);
                    cui_rect fs_send_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-send-chat"));
                    CHECK(fs_send_r.w > 80.0f && fs_send_r.h >= 18.0f);
                    click_rect_center(&h, fs_send_r);
                    step_frames(&h, 2);
                    CHECK(!h.mcode.file_ctx_open);
                    CHECK_STR(mcode_str_cstr(&st->composer_draft), "@src ");
                }
            }

            mcode_ui_close_inspector(&h.mcode);
            mcode_str_clear(&st->composer_draft);
            step_frames(&h, 2);

            /* 27. Terminal context menu: compact width, closes on empty-area click, Copy & Find work */
            mcode_ui_destroy_all_terminals(&h.mcode);
            cui_vterm_desc vt_desc;
            memset(&vt_desc, 0, sizeof vt_desc);
            vt_desc.no_pty = true;
            vt_desc.scrollback_lines = 200;
            cui_vterm_session *vt = cui_vterm_create(&vt_desc);
            CHECK(vt != NULL);
            if (vt) {
                const char *term_out = "$ echo hello\r\nhello world\r\n";
                cui_vterm_feed(vt, term_out, strlen(term_out));
                memset(&h.mcode.terms[0], 0, sizeof h.mcode.terms[0]);
                h.mcode.terms[0].id = 1;
                h.mcode.terms[0].session = vt;
                snprintf(h.mcode.terms[0].cwd, sizeof h.mcode.terms[0].cwd, "%s", repo_dir);
                snprintf(h.mcode.terms[0].label, sizeof h.mcode.terms[0].label, "test #1");
                h.mcode.term_count = 1;
                h.mcode.active_term = 0;
                h.mcode.store.show_terminal_panel = true;
                step_frames(&h, 3);

                cui_push_id_int(h.ui, 1);
                cui_rect term_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-term"));
                cui_pop_id(h.ui);
                CHECK(term_r.w > 350.0f && term_r.h > 80.0f);

                /* Right-click inside terminal -> opens compact floating menu with zero frame-1->2 jump */
                cui_input_mouse_move(h.ui, term_r.x + 80.0f, term_r.y + 40.0f);
                step_frame(&h);
                cui_input_mouse_button(h.ui, CUI_MOUSE_RIGHT, true);
                step_frame(&h);
                cui_rect tmenu_f1 = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
                cui_input_mouse_button(h.ui, CUI_MOUSE_RIGHT, false);
                step_frames(&h, 2);
                CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TERM);
                cui_rect tmenu_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
                CHECK(tmenu_f1.w > 0.0f && fabsf(tmenu_f1.y - tmenu_r.y) < 0.5f);
                CHECK(fabsf(tmenu_f1.h - tmenu_r.h) < 0.5f);
                CHECK(tmenu_r.w >= 170.0f && tmenu_r.w <= 210.0f && tmenu_r.w < term_r.w * 0.6f);
                CHECK(tmenu_r.h >= 150.0f && tmenu_r.h <= 250.0f);

                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);
                save_screenshot(&h, "66_term_ctx_menu_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 2);
                save_screenshot(&h, "67_term_ctx_menu_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* Left-click empty area of terminal outside menu -> closes immediately */
                float empty_x = tmenu_r.x + tmenu_r.w + 40.0f;
                if (empty_x > term_r.x + term_r.w - 16.0f) empty_x = term_r.x + 16.0f;
                float empty_y = term_r.y + term_r.h * 0.6f;
                cui_input_mouse_move(h.ui, empty_x, empty_y);
                step_frame(&h);
                cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
                step_frame(&h);
                cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);

                /* Select terminal text, right-click, click Copy -> copies selection without clearing prematurely */
                cui_vterm_select_all(vt);
                step_frames(&h, 2);
                CHECK(cui_vterm_has_selection(vt));
                right_click_point(&h, term_r.x + 80.0f, term_r.y + 40.0f);
                step_frames(&h, 2);
                CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TERM);
                s_fake_clip_set_buf[0] = '\0';
                cui_rect tcopy_r = cui_get_rect(h.ui, cui_make_id(h.ui, "term-copy"));
                CHECK(tcopy_r.w > 80.0f && tcopy_r.h >= 18.0f);
                click_rect_center(&h, tcopy_r);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                CHECK(strstr(s_fake_clip_set_buf, "hello world") != NULL);
                CHECK(!cui_vterm_has_selection(vt));

                /* Right-click with selection -> Send to Chat appends fenced terminal output and clears selection */
                mcode_str_clear(&st->composer_draft);
                cui_vterm_select_all(vt);
                step_frames(&h, 2);
                right_click_point(&h, term_r.x + 80.0f, term_r.y + 40.0f);
                step_frames(&h, 2);
                cui_rect tsend_r = cui_get_rect(h.ui, cui_make_id(h.ui, "term-send-chat"));
                CHECK(tsend_r.w > 80.0f && tsend_r.h >= 18.0f);
                click_rect_center(&h, tsend_r);
                step_frames(&h, 3);
                CHECK(!h.mcode.file_ctx_open);
                CHECK(h.mcode.active_tab == -1);
                CHECK(!cui_vterm_has_selection(vt));
                CHECK(strstr(mcode_str_cstr(&st->composer_draft), "Terminal output:\n```\n$ echo hello\nhello world\n```\n") != NULL);
                CHECK(cui_wants_keyboard(h.ui));
                mcode_str_clear(&st->composer_draft);

                /* Right-click -> Find... opens terminal search bar */
                right_click_point(&h, term_r.x + 80.0f, term_r.y + 40.0f);
                step_frames(&h, 2);
                cui_rect tfind_r = cui_get_rect(h.ui, cui_make_id(h.ui, "term-find"));
                CHECK(tfind_r.w > 80.0f && tfind_r.h >= 18.0f);
                click_rect_center(&h, tfind_r);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                CHECK(h.mcode.term_search_open);
                h.mcode.term_search_open = false;

                h.mcode.store.show_terminal_panel = false;
                mcode_ui_destroy_all_terminals(&h.mcode);
                step_frames(&h, 2);
            }
        }
    }

    /* TEST 36: No session text above composer + Claude dynamic model picker refresh/spinner */
    {
        mcode_project *p0 = (h.mcode.store.project_count > 0) ? &h.mcode.store.projects[0] : NULL;
        mcode_thread *ft = p0 ? mcode_store_add_thread(&h.mcode.store, p0, "Claude Native Fork",
                                                       APP_AGENT_CLAUDE, "sonnet", false,
                                                       p0->path, "main") : NULL;
        CHECK(ft != NULL);
        if (ft) {
            bool prev_claude_avail = h.mcode.cli_status.available[APP_AGENT_CLAUDE];
            h.mcode.cli_status.available[APP_AGENT_CLAUDE] = true;
            snprintf(ft->session_id, sizeof ft->session_id, "sess_orig_99");
            ft->session_fork_pending = true;
            mcode_turn *t1 = mcode_thread_add_turn(ft, "Summarize repository architecture");
            if (t1) {
                mcode_block *b = mcode_turn_add_block(t1, MCODE_BLOCK_TEXT);
                if (b) mcode_str_set(&b->text, "Core modules: mcode_agent, mcode_store, mcode_ui.");
            }
            snprintf(h.mcode.store.selected_thread_id, sizeof h.mcode.store.selected_thread_id, "%s", ft->id);
            h.mcode.active_tab = -1;
            h.mcode.store.show_diff_panel = false;
            h.mcode.store.show_terminal_panel = false;
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            cui_push_id(h.ui, "thread-transcript");
            cui_push_id(h.ui, ft->id);
            float h_fork = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-transcript")).h;
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            save_screenshot(&h, "68_fork_pending_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "69_fork_pending_light.png");

            /* Session ID must not add a strip above the composer; missing CLI badge still does */
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            ft->session_fork_pending = false;
            step_frames(&h, 2);
            cui_push_id(h.ui, "thread-transcript");
            cui_push_id(h.ui, ft->id);
            float h_sess = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-transcript")).h;
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);

            ft->session_id[0] = '\0';
            step_frames(&h, 2);
            cui_push_id(h.ui, "thread-transcript");
            cui_push_id(h.ui, ft->id);
            float h_empty = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-transcript")).h;
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);

            h.mcode.cli_status.available[APP_AGENT_CLAUDE] = false;
            step_frames(&h, 2);
            cui_push_id(h.ui, "thread-transcript");
            cui_push_id(h.ui, ft->id);
            float h_missing = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-transcript")).h;
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);

            CHECK(h_empty > 100.0f);
            CHECK(fabsf(h_fork - h_empty) < 0.5f);
            CHECK(fabsf(h_sess - h_empty) < 0.5f);
            CHECK(h_missing < h_empty - 10.0f);

            snprintf(ft->session_id, sizeof ft->session_id, "sess_orig_99");
            ft->session_fork_pending = true;
            h.mcode.cli_status.available[APP_AGENT_CLAUDE] = prev_claude_avail;

            /* Open model picker on Claude thread: refresh icon visible alongside provider rail */
            step_frames(&h, 2);
            cui_rect mbtn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "model-btn"));
            CHECK(mbtn_r.w > 20.0f && mbtn_r.h > 20.0f);
            click_rect_center(&h, mbtn_r);
            step_frames(&h, 3);
            CHECK(cui_popover_is_open(h.ui, "model-picker-pop"));
            save_screenshot(&h, "70_claude_model_picker_dark.png");

            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "71_claude_model_picker_light.png");

            /* Spinner state when loading_claude is active renders cleanly */
            h.mcode.models.loading_claude = true;
            step_frames(&h, 2);
            h.mcode.models.loading_claude = false;

            press_key(&h, CUI_KEY_ESCAPE, 0);
            step_frames(&h, 2);
            CHECK(!cui_popover_is_open(h.ui, "model-picker-pop"));
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
        }
    }

    /* TEST 37: Project Search (regex + glob filters + Replace All confirm) & large file editing */
    {
        mcode_project *p0 = (h.mcode.store.project_count > 0) ? &h.mcode.store.projects[0] : NULL;
        CHECK(p0 != NULL);
        if (p0) {
            char ferr[128] = "";
            const char *sr_src = "int legacy_val_1 = 10;\nint legacy_val_2 = 20;\n";
            const char *sr_doc = "docs mention legacy_val_9\n";
            CHECK(mcode_file_write(p0->path, "src/sr_target.c", sr_src, strlen(sr_src), ferr, sizeof ferr));
            CHECK(mcode_file_write(p0->path, "docs/sr_skip.md", sr_doc, strlen(sr_doc), ferr, sizeof ferr));

            /* Open src/sr_target.c in an inspector tab so Replace All verifies live open-tab sync */
            mcode_ui_open_file_preview(&h.mcode, h.ui, p0->path, "src/sr_target.c");
            step_frames(&h, 3);
            CHECK(h.mcode.active_tab >= 0 &&
                  h.mcode.tabs[h.mcode.active_tab].text != NULL &&
                  strstr(h.mcode.tabs[h.mcode.active_tab].text, "legacy_val_1") != NULL);

            /* Open Project Search via shortcut */
            press_key(&h, CUI_KEY_G, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
            step_frames(&h, 3);
            CHECK(h.mcode.project_search_open);

            /* Configure regex + glob include/exclude + replace and run search */
            h.mcode.project_search_regex = true;
            h.mcode.project_search_case = true;
            snprintf(h.mcode.project_search_query, sizeof h.mcode.project_search_query,
                     "legacy_val_([0-9]+)");
            snprintf(h.mcode.project_search_replace, sizeof h.mcode.project_search_replace,
                     "modern_val_$1");
            snprintf(h.mcode.project_search_include, sizeof h.mcode.project_search_include,
                     "src/**");
            snprintf(h.mcode.project_search_exclude, sizeof h.mcode.project_search_exclude,
                     "*.md");
            step_frames(&h, 2);
            cui_rect search_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Search"));
            CHECK(search_btn_r.w > 20.0f && search_btn_r.h > 16.0f);
            click_rect_center(&h, search_btn_r);
            step_frames(&h, 3);
            CHECK(h.mcode.project_search_hit_count == 2);
            CHECK(h.mcode.project_search_err[0] == '\0');
            if (h.mcode.project_search_hit_count == 2) {
                CHECK_STR(h.mcode.project_search_hits[0].rel_path, "src/sr_target.c");
            }
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            save_screenshot(&h, "72_project_search_regex_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "73_project_search_regex_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Click Replace All -> opens inline confirmation bar */
            cui_rect repl_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Replace All"));
            CHECK(repl_btn_r.w > 30.0f && repl_btn_r.h > 16.0f);
            click_rect_center(&h, repl_btn_r);
            step_frames(&h, 3);
            CHECK(h.mcode.project_search_confirm_replace);
            save_screenshot(&h, "74_project_search_confirm_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "75_project_search_confirm_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Click Confirm Replace -> applies regex capture replace and reloads clean open tab */
            cui_rect conf_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Confirm Replace"));
            CHECK(conf_btn_r.w > 40.0f && conf_btn_r.h > 16.0f);
            click_rect_center(&h, conf_btn_r);
            step_frames(&h, 3);
            CHECK(!h.mcode.project_search_confirm_replace);
            CHECK(strstr(h.mcode.project_search_status, "Replaced 2 occurrences in 1 file") != NULL);
            CHECK(h.mcode.project_search_hit_count == 0);
            check_file_contains(p0->path, "src/sr_target.c", "modern_val_1");
            check_file_contains(p0->path, "src/sr_target.c", "modern_val_2");
            check_file_contains(p0->path, "docs/sr_skip.md", "legacy_val_9");
            CHECK(h.mcode.active_tab >= 0 &&
                  h.mcode.tabs[h.mcode.active_tab].text != NULL &&
                  strstr(h.mcode.tabs[h.mcode.active_tab].text, "modern_val_1") != NULL);

            /* Invalid regex surfaces clear error alert without crashing */
            snprintf(h.mcode.project_search_query, sizeof h.mcode.project_search_query, "[bad");
            step_frames(&h, 2);
            search_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Search"));
            click_rect_center(&h, search_btn_r);
            step_frames(&h, 2);
            CHECK(h.mcode.project_search_err[0] != '\0');
            press_key(&h, CUI_KEY_ESCAPE, 0);
            step_frames(&h, 2);
            CHECK(!h.mcode.project_search_open);

            /* Large file > 512 KB (650 KB) opens directly editable without truncation */
            size_t sz650 = 650u * 1024u;
            char *big650 = malloc(sz650 + 1);
            CHECK(big650 != NULL);
            if (big650) {
                memset(big650, 'x', sz650);
                for (size_t k = 79; k < sz650; k += 80) big650[k] = '\n';
                memcpy(big650 + sz650 - 12, "TAIL_650K!!\n", 12);
                big650[sz650] = '\0';
                CHECK(mcode_file_write(p0->path, "src/big_650k.txt", big650, sz650, ferr, sizeof ferr));
                free(big650);

                mcode_ui_open_file_preview(&h.mcode, h.ui, p0->path, "src/big_650k.txt");
                step_frames(&h, 3);
                CHECK(h.mcode.active_tab >= 0);
                if (h.mcode.active_tab >= 0) {
                    mcode_inspector_tab *bt = &h.mcode.tabs[h.mcode.active_tab];
                    CHECK(!bt->truncated && !bt->is_binary);
                    CHECK(bt->text != NULL && strstr(bt->text + sz650 - 32, "TAIL_650K!!") != NULL);
                }
            }

            /* Very large file > 4 MB (4.1 MB) opens read-only with "Load Full File" button */
            size_t sz41 = (size_t)MCODE_FS_DEFAULT_MAX_BYTES + 100u * 1024u;
            char *big41 = malloc(sz41 + 1);
            CHECK(big41 != NULL);
            if (big41) {
                memset(big41, 'y', sz41);
                for (size_t k = 79; k < sz41; k += 80) big41[k] = '\n';
                memcpy(big41 + sz41 - 12, "TAIL_41MB!!\n", 12);
                big41[sz41] = '\0';
                CHECK(mcode_file_write(p0->path, "src/huge_41m.txt", big41, sz41, ferr, sizeof ferr));
                free(big41);

                mcode_ui_open_file_preview(&h.mcode, h.ui, p0->path, "src/huge_41m.txt");
                step_frames(&h, 3);
                CHECK(h.mcode.active_tab >= 0 && h.mcode.tabs[h.mcode.active_tab].truncated);
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 3);
                save_screenshot(&h, "76_large_file_banner_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "77_large_file_banner_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                cui_rect load_full_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Load Full File"));
                CHECK(load_full_r.w > 40.0f && load_full_r.h > 16.0f);
                click_rect_center(&h, load_full_r);
                step_frames(&h, 3);
                if (h.mcode.active_tab >= 0) {
                    mcode_inspector_tab *ht = &h.mcode.tabs[h.mcode.active_tab];
                    CHECK(!ht->truncated && ht->full_loaded);
                    CHECK(ht->text != NULL && strstr(ht->text + sz41 - 32, "TAIL_41MB!!") != NULL);
                }
            }
            mcode_ui_close_inspector(&h.mcode);
            step_frames(&h, 2);
        }
    }

    /* ====================================================================== */
    /* Audit regression suite: UAF, isolation, terminal focus, FS, find, etc. */
    /* ====================================================================== */
    {
        mcode_project *p0 = h.mcode.store.project_count > 0 ? &h.mcode.store.projects[0] : NULL;
        CHECK(p0 != NULL);
        if (p0) {
            char ferr[128] = "";

            /* 1. Send-to-Chat selection with NO active thread selected (UAF regression) */
            CHECK(mcode_file_write(p0->path, "src/uaf_sel.c", "int alpha = 1;\nint beta = 2;\n",
                                   29, ferr, sizeof ferr));
            mcode_ui_open_file_preview(&h.mcode, h.ui, p0->path, "src/uaf_sel.c");
            step_frames(&h, 3);
            CHECK(h.mcode.active_tab >= 0);
            if (h.mcode.active_tab >= 0) {
                mcode_inspector_tab *ut = &h.mcode.tabs[h.mcode.active_tab];
                cui_push_id_int(h.ui, ut->id ? ut->id : 1);
                cui_push_id_int(h.ui, ut->reload_gen);
                cui_code_editor_select(h.ui, "mcode-file-editor", 0, 14);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                step_frames(&h, 3);
                h.mcode.store.selected_thread_id[0] = '\0';
                /* Primary+L triggers send_inspector_tab_to_chat -> creates draft thread,
                 * closing clean tabs while still reading the copied selection! */
                press_key(&h, CUI_KEY_L, CUI_MOD_PRIMARY);
                step_frames(&h, 3);
                mcode_thread *nt = mcode_store_selected_thread(&h.mcode.store);
                CHECK(nt != NULL);
                if (nt) {
                    CHECK(strstr(mcode_str_cstr(&nt->composer_draft), "int alpha = 1;") != NULL);
                }
            }

            /* 2. Clean open file tab reloads cleanly on disk change (overlapping snprintf regression) */
            mcode_ui_open_file_preview(&h.mcode, h.ui, p0->path, "src/uaf_sel.c");
            step_frames(&h, 2);
            CHECK(mcode_file_write(p0->path, "src/uaf_sel.c", "int reloaded_ok = 42;\n",
                                   22, ferr, sizeof ferr));
            mcode_ui_sync_open_file_tabs(&h.mcode, p0->path);
            step_frames(&h, 2);
            CHECK(h.mcode.active_tab >= 0 &&
                  h.mcode.tabs[h.mcode.active_tab].text != NULL &&
                  strstr(h.mcode.tabs[h.mcode.active_tab].text, "reloaded_ok") != NULL &&
                  strcmp(h.mcode.tabs[h.mcode.active_tab].rel_path, "src/uaf_sel.c") == 0);

            /* 3. Non-forced Primary+S blocks recreating a file deleted on disk */
            if (h.mcode.active_tab >= 0) {
                h.mcode.tabs[h.mcode.active_tab].dirty = true;
                CHECK(mcode_file_delete(p0->path, "src/uaf_sel.c", ferr, sizeof ferr));
                press_key(&h, CUI_KEY_S, CUI_MOD_PRIMARY);
                step_frames(&h, 2);
                CHECK(!mcode_file_stat(p0->path, "src/uaf_sel.c", NULL, NULL, NULL));
                CHECK(h.mcode.tabs[h.mcode.active_tab].disk_deleted);
            }
            mcode_ui_close_inspector(&h.mcode);
            step_frames(&h, 2);

            /* 4. Clone URL starting with '-' is rejected (command injection regression) */
            CHECK(!mcode_ui_start_clone(&h.mcode, h.ui, "  --upload-pack=sh  ", p0->path, "evil_repo"));
            CHECK(h.mcode.project_dialog_err[0] != '\0');

            /* 5. Per-thread thread-title & thread-composer isolation across thread switch */
            mcode_thread *ta = mcode_store_add_thread(&h.mcode.store, p0, "Title Alpha",
                                                      APP_AGENT_CLAUDE, "", false, p0->path, "main");
            mcode_thread *tb = mcode_store_add_thread(&h.mcode.store, p0, "Title Beta",
                                                      APP_AGENT_CLAUDE, "", false, p0->path, "main");
            CHECK(ta != NULL && tb != NULL);
            if (ta && tb) {
                char ta_id[MCODE_ID_MAX], tb_id[MCODE_ID_MAX];
                snprintf(ta_id, sizeof ta_id, "%s", ta->id);
                snprintf(tb_id, sizeof tb_id, "%s", tb->id);
                mcode_thread_set_composer_draft(ta, "Draft Alpha");
                mcode_thread_set_composer_draft(tb, "Draft Beta");

                mcode_ui_select_thread(&h.mcode, ta_id);
                step_frames(&h, 3);
                /* Edit composer on thread A so undo history records Draft Alpha */
                mcode_ui_focus_composer(&h.mcode, h.ui);
                step_frames(&h, 2);
                type_text(&h, " edited");
                step_frames(&h, 2);
                /* Switch to thread B and hit Primary+Z: must NOT overwrite Draft Beta with Draft Alpha */
                mcode_ui_select_thread(&h.mcode, tb_id);
                step_frames(&h, 3);
                mcode_ui_focus_composer(&h.mcode, h.ui);
                step_frames(&h, 2);
                press_key(&h, CUI_KEY_Z, CUI_MOD_PRIMARY);
                step_frames(&h, 2);
                mcode_thread *tb_now = mcode_store_find_thread(&h.mcode.store, tb_id);
                CHECK(tb_now != NULL && strcmp(mcode_str_cstr(&tb_now->composer_draft), "Draft Beta") == 0);

                /* Find-in-Chat non-matching query clears chat_find_scroll_pending (no redraw spin) */
                (void)mcode_thread_add_turn(tb_now, "Sample turn text");
                step_frames(&h, 3);
                h.mcode.chat_find_open = true;
                snprintf(h.mcode.chat_find_query, sizeof h.mcode.chat_find_query, "zzzz_never_matches");
                h.mcode.chat_find_scroll_pending = true;
                h.mcode.chat_find_scroll_turn = 99;
                step_frames(&h, 3);
                CHECK(!h.mcode.chat_find_scroll_pending);
                h.mcode.chat_find_open = false;
                step_frames(&h, 2);

                /* Failed prompt send restores composer draft instead of wiping it */
                char saved_claude_bin[MCODE_PATH_MAX];
                snprintf(saved_claude_bin, sizeof saved_claude_bin, "%s", h.chrome.settings.mcode.claude_bin);
                snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin,
                         "/nonexistent/mcode-missing-cli-binary");
                h.mcode.cli_status.available[APP_AGENT_CLAUDE] = false;
                mcode_thread_set_composer_draft(tb_now, "Keep my unsent draft");
                mcode_ui_focus_composer(&h.mcode, h.ui);
                step_frames(&h, 2);
                press_key(&h, CUI_KEY_ENTER, 0);
                step_frames(&h, 3);
                CHECK_STR(mcode_str_cstr(&tb_now->composer_draft), "Keep my unsent draft");
                snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin,
                         "%s", saved_claude_bin);
            }

            /* 6. Terminal focus shortcut isolation + tab index adjustment + exited Restart UI */
            CHECK(mcode_file_write(p0->path, "src/term_focus.c", "int x = 1;\n", 11, ferr, sizeof ferr));
            mcode_ui_open_file_preview(&h.mcode, h.ui, p0->path, "src/term_focus.c");
            h.mcode.store.show_terminal_panel = true;
            mcode_ui_destroy_all_terminals(&h.mcode);
            CHECK(mcode_ui_add_terminal_tab(&h.mcode, p0->path, p0->id));
            CHECK(mcode_ui_add_terminal_tab(&h.mcode, p0->path, p0->id));
            CHECK(mcode_ui_add_terminal_tab(&h.mcode, p0->path, p0->id));
            CHECK(h.mcode.term_count == 3 && h.mcode.active_term == 2);
            int kept_term_id = h.mcode.terms[2].id;
            mcode_ui_close_terminal_tab(&h.mcode, 0);
            CHECK(h.mcode.term_count == 2 && h.mcode.active_term == 1 &&
                  h.mcode.terms[h.mcode.active_term].id == kept_term_id);

            /* Focus terminal while a File tab is open -> Primary+F opens terminal find, not editor */
            h.mcode.term_want_focus = true;
            h.mcode.term_search_open = false;
            step_frames(&h, 4);
            CHECK(mcode_ui_terminal_is_focused(&h.mcode, h.ui));
            press_key(&h, CUI_KEY_F, CUI_MOD_PRIMARY);
            step_frames(&h, 3);
            CHECK(h.mcode.term_search_open);

            /* Ctrl+J / toggle_terminal closes focused terminal (also exercises Linux/Windows Ctrl path on macOS) */
            h.mcode.term_search_open = false;
            h.mcode.term_want_focus = true;
            step_frames(&h, 3);
            CHECK(mcode_ui_terminal_is_focused(&h.mcode, h.ui));
            {
                int kb = app_settings_find_keybinding(&h.chrome.settings, "toggle_terminal");
                cui_key_combo saved_combo = (kb >= 0) ? h.chrome.settings.keybindings[kb].combo
                                                      : (cui_key_combo){ CUI_MOD_PRIMARY, CUI_KEY_J };
                if (kb >= 0) {
                    h.chrome.settings.keybindings[kb].combo = (cui_key_combo){ CUI_MOD_CTRL, CUI_KEY_J };
                }
                press_key(&h, CUI_KEY_J, CUI_MOD_CTRL);
                step_frames(&h, 2);
                CHECK(!h.mcode.store.show_terminal_panel);
                if (kb >= 0) {
                    h.chrome.settings.keybindings[kb].combo = saved_combo;
                }
                h.mcode.store.show_terminal_panel = true;
                step_frames(&h, 2);
            }

            /* Clicking a terminal quick action sends Ctrl+C first to cancel a running command */
            {
                int saved_action_count = p0->action_count;
                mcode_quick_action saved_action0 = p0->actions[0];
                snprintf(p0->actions[0].name, sizeof p0->actions[0].name, "EchoCheck");
#ifdef _WIN32
                wait_win_term_prompt(&h);
                bool win_ps_qa = mcode_default_terminal_shell(NULL, 0);
                snprintf(p0->actions[0].command, sizeof p0->actions[0].command, "%s",
                         win_ps_qa ? "echo ('QA_'+'CANCEL_OK_77')" : "echo QA_^CANCEL_OK_77");
                const char *qa_block = win_ps_qa ? "Start-Sleep 30\r" : "ping -n 30 127.0.0.1 >nul\r";
#else
                snprintf(p0->actions[0].command, sizeof p0->actions[0].command, "echo QA_\"\"CANCEL_OK_77");
                const char *qa_block = "sleep 30\r";
#endif
                if (p0->action_count < 1) p0->action_count = 1;
                h.mcode.term_search_open = false;
                step_frames(&h, 3);

                cui_vterm_session *qa_ts = mcode_ui_active_terminal(&h.mcode);
                CHECK(qa_ts != NULL);
                if (qa_ts) {
                    cui_vterm_write(qa_ts, qa_block, strlen(qa_block));
                    for (int wi = 0; wi < 150; ++wi) {
                        step_frames(&h, 1);
#ifdef _WIN32
                        if (wi >= 20) break;
                        Sleep(20);
#else
                        int cpid = cui_vterm_child_pid(qa_ts), fpid = cui_vterm_fg_pid(qa_ts);
                        if (cpid > 0 && fpid > 0 && fpid != cpid) break;
                        usleep(20000);
#endif
                    }
                    cui_push_id_int(h.ui, 100);
                    cui_rect qa_btn = cui_get_rect(h.ui, cui_make_id(h.ui, "EchoCheck"));
                    cui_pop_id(h.ui);
                    CHECK(qa_btn.w > 30.0f && qa_btn.h > 14.0f);
                    click_rect_center(&h, qa_btn);

                    bool saw_qa_out = false;
                    for (int wi = 0; wi < 200 && !saw_qa_out; ++wi) {
                        step_frames(&h, 1);
                        char *scr = cui_vterm_copy_screen(qa_ts);
                        if (scr && strstr(scr, "QA_CANCEL_OK_77") != NULL) saw_qa_out = true;
                        free(scr);
#ifdef _WIN32
                        Sleep(20);
#else
                        usleep(20000);
#endif
                    }
                    CHECK(saw_qa_out);
                }
                p0->actions[0] = saved_action0;
                p0->action_count = saved_action_count;
                step_frames(&h, 2);
            }

            /* Exited terminal tab displays Restart button cleanly in both themes */
#ifndef _WIN32
            {
                const char *true_argv[] = { "/usr/bin/true", NULL };
                if (mcode_ui_add_terminal_tab_cmd(&h.mcode, p0->path, p0->id, "Exited Tab",
                                                  "/usr/bin/true", true_argv)) {
                    for (int wi = 0; wi < 40; ++wi) {
                        bool running = false;
                        mcode_ui_poll_terminals(&h.mcode, &running);
                        cui_vterm_session *ts = mcode_ui_active_terminal(&h.mcode);
                        if (ts && cui_vterm_has_exited(ts)) break;
                        usleep(15000);
                    }
                    h.mcode.term_search_open = false;
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 4);
                    cui_rect rst_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Restart"));
                    CHECK(rst_r.w > 30.0f && rst_r.h > 14.0f);
                    save_screenshot(&h, "78_terminal_restart_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 4);
                    save_screenshot(&h, "79_terminal_restart_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);
                }
            }
#endif
            h.mcode.store.show_terminal_panel = false;
            mcode_ui_destroy_all_terminals(&h.mcode);
            mcode_ui_close_inspector(&h.mcode);
            step_frames(&h, 2);

            /* 7. Project Search clears stale hits when root changes */
            snprintf(h.mcode.project_search_root, sizeof h.mcode.project_search_root, "/old/other/project");
            h.mcode.project_search_hit_count = 3;
            snprintf(h.mcode.project_search_last_query, sizeof h.mcode.project_search_last_query, "stale");
            mcode_ui_open_project_search(&h.mcode, h.ui);
            CHECK(h.mcode.project_search_hit_count == 0);
            CHECK_STR(h.mcode.project_search_last_query, "");
            h.mcode.project_search_open = false;

            /* 8. Folder rename modal updates open child file tab rel_path & title */
            CHECK(mcode_dir_create(p0->path, "ren_from", ferr, sizeof ferr));
            CHECK(mcode_file_write(p0->path, "ren_from/nested.txt", "hello\n", 6, ferr, sizeof ferr));
            mcode_ui_open_file_preview(&h.mcode, h.ui, p0->path, "ren_from/nested.txt");
            step_frames(&h, 2);
            h.mcode.fs_modal_open = true;
            h.mcode.fs_modal_kind = MCODE_FS_MODAL_RENAME;
            snprintf(h.mcode.fs_modal_workdir, sizeof h.mcode.fs_modal_workdir, "%s", p0->path);
            snprintf(h.mcode.fs_modal_target, sizeof h.mcode.fs_modal_target, "ren_from");
            snprintf(h.mcode.fs_modal_input, sizeof h.mcode.fs_modal_input, "ren_to");
            step_frames(&h, 2);
            cui_id ren_dlg_id = cui_make_id(h.ui, "Rename");
            cui_push_id_int(h.ui, (int)ren_dlg_id);
            cui_rect ren_btn = cui_get_rect(h.ui, cui_make_id(h.ui, "Rename"));
            cui_pop_id(h.ui);
            if (ren_btn.w > 20.0f && ren_btn.h > 14.0f) {
                click_rect_center(&h, ren_btn);
                step_frames(&h, 3);
                CHECK(!h.mcode.fs_modal_open);
                CHECK(h.mcode.active_tab >= 0);
                if (h.mcode.active_tab >= 0) {
                    CHECK_STR(h.mcode.tabs[h.mcode.active_tab].rel_path, "ren_to/nested.txt");
                    CHECK_STR(h.mcode.tabs[h.mcode.active_tab].title, "nested.txt");
                }
            }
            h.mcode.fs_modal_open = false;
            mcode_ui_close_inspector(&h.mcode);
            step_frames(&h, 2);

            /* 9. Finished turn collapses thinking/tools/commentary into "Worked for ..." */
            mcode_thread *wt = mcode_store_add_thread(&h.mcode.store, p0, "Collapsed Work Summary",
                                                      APP_AGENT_CLAUDE, "", false, p0->path, "main");
            CHECK(wt != NULL);
            if (wt) {
                wt->is_draft = false;
                mcode_turn *tr = mcode_thread_add_turn(wt, "Check build, lint, typecheck, and tests");
                CHECK(tr != NULL);
                if (tr) {
                    tr->running = true;
                    tr->duration_sec = 266.0f;

                    mcode_block *r0 = mcode_turn_add_block(tr, MCODE_BLOCK_REASONING);
                    if (r0) { r0->thinking = false; r0->duration_sec = 94.0f; mcode_str_set(&r0->text, "Checking lint, typecheck, and test scripts in package.json."); }

                    mcode_block *t1 = mcode_turn_add_block(tr, MCODE_BLOCK_TOOL);
                    if (t1) {
                        snprintf(t1->tool_name, sizeof t1->tool_name, "Read");
                        snprintf(t1->tool_detail, sizeof t1->tool_detail, "package.json");
                        mcode_str_set(&t1->output, "{\"scripts\":{\"lint\":\"ray lint\"}}");
                        t1->status = CUI_TASK_DONE;
                        t1->duration_sec = 2.0f;
                    }
                    mcode_block *t2 = mcode_turn_add_block(tr, MCODE_BLOCK_TOOL);
                    if (t2) {
                        snprintf(t2->tool_name, sizeof t2->tool_name, "Bash");
                        snprintf(t2->tool_detail, sizeof t2->tool_detail, "npm run lint");
                        mcode_str_set(&t2->input, "npm run lint");
                        mcode_str_set(&t2->output, "whatsapp-api.tsx: missing semicolon");
                        t2->status = CUI_TASK_DONE;
                        t2->duration_sec = 8.0f;
                    }

                    mcode_block *r3 = mcode_turn_add_block(tr, MCODE_BLOCK_REASONING);
                    if (r3) { r3->thinking = false; r3->duration_sec = 58.0f; mcode_str_set(&r3->text, "Running tsc --noEmit to collect all type errors."); }

                    mcode_block *c4 = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
                    if (c4) mcode_str_set(&c4->text, "Checking TypeScript compiler diagnostics next.");

                    mcode_block *t5 = mcode_turn_add_block(tr, MCODE_BLOCK_TOOL);
                    if (t5) {
                        snprintf(t5->tool_name, sizeof t5->tool_name, "Read");
                        snprintf(t5->tool_detail, sizeof t5->tool_detail, "src/whatsapp-api.tsx");
                        t5->status = CUI_TASK_DONE;
                        t5->duration_sec = 1.0f;
                    }
                    mcode_block *t6 = mcode_turn_add_block(tr, MCODE_BLOCK_TOOL);
                    if (t6) {
                        snprintf(t6->tool_name, sizeof t6->tool_name, "Bash");
                        snprintf(t6->tool_detail, sizeof t6->tool_detail, "npx tsc --noEmit");
                        mcode_str_set(&t6->input, "npx tsc --noEmit");
                        mcode_str_set(&t6->output, "Found 12 errors in 9 files.");
                        t6->status = CUI_TASK_DONE;
                        t6->duration_sec = 6.0f;
                    }

                    mcode_block *r7 = mcode_turn_add_block(tr, MCODE_BLOCK_REASONING);
                    if (r7) { r7->thinking = false; r7->duration_sec = 51.0f; mcode_str_set(&r7->text, "Organizing the final report clearly."); }

                    mcode_block *f8 = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
                    if (f8) {
                        mcode_str_set(&f8->text,
                            "Here is what I found checking the repo (build, lint, typecheck, and tests):\n\n"
                            "### Failing checks\n\n"
                            "1. `npm run lint` fails with a Prettier error in `whatsapp-api.tsx`.\n"
                            "2. `npx tsc --noEmit` fails with 12 errors across 9 files.");
                    }

                    mcode_ui_select_thread(&h.mcode, wt->id);
                    h.mcode.active_tab = -1;
                    h.mcode.store.show_diff_panel = false;
                    h.mcode.store.show_terminal_panel = false;
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 6);

                    /* While running: individual work rows are visible and no collapsed summary exists */
                    cui_rect run_work_r, run_r0_r, run_t1_r, run_c4_r, run_f8_r;
                    cui_push_id(h.ui, "thread-transcript");
                    cui_push_id(h.ui, wt->id);
                    cui_push_id_int(h.ui, 0);
                    run_work_r = cui_get_rect(h.ui, cui_make_id(h.ui, "work-0-0"));
                    run_r0_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0"));
                    run_t1_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tgrp-0-1"));
                    run_c4_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-4"));
                    run_f8_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-8"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(run_work_r.w <= 0.1f && run_work_r.h <= 0.1f);
                    CHECK(run_r0_r.w > 40.0f && run_r0_r.h > 14.0f);
                    CHECK(run_t1_r.w > 40.0f && run_t1_r.h > 14.0f);
                    CHECK(run_c4_r.w > 40.0f && run_c4_r.h > 12.0f);
                    CHECK(run_f8_r.w > 80.0f && run_f8_r.h > 40.0f);

                    /* Once finished: collapses all thinking/tools/commentary into "Worked for 4m 26s" */
                    tr->running = false;
                    step_frames(&h, 6);

                    cui_rect col_work_r, col_inner_r0, col_inner_t1, col_f8_r;
                    cui_push_id(h.ui, "thread-transcript");
                    cui_push_id(h.ui, wt->id);
                    cui_push_id_int(h.ui, 0);
                    col_work_r = cui_get_rect(h.ui, cui_make_id(h.ui, "work-0-0"));
                    col_f8_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-8"));
                    cui_push_id(h.ui, "work-0-0");
                    col_inner_r0 = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0"));
                    col_inner_t1 = cui_get_rect(h.ui, cui_make_id(h.ui, "tgrp-0-1"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(col_work_r.w > 60.0f && col_work_r.h > 14.0f);
                    CHECK(col_inner_r0.h <= 0.1f && col_inner_t1.h <= 0.1f);
                    CHECK(col_f8_r.w > 80.0f && col_f8_r.h > 40.0f);
                    CHECK(col_f8_r.y > col_work_r.y && col_f8_r.y < col_work_r.y + 60.0f);
                    CHECK(col_f8_r.y < run_f8_r.y - 80.0f);

                    save_screenshot(&h, "80_turn_work_collapsed_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 4);
                    save_screenshot(&h, "81_turn_work_collapsed_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 4);

                    /* Click "Worked for 4m 26s" to expand and reveal nested thinking/tools/commentary */
                    click_rect_center(&h, col_work_r);
                    step_frames(&h, 24);

                    cui_rect exp_inner_r0, exp_inner_t1, exp_inner_c4, exp_inner_r7, exp_f8_r;
                    cui_push_id(h.ui, "thread-transcript");
                    cui_push_id(h.ui, wt->id);
                    cui_push_id_int(h.ui, 0);
                    exp_f8_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-8"));
                    cui_push_id(h.ui, "work-0-0");
                    exp_inner_r0 = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0"));
                    exp_inner_t1 = cui_get_rect(h.ui, cui_make_id(h.ui, "tgrp-0-1"));
                    exp_inner_c4 = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-4"));
                    exp_inner_r7 = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-7"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(exp_inner_r0.w > 40.0f && exp_inner_r0.h > 14.0f);
                    CHECK(exp_inner_t1.w > 40.0f && exp_inner_t1.h > 14.0f);
                    CHECK(exp_inner_c4.w > 40.0f && exp_inner_c4.h > 12.0f);
                    CHECK(exp_inner_r7.w > 40.0f && exp_inner_r7.h > 14.0f);
                    CHECK(exp_f8_r.y > col_f8_r.y + 100.0f);

                    save_screenshot(&h, "82_turn_work_expanded_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 4);
                    save_screenshot(&h, "83_turn_work_expanded_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 4);

                    /* Nested click on inner Thought row expands inside the open work section */
                    click_rect_center(&h, exp_inner_r0);
                    step_frames(&h, 24);
                    cui_rect exp2_f8_r;
                    cui_push_id(h.ui, "thread-transcript");
                    cui_push_id(h.ui, wt->id);
                    cui_push_id_int(h.ui, 0);
                    exp2_f8_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-8"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(exp2_f8_r.y > exp_f8_r.y + 10.0f);

                    /* Click "Worked for 4m 26s" again -> folds everything back cleanly */
                    click_rect_center(&h, col_work_r);
                    step_frames(&h, 24);
                    cui_rect re_col_f8_r;
                    cui_push_id(h.ui, "thread-transcript");
                    cui_push_id(h.ui, wt->id);
                    cui_push_id_int(h.ui, 0);
                    re_col_f8_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-8"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(re_col_f8_r.y < col_work_r.y + 60.0f);
                }

                /* Edge cases: single thought (no double wrap), trailing tool after text, steer split */
                mcode_turn *t_single = mcode_thread_add_turn(wt, "Quick question");
                if (t_single) {
                    t_single->running = false;
                    t_single->duration_sec = 12.0f;
                    mcode_block *sr = mcode_turn_add_block(t_single, MCODE_BLOCK_REASONING);
                    if (sr) { sr->duration_sec = 12.0f; mcode_str_set(&sr->text, "Single thought"); }
                    mcode_block *st = mcode_turn_add_block(t_single, MCODE_BLOCK_TEXT);
                    if (st) mcode_str_set(&st->text, "Direct answer.");
                }
                mcode_turn *t_trail = mcode_thread_add_turn(wt, "Explain and clean up");
                if (t_trail) {
                    t_trail->running = false;
                    t_trail->duration_sec = 9.0f;
                    mcode_block *b0 = mcode_turn_add_block(t_trail, MCODE_BLOCK_REASONING);
                    if (b0) { b0->duration_sec = 4.0f; mcode_str_set(&b0->text, "Thinking"); }
                    mcode_block *b1 = mcode_turn_add_block(t_trail, MCODE_BLOCK_TOOL);
                    if (b1) { snprintf(b1->tool_name, sizeof b1->tool_name, "Read"); b1->status = CUI_TASK_DONE; b1->duration_sec = 2.0f; }
                    mcode_block *b2 = mcode_turn_add_block(t_trail, MCODE_BLOCK_TEXT);
                    if (b2) mcode_str_set(&b2->text, "Visible answer before trailing cleanup tool.");
                    mcode_block *b3 = mcode_turn_add_block(t_trail, MCODE_BLOCK_TOOL);
                    if (b3) { snprintf(b3->tool_name, sizeof b3->tool_name, "Bash"); b3->status = CUI_TASK_DONE; b3->duration_sec = 3.0f; }
                }
                mcode_turn *t_steer = mcode_thread_add_turn(wt, "Do A");
                if (t_steer) {
                    t_steer->running = false;
                    t_steer->duration_sec = 25.0f;
                    mcode_block *s0 = mcode_turn_add_block(t_steer, MCODE_BLOCK_REASONING);
                    if (s0) { s0->duration_sec = 5.0f; mcode_str_set(&s0->text, "Plan A"); }
                    mcode_block *s1 = mcode_turn_add_block(t_steer, MCODE_BLOCK_TOOL);
                    if (s1) { snprintf(s1->tool_name, sizeof s1->tool_name, "Read"); s1->status = CUI_TASK_DONE; s1->duration_sec = 3.0f; }
                    mcode_block *s2 = mcode_turn_add_block(t_steer, MCODE_BLOCK_TEXT);
                    if (s2) mcode_str_set(&s2->text, "Finished A.");
                    mcode_block *s3 = mcode_turn_add_block(t_steer, MCODE_BLOCK_STEER);
                    if (s3) mcode_str_set(&s3->text, "Also do B");
                    mcode_block *s4 = mcode_turn_add_block(t_steer, MCODE_BLOCK_REASONING);
                    if (s4) { s4->duration_sec = 6.0f; mcode_str_set(&s4->text, "Plan B"); }
                    mcode_block *s5 = mcode_turn_add_block(t_steer, MCODE_BLOCK_TOOL);
                    if (s5) { snprintf(s5->tool_name, sizeof s5->tool_name, "Bash"); s5->status = CUI_TASK_DONE; s5->duration_sec = 4.0f; }
                    mcode_block *s6 = mcode_turn_add_block(t_steer, MCODE_BLOCK_TEXT);
                    if (s6) mcode_str_set(&s6->text, "Finished B too.");
                }
                step_frames(&h, 6);

                cui_rect s1_work, s1_r0, t2_work, t2_txt, t3_work_a, t3_txt_a, t3_work_b, t3_txt_b;
                cui_push_id(h.ui, "thread-transcript");
                cui_push_id(h.ui, wt->id);
                cui_push_id_int(h.ui, 1);
                s1_work = cui_get_rect(h.ui, cui_make_id(h.ui, "work-1-0"));
                s1_r0 = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-1-0"));
                cui_pop_id(h.ui);
                cui_push_id_int(h.ui, 2);
                t2_work = cui_get_rect(h.ui, cui_make_id(h.ui, "work-2-0"));
                t2_txt = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-2-2"));
                cui_pop_id(h.ui);
                cui_push_id_int(h.ui, 3);
                t3_work_a = cui_get_rect(h.ui, cui_make_id(h.ui, "work-3-0"));
                t3_txt_a = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-3-2"));
                t3_work_b = cui_get_rect(h.ui, cui_make_id(h.ui, "work-3-4"));
                t3_txt_b = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-3-6"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);

                CHECK(s1_work.w <= 0.1f && s1_r0.w > 40.0f && s1_r0.h > 14.0f);
                CHECK(t2_work.w > 60.0f && t2_txt.w > 80.0f && t2_txt.h > 12.0f);
                CHECK(t3_work_a.w > 40.0f && t3_txt_a.w > 40.0f &&
                      t3_work_b.w > 40.0f && t3_txt_b.w > 40.0f);
            }

            /* Running turn with multiple thinking blocks: collapse all old thinkings, expand only latest */
            mcode_thread *lt = mcode_store_add_thread(&h.mcode.store, p0, "Latest thinking only",
                                                      APP_AGENT_AGY, "", false, p0->path, "main");
            CHECK(lt != NULL);
            if (lt) {
                lt->is_draft = false;
                mcode_turn *tr = mcode_thread_add_turn(lt, "Investigate persistence race");
                CHECK(tr != NULL);
                if (tr) {
                    tr->running = true;
                    mcode_block *r0 = mcode_turn_add_block(tr, MCODE_BLOCK_REASONING);
                    if (r0) {
                        r0->thinking = true;
                        r0->duration_sec = 16.0f;
                        mcode_str_set(&r0->text,
                            "Line 2218 reveals divergent persistence strategies within the storage layer "
                            "where thread records rely on tombstones and conflict updates.\n\n"
                            "Log trace reconstruction confirms a multi-instance race condition.");
                    }

                    mcode_ui_select_thread(&h.mcode, lt->id);
                    h.mcode.active_tab = -1;
                    h.mcode.store.show_diff_panel = false;
                    h.mcode.store.show_terminal_panel = false;
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 8);

                    cui_rect r0_head, r0_body;
                    cui_push_id(h.ui, "thread-transcript");
                    cui_push_id(h.ui, lt->id);
                    cui_push_id_int(h.ui, 0);
                    cui_id r0_id = cui_make_id(h.ui, "blk-0-0");
                    r0_head = cui_get_rect(h.ui, r0_id);
                    r0_body = cui_get_rect(h.ui, r0_id ^ 0xF01Du);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(r0_head.w > 40.0f && r0_body.h > 30.0f);

                    /* Add tools + newer thinking (leave r0->thinking true to verify UI guard collapses old thinking too) */
                    mcode_block *t1 = mcode_turn_add_block(tr, MCODE_BLOCK_TOOL);
                    if (t1) {
                        snprintf(t1->tool_name, sizeof t1->tool_name, "Read");
                        snprintf(t1->tool_detail, sizeof t1->tool_detail, "src/mcode/mcode_store.c");
                        t1->status = CUI_TASK_DONE;
                        t1->duration_sec = 1.0f;
                    }
                    mcode_block *t2 = mcode_turn_add_block(tr, MCODE_BLOCK_TOOL);
                    if (t2) {
                        snprintf(t2->tool_name, sizeof t2->tool_name, "Bash");
                        snprintf(t2->tool_detail, sizeof t2->tool_detail, "git log -n 5");
                        t2->status = CUI_TASK_DONE;
                        t2->duration_sec = 1.0f;
                    }
                    mcode_block *r3 = mcode_turn_add_block(tr, MCODE_BLOCK_REASONING);
                    if (r3) {
                        r3->thinking = true;
                        r3->duration_sec = 21.0f;
                        mcode_str_set(&r3->text,
                            "Targeting the persistence layer for concurrent write conflicts reveals "
                            "potential race conditions. Evaluating single-instance locking or atomic writes.");
                    }
                    step_frames(&h, 30);

                    cui_rect r0_head2, tgrp_r, r3_head, r3_body;
                    cui_push_id(h.ui, "thread-transcript");
                    cui_push_id(h.ui, lt->id);
                    cui_push_id_int(h.ui, 0);
                    cui_id id0 = cui_make_id(h.ui, "blk-0-0");
                    cui_id id3 = cui_make_id(h.ui, "blk-0-3");
                    r0_head2 = cui_get_rect(h.ui, id0);
                    tgrp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tgrp-0-1"));
                    r3_head = cui_get_rect(h.ui, id3);
                    r3_body = cui_get_rect(h.ui, id3 ^ 0xF01Du);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(r0_head2.w > 40.0f && r0_head2.h > 14.0f);
                    CHECK(tgrp_r.y > r0_head2.y && tgrp_r.y < r0_head2.y + r0_head2.h + 20.0f);
                    CHECK(r3_head.w > 40.0f && r3_body.h > 25.0f);

                    cui_input_mouse_move(h.ui, 2.0f, 2.0f);
                    step_frames(&h, 4);
                    save_screenshot(&h, "108_latest_thinking_only_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 4);
                    save_screenshot(&h, "109_latest_thinking_only_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 4);

                    /* User can still click collapsed old thinking to expand it manually */
                    click_rect_center(&h, r0_head2);
                    step_frames(&h, 24);
                    cui_rect tgrp_r_manual, r3_head_manual;
                    cui_push_id(h.ui, "thread-transcript");
                    cui_push_id(h.ui, lt->id);
                    cui_push_id_int(h.ui, 0);
                    tgrp_r_manual = cui_get_rect(h.ui, cui_make_id(h.ui, "tgrp-0-1"));
                    r3_head_manual = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-3"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(tgrp_r_manual.y > tgrp_r.y + 30.0f);
                    CHECK(r3_head_manual.y > r3_head.y + 30.0f);

                    /* Clicking it again folds it back cleanly */
                    click_rect_center(&h, r0_head2);
                    step_frames(&h, 24);
                    cui_rect tgrp_r_recol;
                    cui_push_id(h.ui, "thread-transcript");
                    cui_push_id(h.ui, lt->id);
                    cui_push_id_int(h.ui, 0);
                    tgrp_r_recol = cui_get_rect(h.ui, cui_make_id(h.ui, "tgrp-0-1"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(tgrp_r_recol.y < r0_head2.y + r0_head2.h + 20.0f);
                }
            }
        }
    }

    /* Per-project / per-workdir terminal switching & command state preservation */
    {
        char proj_b_dir[MCODE_PATH_MAX], proj_c_dir[MCODE_PATH_MAX], proj_a_wt_dir[MCODE_PATH_MAX];
        snprintf(proj_b_dir, sizeof proj_b_dir, "%s/term_proj_b", tmp_base);
        snprintf(proj_c_dir, sizeof proj_c_dir, "%s/term_proj_c", tmp_base);
        snprintf(proj_a_wt_dir, sizeof proj_a_wt_dir, "%s/term_proj_a_wt", tmp_base);
        make_dir_p(proj_b_dir);
        make_dir_p(proj_c_dir);
        make_dir_p(proj_a_wt_dir);

        mcode_ui_destroy_all_terminals(&h.mcode);
        h.mcode.store.show_sidebar = true;
        h.mcode.store.show_terminal_panel = false;
        h.mcode.thread_search[0] = '\0';

        mcode_project *pa = mcode_store_find_project_by_path(&h.mcode.store, repo_dir);
        CHECK(pa != NULL);
        char pa_id[MCODE_ID_MAX] = "", pa_path[MCODE_PATH_MAX] = "";
        if (pa) {
            snprintf(pa_id, sizeof pa_id, "%s", pa->id);
            snprintf(pa_path, sizeof pa_path, "%s", pa->path);
            pa->collapsed = false;
        }
        mcode_project *pb = mcode_store_add_project(&h.mcode.store, proj_b_dir, "term-beta");
        CHECK(pb != NULL);
        char pb_id[MCODE_ID_MAX] = "", pb_path[MCODE_PATH_MAX] = "";
        if (pb) {
            snprintf(pb_id, sizeof pb_id, "%s", pb->id);
            snprintf(pb_path, sizeof pb_path, "%s", pb->path);
            pb->collapsed = false;
        }

        /* Re-resolve pointers after possible realloc */
        pa = mcode_store_find_project(&h.mcode.store, pa_id);
        pb = mcode_store_find_project(&h.mcode.store, pb_id);
        char tid_a1[MCODE_ID_MAX] = "", tid_a2[MCODE_ID_MAX] = "", tid_awt[MCODE_ID_MAX] = "", tid_b1[MCODE_ID_MAX] = "";
        if (pa && pb) {
            mcode_thread *ta1 = mcode_store_add_thread(&h.mcode.store, pa, "Alpha Thread 1",
                                                       APP_AGENT_CLAUDE, "", false, pa_path, "main");
            if (ta1) { ta1->is_draft = false; snprintf(tid_a1, sizeof tid_a1, "%s", ta1->id); }
            mcode_thread *ta2 = mcode_store_add_thread(&h.mcode.store, pa, "Alpha Thread 2",
                                                       APP_AGENT_CLAUDE, "", false, pa_path, "main");
            if (ta2) { ta2->is_draft = false; snprintf(tid_a2, sizeof tid_a2, "%s", ta2->id); }
            mcode_thread *tawt = mcode_store_add_thread(&h.mcode.store, pa, "Alpha Worktree",
                                                        APP_AGENT_CLAUDE, "", false, proj_a_wt_dir, "feat/wt");
            if (tawt) { tawt->is_draft = false; tawt->is_worktree = true; snprintf(tid_awt, sizeof tid_awt, "%s", tawt->id); }
            mcode_thread *tb1 = mcode_store_add_thread(&h.mcode.store, pb, "Beta Thread 1",
                                                       APP_AGENT_CLAUDE, "", false, pb_path, "main");
            if (tb1) { tb1->is_draft = false; snprintf(tid_b1, sizeof tid_b1, "%s", tb1->id); }
        }

        /* Promote Project A then Project B so B (1 thread) + A's header both sit at the top of the sidebar */
        mcode_ui_promote_project(&h.mcode, pa_id);
        mcode_ui_promote_project(&h.mcode, pb_id);
        mcode_ui_select_thread(&h.mcode, tid_a1);
        h.mcode.store.show_terminal_panel = true;
        step_frames(&h, 4);

        /* 1. Project A gets its own terminal tab; write command output state into it */
        CHECK(h.mcode.term_count == 1 && h.mcode.active_term == 0);
        CHECK_STR(h.mcode.terms[0].project_id, pa_id);
        CHECK_STR(h.mcode.terms[0].cwd, pa_path);
        int tab_a1_id = h.mcode.terms[0].id;
        CHECK(mcode_ui_active_terminal(&h.mcode) != NULL);
        cui_vterm_session *sess_a1 = replace_active_term_headless(&h);
        CHECK(sess_a1 != NULL);
        if (sess_a1) {
            const char *msg_a = "\r\n$ echo PROJ_A_STATE\r\nPROJ_A_STATE_OK\r\n";
            cui_vterm_feed(sess_a1, msg_a, strlen(msg_a));
        }
        step_frames(&h, 2);
        cui_push_id_int(h.ui, tab_a1_id);
        cui_rect tab_a1_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ttab"));
        cui_pop_id(h.ui);
        CHECK(tab_a1_r.w > 30.0f && tab_a1_r.h >= 14.0f);

        /* 2. Click Project B's thread row in sidebar -> terminal switches to Project B automatically */
        cui_push_id(h.ui, pb_id);
        cui_push_id(h.ui, tid_b1);
        cui_rect tb1_r = cui_get_rect(h.ui, cui_make_id(h.ui, "trow"));
        cui_pop_id(h.ui);
        cui_pop_id(h.ui);
        CHECK(tb1_r.w > 60.0f && tb1_r.h >= 20.0f);
        if (tb1_r.w > 60.0f && tb1_r.h >= 20.0f) {
            click_rect_center(&h, tb1_r);
            step_frames(&h, 4);
        }
        CHECK_STR(h.mcode.store.selected_thread_id, tid_b1);
        CHECK(h.mcode.term_count == 2);
        CHECK(h.mcode.active_term >= 0 && h.mcode.active_term < h.mcode.term_count);
        CHECK_STR(h.mcode.terms[h.mcode.active_term].project_id, pb_id);
        CHECK_STR(h.mcode.terms[h.mcode.active_term].cwd, pb_path);
        CHECK(h.mcode.terms[h.mcode.active_term].id != tab_a1_id);
        /* Passive switch via sidebar click should keep focus on composer, not steal it to terminal */
        CHECK(!mcode_ui_terminal_is_focused(&h.mcode, h.ui));

        /* Only Project B's tab is shown in the toolbar (starts at the same left slot as A's tab did) */
        int tab_b1_id = h.mcode.terms[h.mcode.active_term].id;
        cui_push_id_int(h.ui, tab_b1_id);
        cui_rect visible_b_tab = cui_get_rect(h.ui, cui_make_id(h.ui, "ttab"));
        cui_pop_id(h.ui);
        CHECK(visible_b_tab.w > 30.0f && fabsf(visible_b_tab.x - tab_a1_r.x) < 1.0f);

        CHECK(mcode_ui_active_terminal(&h.mcode) != NULL &&
              mcode_ui_active_terminal(&h.mcode) != sess_a1);
        cui_vterm_session *sess_b1 = replace_active_term_headless(&h);
        CHECK(sess_b1 != NULL && sess_b1 != sess_a1);
        if (sess_b1) {
            const char *msg_b = "\r\n$ npm test\r\nPROJ_B_STATE_OK\r\n";
            cui_vterm_feed(sess_b1, msg_b, strlen(msg_b));
        }
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 3);
        save_screenshot(&h, "80_terminal_project_b_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "81_terminal_project_b_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* 3. Click Project A header in sidebar -> restores Project A's existing terminal & command state */
        cui_push_id(h.ui, pa_id);
        cui_rect pa_hdr = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
        cui_pop_id(h.ui);
        CHECK(pa_hdr.w > 80.0f && pa_hdr.h >= 20.0f);
        if (pa_hdr.w > 80.0f && pa_hdr.h >= 20.0f) {
            click_rect_center(&h, pa_hdr);
            step_frames(&h, 4);
        }
        CHECK(h.mcode.term_count == 2);
        CHECK(mcode_ui_active_terminal(&h.mcode) == sess_a1);
        CHECK(h.mcode.terms[h.mcode.active_term].id == tab_a1_id);
        {
            bool found_a_state = false;
            int rows = sess_a1 ? cui_vterm_rows(sess_a1) : 0;
            for (int r = 0; r < rows; ++r) {
                char *line = cui_vterm_get_line_text(sess_a1, r);
                if (line && strstr(line, "PROJ_A_STATE_OK")) found_a_state = true;
                free(line);
            }
            CHECK(found_a_state);
        }

        /* 4. Switching to another normal thread in Project A keeps the same terminal tab */
        mcode_ui_select_thread(&h.mcode, tid_a2);
        step_frames(&h, 3);
        CHECK(h.mcode.term_count == 2 && mcode_ui_active_terminal(&h.mcode) == sess_a1);

        /* 5. Multi-tab memory within Project A + switching to Project B & back remembers last-active tab */
        CHECK(mcode_ui_add_terminal_tab(&h.mcode, pa_path, pa_id));
        step_frames(&h, 2);
        CHECK(h.mcode.term_count == 3);
        int tab_a2_id = h.mcode.terms[h.mcode.active_term].id;
        cui_vterm_session *sess_a2 = mcode_ui_active_terminal(&h.mcode);
        CHECK(tab_a2_id != tab_a1_id && sess_a2 != sess_a1);

        mcode_ui_select_thread(&h.mcode, tid_b1);
        step_frames(&h, 3);
        CHECK(mcode_ui_active_terminal(&h.mcode) == sess_b1);
        {
            bool found_b_state = false;
            int rows = sess_b1 ? cui_vterm_rows(sess_b1) : 0;
            for (int r = 0; r < rows; ++r) {
                char *line = cui_vterm_get_line_text(sess_b1, r);
                if (line && strstr(line, "PROJ_B_STATE_OK")) found_b_state = true;
                free(line);
            }
            CHECK(found_b_state);
        }

        mcode_ui_select_thread(&h.mcode, tid_a1);
        step_frames(&h, 3);
        CHECK(mcode_ui_active_terminal(&h.mcode) == sess_a2 &&
              h.mcode.terms[h.mcode.active_term].id == tab_a2_id);

        /* Closing active tab in Project A stays inside Project A (does not jump to Project B) */
        mcode_ui_close_terminal_tab(&h.mcode, h.mcode.active_term);
        step_frames(&h, 2);
        CHECK(h.mcode.term_count == 2 && mcode_ui_active_terminal(&h.mcode) == sess_a1);

        /* 6. Worktree thread in Project A gets its own terminal tab and preserves main repo tab */
        mcode_ui_select_thread(&h.mcode, tid_awt);
        step_frames(&h, 3);
        CHECK(h.mcode.term_count == 3);
        CHECK_STR(h.mcode.terms[h.mcode.active_term].cwd, proj_a_wt_dir);
        CHECK(mcode_ui_active_terminal(&h.mcode) != sess_a1);
        mcode_ui_select_thread(&h.mcode, tid_a1);
        step_frames(&h, 3);
        CHECK(mcode_ui_active_terminal(&h.mcode) == sess_a1);

        /* 7. When terminal is hidden, switching projects does NOT eagerly spawn a PTY */
        h.mcode.store.show_terminal_panel = false;
        step_frames(&h, 2);
        mcode_project *pc = mcode_store_add_project(&h.mcode.store, proj_c_dir, "term-gamma");
        CHECK(pc != NULL);
        char pc_id[MCODE_ID_MAX] = "";
        if (pc) {
            snprintf(pc_id, sizeof pc_id, "%s", pc->id);
            mcode_ui_quick_new_thread(&h.mcode, h.ui, pc);
        }
        step_frames(&h, 3);
        CHECK(h.mcode.term_count == 3); /* still only A, B, and A-wt */

        /* Opening terminal via Cmd+J while on Project C creates Project C's tab AND focuses it */
        press_key(&h, CUI_KEY_J, CUI_MOD_PRIMARY);
        step_frames(&h, 3);
        CHECK(h.mcode.store.show_terminal_panel && h.mcode.term_count == 4);
        CHECK_STR(h.mcode.terms[h.mcode.active_term].project_id, pc_id);
        CHECK(mcode_ui_terminal_is_focused(&h.mcode, h.ui));

        /* 8. Removing Project B and Project C cleans up their terminal tabs while keeping Project A's */
        mcode_ui_remove_project(&h.mcode, h.ui, pb_id);
        mcode_ui_remove_project(&h.mcode, h.ui, pc_id);
        mcode_ui_select_thread(&h.mcode, tid_a1);
        step_frames(&h, 3);
        CHECK(h.mcode.term_count == 2); /* Project A main + Project A worktree */
        CHECK(mcode_ui_active_terminal(&h.mcode) == sess_a1);

        h.mcode.store.show_terminal_panel = false;
        mcode_ui_destroy_all_terminals(&h.mcode);
        step_frames(&h, 2);
    }

    /* TEST 35: Right File Tree multi-select (Cmd+Click, Shift+Click) and instant no-confirm Delete */
    {
        char ferr[256] = "";
        CHECK(mcode_file_create(repo_dir, "aa_ms1.txt", ferr, sizeof ferr));
        CHECK(mcode_file_create(repo_dir, "aa_ms2.txt", ferr, sizeof ferr));
        CHECK(mcode_file_create(repo_dir, "aa_ms3.txt", ferr, sizeof ferr));
        CHECK(mcode_file_create(repo_dir, "aa_ms4.txt", ferr, sizeof ferr));
        CHECK(mcode_file_create(repo_dir, "aa_single.txt", ferr, sizeof ferr));

        /* Select a thread rooted at repo_dir and show the right sidebar with Files expanded */
        mcode_thread *rt = NULL;
        for (int i = 0; i < h.mcode.store.thread_count; ++i) {
            if (strcmp(h.mcode.store.threads[i].workdir, repo_dir) == 0) {
                rt = &h.mcode.store.threads[i];
                break;
            }
        }
        CHECK(rt != NULL);
        if (rt) {
            mcode_ui_select_thread(&h.mcode, rt->id);
        }
        mcode_ui_close_inspector(&h.mcode);
        h.mcode.store.show_diff_panel = true;
        h.mcode.store.files_expanded = true;
        h.mcode.store.changes_expanded = false;
        h.mcode.staged_expanded = false;
        mcode_ui_refresh_workspace_git(&h.mcode);
        mcode_file_tree_collapse_all(&h.mcode.file_tree);
        mcode_file_tree_clear_selection(&h.mcode.file_tree);
        step_frames(&h, 4);

        cui_rect r1 = file_tree_row_rect(&h, "aa_ms1.txt");
        cui_rect r2 = file_tree_row_rect(&h, "aa_ms2.txt");
        cui_rect r3 = file_tree_row_rect(&h, "aa_ms3.txt");
        cui_rect r4 = file_tree_row_rect(&h, "aa_ms4.txt");
        cui_rect rs = file_tree_row_rect(&h, "aa_single.txt");
        CHECK(r1.w > 40.0f && r2.w > 40.0f && r3.w > 40.0f && r4.w > 40.0f && rs.w > 40.0f);

        if (r1.w > 40.0f && r2.w > 40.0f && r3.w > 40.0f && r4.w > 40.0f && rs.w > 40.0f) {
            /* 1. Plain click selects only aa_ms1.txt and previews it */
            click_rect_center(&h, r1);
            step_frames(&h, 2);
            CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 1);
            CHECK(h.mcode.active_tab >= 0 &&
                  strcmp(h.mcode.tabs[h.mcode.active_tab].rel_path, "aa_ms1.txt") == 0);

            /* 2. Cmd+Click (Primary+Click) toggles aa_ms3.txt into selection without opening it */
            click_rect_center_mods(&h, r3, CUI_MOD_PRIMARY);
            step_frames(&h, 2);
            CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 2);
            CHECK(h.mcode.active_tab >= 0 &&
                  strcmp(h.mcode.tabs[h.mcode.active_tab].rel_path, "aa_ms1.txt") == 0);

            /* Cmd+Click aa_ms1.txt removes it from selection */
            click_rect_center_mods(&h, r1, CUI_MOD_PRIMARY);
            step_frames(&h, 2);
            CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 1);

            /* 3. Plain click aa_ms1.txt, then Shift+Click aa_ms3.txt selects contiguous 3 items */
            click_rect_center(&h, r1);
            step_frames(&h, 2);
            click_rect_center_mods(&h, r3, CUI_MOD_SHIFT);
            step_frames(&h, 2);
            CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 3);

            /* Shift+Click aa_ms4.txt extends from anchor aa_ms1.txt to 4 items */
            click_rect_center_mods(&h, r4, CUI_MOD_SHIFT);
            step_frames(&h, 2);
            CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 4);

            /* Clicking empty area inside file tree while holding Cmd keeps selection;
             * plain left-click on empty area deselects all items (including active tab file). */
            {
                cui_rect empty_r = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-files-empty"));
                cui_rect last_r = file_tree_row_rect(&h, "main.c");
                CHECK(empty_r.w > 60.0f && empty_r.h > 80.0f);
                if (empty_r.w > 60.0f && empty_r.h > 80.0f) {
                    float ey = (last_r.h > 0.0f ? last_r.y + last_r.h : empty_r.y + 180.0f) + 28.0f;
                    if (ey > empty_r.y + empty_r.h - 24.0f) ey = empty_r.y + empty_r.h - 24.0f;
                    cui_rect empty_pt = { empty_r.x + empty_r.w * 0.4f - 2.0f, ey - 2.0f, 4.0f, 4.0f };
                    click_rect_center_mods(&h, empty_pt, CUI_MOD_PRIMARY);
                    step_frames(&h, 2);
                    CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 4);

                    click_rect_center(&h, empty_pt);
                    step_frames(&h, 2);
                    CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 0);
                    CHECK(h.mcode.file_tree.anchor_path[0] == '\0');
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);
                    save_screenshot(&h, "35_file_tree_deselected_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 2);
                    save_screenshot(&h, "35_file_tree_deselected_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);

                    /* Re-select aa_ms1..aa_ms4 for context-menu multi-delete checks */
                    r1 = file_tree_row_rect(&h, "aa_ms1.txt");
                    r4 = file_tree_row_rect(&h, "aa_ms4.txt");
                    click_rect_center(&h, r1);
                    step_frames(&h, 2);
                    click_rect_center_mods(&h, r4, CUI_MOD_SHIFT);
                    step_frames(&h, 2);
                    CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 4);
                }
            }

            /* Capture dark + light screenshots of multi-selected right file tree */
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            save_screenshot(&h, "35_file_tree_multiselect_dark.png");

            /* Right-click an already-selected row preserves all 4 items in context menu */
            r2 = file_tree_row_rect(&h, "aa_ms2.txt");
            right_click_point(&h, r2.x + r2.w * 0.4f, r2.y + r2.h * 0.5f);
            cui_rect ms_menu_f1 = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
            step_frames(&h, 2);
            cui_rect ms_menu_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
            CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TREE);
            CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 4);
            CHECK(ms_menu_f1.h > 0.0f && fabsf(ms_menu_f1.h - ms_menu_r.h) < 0.5f &&
                  fabsf(ms_menu_f1.y - ms_menu_r.y) < 0.5f);
            CHECK(rect_has_red_pixels(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "fs-delete"))));
            CHECK(!rect_has_red_pixels(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "fs-copy-path"))));
            save_screenshot(&h, "35_file_tree_multiselect_ctx_dark.png");

            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            CHECK(rect_has_red_pixels(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "fs-delete"))));
            CHECK(!rect_has_red_pixels(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "fs-copy-path"))));
            save_screenshot(&h, "35_file_tree_multiselect_ctx_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* 3b. Multi-select Copy Paths & Copy Relative Paths copy all 4 in visible order */
            {
                char exp_full[MCODE_PATH_MAX * 4 + 128];
                snprintf(exp_full, sizeof exp_full, "%s/aa_ms1.txt\n%s/aa_ms2.txt\n%s/aa_ms3.txt\n%s/aa_ms4.txt",
                         repo_dir, repo_dir, repo_dir, repo_dir);
                cui_rect cp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-copy-path"));
                CHECK(cp_r.w > 80.0f && cp_r.h >= 18.0f);
                s_fake_clip_set_buf[0] = '\0';
                click_rect_center(&h, cp_r);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                CHECK_STR(s_fake_clip_set_buf, exp_full);

                r2 = file_tree_row_rect(&h, "aa_ms2.txt");
                right_click_point(&h, r2.x + r2.w * 0.4f, r2.y + r2.h * 0.5f);
                step_frames(&h, 2);
                CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TREE);
                cui_rect cpr_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-copy-rel"));
                CHECK(cpr_r.w > 80.0f && cpr_r.h >= 18.0f);
                s_fake_clip_set_buf[0] = '\0';
                click_rect_center(&h, cpr_r);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                CHECK_STR(s_fake_clip_set_buf, "aa_ms1.txt\naa_ms2.txt\naa_ms3.txt\naa_ms4.txt");

                /* Re-open multi-select context menu for the Delete 4 Items check below */
                r2 = file_tree_row_rect(&h, "aa_ms2.txt");
                right_click_point(&h, r2.x + r2.w * 0.4f, r2.y + r2.h * 0.5f);
                step_frames(&h, 2);
                CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TREE);
            }

            /* 4. Click "Delete 4 Items" -> deletes all 4 immediately with NO confirmation modal */
            cui_rect del_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-delete"));
            CHECK(del_r.w > 60.0f && del_r.h >= 18.0f);
            click_rect_center(&h, del_r);
            step_frames(&h, 3);
            CHECK(!h.mcode.file_ctx_open);
            CHECK(!h.mcode.fs_modal_open);
            CHECK(!file_exists_in(repo_dir, "aa_ms1.txt"));
            CHECK(!file_exists_in(repo_dir, "aa_ms2.txt"));
            CHECK(!file_exists_in(repo_dir, "aa_ms3.txt"));
            CHECK(!file_exists_in(repo_dir, "aa_ms4.txt"));
            CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 0);
            /* Open tab for deleted aa_ms1.txt was closed automatically */
            CHECK(h.mcode.active_tab < 0 ||
                  strcmp(h.mcode.tabs[h.mcode.active_tab].rel_path, "aa_ms1.txt") != 0);

            /* 5. Single-file right-click -> Delete deletes immediately with NO confirmation modal */
            rs = file_tree_row_rect(&h, "aa_single.txt");
            CHECK(rs.w > 40.0f);
            right_click_point(&h, rs.x + rs.w * 0.4f, rs.y + rs.h * 0.5f);
            step_frames(&h, 2);
            CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TREE);
            del_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-delete"));
            CHECK(del_r.w > 60.0f && del_r.h >= 18.0f);
            click_rect_center(&h, del_r);
            step_frames(&h, 3);
            CHECK(!h.mcode.file_ctx_open && !h.mcode.fs_modal_open);
            CHECK(!file_exists_in(repo_dir, "aa_single.txt"));

            /* 6. Keyboard Cmd+Backspace deletes selected items when tree is focused, not when composer is focused */
            CHECK(mcode_file_create(repo_dir, "aa_kb1.txt", ferr, sizeof ferr));
            CHECK(mcode_file_create(repo_dir, "aa_kb2.txt", ferr, sizeof ferr));
            mcode_ui_refresh_workspace_git(&h.mcode);
            step_frames(&h, 3);
            cui_rect rk1 = file_tree_row_rect(&h, "aa_kb1.txt");
            cui_rect rk2 = file_tree_row_rect(&h, "aa_kb2.txt");
            CHECK(rk1.w > 40.0f && rk2.w > 40.0f);
            click_rect_center(&h, rk1);
            step_frames(&h, 2);
            click_rect_center_mods(&h, rk2, CUI_MOD_SHIFT);
            step_frames(&h, 2);
            CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 2);

            /* Focus composer first -> Cmd+Backspace must NOT delete tree files */
            mcode_ui_close_inspector(&h.mcode);
            mcode_ui_focus_composer(&h.mcode, h.ui);
            step_frames(&h, 2);
            press_key(&h, CUI_KEY_BACKSPACE, CUI_MOD_PRIMARY);
            step_frames(&h, 2);
            CHECK(file_exists_in(repo_dir, "aa_kb1.txt") && file_exists_in(repo_dir, "aa_kb2.txt"));

            /* Re-focus tree via Shift+Click and press Cmd+Backspace -> deletes both without confirm */
            rk2 = file_tree_row_rect(&h, "aa_kb2.txt");
            click_rect_center_mods(&h, rk2, CUI_MOD_SHIFT);
            step_frames(&h, 2);
            press_key(&h, CUI_KEY_BACKSPACE, CUI_MOD_PRIMARY);
            step_frames(&h, 3);
            CHECK(!h.mcode.fs_modal_open);
            CHECK(!file_exists_in(repo_dir, "aa_kb1.txt") && !file_exists_in(repo_dir, "aa_kb2.txt"));
        }

        /* Drag a selection into a collapsed folder, including a selected descendant. */
        mcode_ui_close_inspector(&h.mcode);
        CHECK(mcode_dir_create(repo_dir, "aa_box", ferr, sizeof ferr));
        CHECK(mcode_dir_create(repo_dir, "aa_folder/sub", ferr, sizeof ferr));
        CHECK(mcode_file_create(repo_dir, "aa_folder/edit.txt", ferr, sizeof ferr));
        CHECK(mcode_file_create(repo_dir, "aa_move.txt", ferr, sizeof ferr));
        mcode_ui_refresh_workspace_git(&h.mcode);
        step_frames(&h, 3);
        click_rect_center(&h, file_tree_row_rect(&h, "aa_folder"));
        step_frames(&h, 2);
        cui_rect folder = file_tree_row_rect(&h, "aa_folder");
        cui_rect box = file_tree_row_rect(&h, "aa_box");
        drag_tree_row(&h, "aa_folder", file_tree_row_rect(&h, "aa_folder/sub"));
        CHECK(h.mcode.file_drag.target < -1);
        release_tree_drag(&h);
        CHECK(file_exists_in(repo_dir, "aa_folder/edit.txt"));

        drag_tree_row(&h, "aa_move.txt", box);
        press_key(&h, CUI_KEY_ESCAPE, 0);
        release_tree_drag(&h);
        CHECK(file_exists_in(repo_dir, "aa_move.txt") && !file_exists_in(repo_dir, "aa_box/aa_move.txt"));
        drag_tree_row(&h, "aa_move.txt", box);
        press_key(&h, CUI_KEY_TAB, 0);
        release_tree_drag(&h);
        CHECK(file_exists_in(repo_dir, "aa_move.txt"));
        drag_tree_row(&h, "aa_move.txt", box);
        cui_input_focus(h.ui, false);
        step_frame(&h);
        cui_input_focus(h.ui, true);
        step_frames(&h, 2);
        CHECK(file_exists_in(repo_dir, "aa_move.txt") && !h.mcode.file_drag.row);
        drag_tree_row(&h, "aa_move.txt", file_tree_row_rect(&h, "aa_folder/edit.txt"));
        release_tree_drag(&h);
        CHECK(file_exists_in(repo_dir, "aa_move.txt") && h.mcode.active_tab < 0);

        mcode_ui_open_file_at_line(&h.mcode, h.ui, repo_dir, "aa_folder/edit.txt", 1);
        step_frames(&h, 3);
        type_text(&h, "unsaved");
        CHECK(h.mcode.active_tab >= 0 && h.mcode.tabs[h.mcode.active_tab].dirty);
        mcode_file_tree_clear_selection(&h.mcode.file_tree);
        click_rect_center_mods(&h, folder, CUI_MOD_PRIMARY);
        click_rect_center_mods(&h, file_tree_row_rect(&h, "aa_folder/edit.txt"), CUI_MOD_PRIMARY);
        click_rect_center_mods(&h, file_tree_row_rect(&h, "aa_move.txt"), CUI_MOD_PRIMARY);
        CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 3);
        drag_tree_row(&h, "aa_move.txt", box);
        mcode_ui_refresh_workspace_git(&h.mcode);
        step_frames(&h, 2);
        CHECK(h.mcode.file_drag.target >= 0);
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        save_screenshot(&h, "35_file_tree_move_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        save_screenshot(&h, "35_file_tree_move_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        release_tree_drag(&h);
        CHECK(!file_exists_in(repo_dir, "aa_move.txt") && file_exists_in(repo_dir, "aa_box/aa_move.txt"));
        CHECK(!file_exists_in(repo_dir, "aa_folder/edit.txt") && file_exists_in(repo_dir, "aa_box/aa_folder/edit.txt"));
        CHECK(!file_exists_in(repo_dir, "aa_box/edit.txt"));
        CHECK(file_tree_row_rect(&h, "aa_box/aa_move.txt").w > 40);
        CHECK(h.mcode.active_tab >= 0);
        if (h.mcode.active_tab >= 0) {
            CHECK_STR(h.mcode.tabs[h.mcode.active_tab].rel_path, "aa_box/aa_folder/edit.txt");
            CHECK(h.mcode.tabs[h.mcode.active_tab].dirty);
            CHECK(mcode_ui_save_inspector_tab(&h.mcode, h.ui, h.mcode.active_tab));
            check_file_contains(repo_dir, "aa_box/aa_folder/edit.txt", "unsaved");
        }

        /* Both the header and empty space below the rows return items to the root. */
        press_key(&h, CUI_KEY_ESCAPE, 0);
        CHECK(mcode_file_tree_selected_count(&h.mcode.file_tree) == 0);
        drag_tree_row(&h, "aa_box/aa_folder", cui_get_rect(h.ui, cui_make_id(h.ui, "exp-proj-hdr")));
        CHECK(h.mcode.file_drag.target == -1);
        save_screenshot(&h, "35_file_tree_root_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        save_screenshot(&h, "35_file_tree_root_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        release_tree_drag(&h);
        check_file_contains(repo_dir, "aa_folder/edit.txt", "unsaved");
        cui_rect empty = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-files-empty"));
        cui_rect last = file_tree_row_rect(&h, "main.c");
        drag_tree_row(&h, "aa_box/aa_move.txt", (cui_rect){empty.x + 30, last.y + last.h + 22, 2, 2});
        CHECK(h.mcode.file_drag.target == -1);
        release_tree_drag(&h);
        CHECK(file_exists_in(repo_dir, "aa_move.txt"));

        /* A name collision leaves both files intact. */
        char collision[MCODE_PATH_MAX];
        snprintf(collision, sizeof collision, "%s/aa_box/aa_move.txt", repo_dir);
        write_text_file(collision, "existing");
        drag_tree_row(&h, "aa_move.txt", file_tree_row_rect(&h, "aa_box"));
        release_tree_drag(&h);
        CHECK(h.chrome.last_notify_tone == CUI_TONE_DANGER);
        CHECK(file_exists_in(repo_dir, "aa_move.txt"));
        check_file_contains(repo_dir, "aa_box/aa_move.txt", "existing");
        /* Drag near the edge of a long tree, then release outside the explorer. */
        mcode_ui_close_inspector(&h.mcode);
        click_rect_center(&h, file_tree_row_rect(&h, "src"));
        step_frames(&h, 3);
        float top = file_tree_row_rect(&h, "aa_box").y;
        drag_tree_row(&h, "aa_folder", (cui_rect){empty.x + 30, empty.y + empty.h - 10, 2, 2});
        step_frames(&h, 10);
        CHECK(file_tree_row_rect(&h, "aa_box").y < top - 10);
        cui_input_mouse_move(h.ui, empty.x - 40, empty.y + 30);
        release_tree_drag(&h);
        check_file_contains(repo_dir, "aa_folder/edit.txt", "unsaved");
        mcode_file_tree_collapse_all(&h.mcode.file_tree);
        {
            char exp_sc_id[48];
            mcode_ui_ws_scroll_id(&h.mcode, "exp-files-scroll", exp_sc_id, sizeof exp_sc_id);
            cui_scroll_to(h.ui, exp_sc_id, 0);
        }
        CHECK(mcode_file_delete(repo_dir, "aa_box", ferr, sizeof ferr));
        CHECK(mcode_file_delete(repo_dir, "aa_folder", ferr, sizeof ferr));
        CHECK(mcode_file_delete(repo_dir, "aa_move.txt", ferr, sizeof ferr));
        mcode_ui_refresh_workspace_git(&h.mcode);
        step_frames(&h, 20);
        h.mcode.store.changes_expanded = true;
        step_frames(&h, 2);
    }

    /* TEST 36: Copy Path options in Files tree, Files header, Changes, Editor, and Project context menus */
    {
        uint64_t copy_notify_seq = h.chrome.last_notify_seq;
        h.mcode.store.show_sidebar = true;
        h.mcode.store.show_diff_panel = true;
        h.mcode.store.changes_expanded = true;
        h.mcode.store.files_expanded = true;
        mcode_ui_close_inspector(&h.mcode);
        mcode_ui_refresh_workspace_git(&h.mcode);
        step_frames(&h, 3);

        /* 36a. Single folder in Files tree: Copy Path & Copy Relative Path + frame-1 height stability */
        cui_rect src_r = file_tree_row_rect(&h, "src");
        CHECK(src_r.w > 40.0f && src_r.h >= 16.0f);
        if (src_r.w > 40.0f) {
            right_click_point(&h, src_r.x + src_r.w * 0.4f, src_r.y + src_r.h * 0.5f);
            cui_rect mf1 = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
            step_frames(&h, 2);
            cui_rect mr = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
            CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TREE &&
                  h.mcode.file_ctx_is_dir);
            CHECK(mf1.h > 0.0f && fabsf(mf1.h - mr.h) < 0.5f && fabsf(mf1.y - mr.y) < 0.5f);

            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            CHECK(rect_has_red_pixels(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "fs-delete"))));
            CHECK(!rect_has_red_pixels(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "fs-copy-path"))));
            save_screenshot(&h, "36_file_tree_ctx_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            CHECK(rect_has_red_pixels(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "fs-delete"))));
            CHECK(!rect_has_red_pixels(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "fs-copy-path"))));
            save_screenshot(&h, "36_file_tree_ctx_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            char exp_src[MCODE_PATH_MAX + 32];
            snprintf(exp_src, sizeof exp_src, "%s/src", repo_dir);
            cui_rect cp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-copy-path"));
            CHECK(cp_r.w > 80.0f && cp_r.h >= 18.0f);
            s_fake_clip_set_buf[0] = '\0';
            click_rect_center(&h, cp_r);
            step_frames(&h, 2);
            CHECK(!h.mcode.file_ctx_open);
            CHECK_STR(s_fake_clip_set_buf, exp_src);

            src_r = file_tree_row_rect(&h, "src");
            right_click_point(&h, src_r.x + src_r.w * 0.4f, src_r.y + src_r.h * 0.5f);
            step_frames(&h, 2);
            cui_rect cpr_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-copy-rel"));
            CHECK(cpr_r.w > 80.0f && cpr_r.h >= 18.0f);
            s_fake_clip_set_buf[0] = '\0';
            click_rect_center(&h, cpr_r);
            step_frames(&h, 2);
            CHECK(!h.mcode.file_ctx_open);
            CHECK_STR(s_fake_clip_set_buf, "src");
        }

        /* 36b. Single file in Files tree: Copy Path & Copy Relative Path + frame-1 height stability */
        cui_rect main_r = file_tree_row_rect(&h, "main.c");
        CHECK(main_r.w > 40.0f && main_r.h >= 16.0f);
        if (main_r.w > 40.0f) {
            right_click_point(&h, main_r.x + main_r.w * 0.4f, main_r.y + main_r.h * 0.5f);
            cui_rect mf1 = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
            step_frames(&h, 2);
            cui_rect mr = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
            CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TREE &&
                  !h.mcode.file_ctx_is_dir);
            CHECK(mf1.h > 0.0f && fabsf(mf1.h - mr.h) < 0.5f && fabsf(mf1.y - mr.y) < 0.5f);

            char exp_main[MCODE_PATH_MAX + 32];
            snprintf(exp_main, sizeof exp_main, "%s/main.c", repo_dir);
            cui_rect cp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-copy-path"));
            s_fake_clip_set_buf[0] = '\0';
            click_rect_center(&h, cp_r);
            step_frames(&h, 2);
            CHECK(!h.mcode.file_ctx_open);
            CHECK_STR(s_fake_clip_set_buf, exp_main);

            main_r = file_tree_row_rect(&h, "main.c");
            right_click_point(&h, main_r.x + main_r.w * 0.4f, main_r.y + main_r.h * 0.5f);
            step_frames(&h, 2);
            cui_rect cpr_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-copy-rel"));
            s_fake_clip_set_buf[0] = '\0';
            click_rect_center(&h, cpr_r);
            step_frames(&h, 2);
            CHECK(!h.mcode.file_ctx_open);
            CHECK_STR(s_fake_clip_set_buf, "main.c");
        }

        /* 36c. Files panel project header: Copy Path + frame-1 height stability */
        cui_rect hdr_r = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-proj-hdr"));
        CHECK(hdr_r.w > 40.0f && hdr_r.h >= 16.0f);
        if (hdr_r.w > 40.0f) {
            right_click_point(&h, hdr_r.x + hdr_r.w * 0.4f, hdr_r.y + hdr_r.h * 0.5f);
            cui_rect mf1 = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
            step_frames(&h, 2);
            cui_rect mr = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
            CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_FILES_HDR);
            CHECK(mf1.h > 0.0f && fabsf(mf1.h - mr.h) < 0.5f && fabsf(mf1.y - mr.y) < 0.5f);

            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            save_screenshot(&h, "36_files_hdr_ctx_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            save_screenshot(&h, "36_files_hdr_ctx_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            cui_rect cp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-hdr-copy-path"));
            CHECK(cp_r.w > 80.0f && cp_r.h >= 18.0f);
            s_fake_clip_set_buf[0] = '\0';
            click_rect_center(&h, cp_r);
            step_frames(&h, 2);
            CHECK(!h.mcode.file_ctx_open);
            CHECK_STR(s_fake_clip_set_buf, repo_dir);
        }

        /* 36d. Source Control Changes file: Copy Path & Copy Relative Path */
        if (h.mcode.git_file_count > 0) {
            char chg_rel[512];
            snprintf(chg_rel, sizeof chg_rel, "%s", h.mcode.git_files[0].path);
            cui_push_id(h.ui, "chg");
            cui_push_id_int(h.ui, 0);
            cui_rect chg_r = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(chg_r.w > 40.0f && chg_r.h >= 16.0f);
            if (chg_r.w > 40.0f) {
                right_click_point(&h, chg_r.x + chg_r.w * 0.4f, chg_r.y + chg_r.h * 0.5f);
                cui_rect mf1 = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
                step_frames(&h, 2);
                cui_rect mr = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
                CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_CHANGE);
                CHECK(mf1.h > 0.0f && fabsf(mf1.h - mr.h) < 0.5f && fabsf(mf1.y - mr.y) < 0.5f);

                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);
                save_screenshot(&h, "36_change_ctx_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 2);
                save_screenshot(&h, "36_change_ctx_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                char exp_chg[MCODE_PATH_MAX + 512];
                snprintf(exp_chg, sizeof exp_chg, "%s/%s", repo_dir, chg_rel);
                cui_rect cp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chg-copy-path"));
                CHECK(cp_r.w > 80.0f && cp_r.h >= 18.0f);
                s_fake_clip_set_buf[0] = '\0';
                click_rect_center(&h, cp_r);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                CHECK_STR(s_fake_clip_set_buf, exp_chg);

                right_click_point(&h, chg_r.x + chg_r.w * 0.4f, chg_r.y + chg_r.h * 0.5f);
                step_frames(&h, 2);
                cui_rect cpr_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chg-copy-rel"));
                CHECK(cpr_r.w > 80.0f && cpr_r.h >= 18.0f);
                s_fake_clip_set_buf[0] = '\0';
                click_rect_center(&h, cpr_r);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                CHECK_STR(s_fake_clip_set_buf, chg_rel);
            }
        }

        /* 36e. File Editor context menu: Copy Path & Copy Relative Path */
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "main.c");
        step_frames(&h, 2);
        if (h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count) {
            mcode_inspector_tab *ftab = &h.mcode.tabs[h.mcode.active_tab];
            cui_push_id_int(h.ui, ftab->id ? ftab->id : 1);
            cui_push_id_int(h.ui, ftab->reload_gen);
            cui_rect ed_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-editor"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(ed_r.w > 120.0f && ed_r.h > 80.0f);
            if (ed_r.w > 120.0f) {
                right_click_point(&h, ed_r.x + 80.0f, ed_r.y + 60.0f);
                cui_rect mf1 = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
                step_frames(&h, 2);
                cui_rect mr = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
                CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_EDITOR);
                CHECK(mf1.h > 0.0f && fabsf(mf1.h - mr.h) < 0.5f && fabsf(mf1.y - mr.y) < 0.5f);

                char exp_main[MCODE_PATH_MAX + 32];
                snprintf(exp_main, sizeof exp_main, "%s/main.c", repo_dir);
                cui_rect cp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ed-copy-path"));
                CHECK(cp_r.w > 80.0f && cp_r.h >= 18.0f);
                s_fake_clip_set_buf[0] = '\0';
                click_rect_center(&h, cp_r);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                CHECK_STR(s_fake_clip_set_buf, exp_main);

                right_click_point(&h, ed_r.x + 80.0f, ed_r.y + 60.0f);
                step_frames(&h, 2);
                cui_rect cpr_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ed-copy-rel"));
                CHECK(cpr_r.w > 80.0f && cpr_r.h >= 18.0f);
                s_fake_clip_set_buf[0] = '\0';
                click_rect_center(&h, cpr_r);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                CHECK_STR(s_fake_clip_set_buf, "main.c");
            }
        }
        mcode_ui_close_inspector(&h.mcode);
        step_frames(&h, 2);

        /* 36f. Left Sidebar Project context menu (pmenu): Copy Path + conditional Open in GitHub */
        if (h.mcode.store.project_count > 0) {
            mcode_project *proj = &h.mcode.store.projects[0];
            char proj_id[MCODE_ID_MAX];
            char proj_path[MCODE_PATH_MAX];
            char saved_remote[sizeof proj->remote_url];
            snprintf(proj_id, sizeof proj_id, "%s", proj->id);
            snprintf(proj_path, sizeof proj_path, "%s", proj->path);
            snprintf(saved_remote, sizeof saved_remote, "%s", proj->remote_url);

            snprintf(proj->remote_url, sizeof proj->remote_url, "%s",
                     "https://gitlab.com/acme/repo.git");
            step_frames(&h, 2);

            cui_push_id(h.ui, proj_id);
            cui_rect phdr_r = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);
            CHECK(phdr_r.w > 60.0f && phdr_r.h >= 20.0f);
            if (phdr_r.w > 60.0f) {
                right_click_point(&h, phdr_r.x + phdr_r.w * 0.4f, phdr_r.y + phdr_r.h * 0.5f);
                step_frames(&h, 12);

                cui_push_id(h.ui, proj_id);
                cui_id pmenu_pid = cui_make_id(h.ui, "pmenu") ^ 0xC7Cu;
                cui_push_id_int(h.ui, (int)pmenu_pid);
                cui_rect pcopy_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Copy Path"));
                cui_rect pgh_missing_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Open in GitHub"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(pcopy_r.w > 80.0f && pcopy_r.h >= 20.0f);
                CHECK(pgh_missing_r.w <= 0.0f);

                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 4);
                save_screenshot(&h, "36_project_ctx_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 4);
                save_screenshot(&h, "36_project_ctx_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 4);

                s_fake_clip_set_buf[0] = '\0';
                click_rect_center(&h, pcopy_r);
                step_frames(&h, 12);
                CHECK_STR(s_fake_clip_set_buf, proj_path);

                /* GitHub remote adds "Open in GitHub" above "Copy Path" */
                mcode_project *cur_p = mcode_store_find_project(&h.mcode.store, proj_id);
                CHECK(cur_p != NULL);
                if (cur_p) {
                    snprintf(cur_p->remote_url, sizeof cur_p->remote_url, "%s",
                             "git@github.com:Mzgs/Mcode.git");
                    step_frames(&h, 2);

                    right_click_point(&h, phdr_r.x + phdr_r.w * 0.4f, phdr_r.y + phdr_r.h * 0.5f);
                    step_frames(&h, 12);

                    cui_push_id(h.ui, proj_id);
                    cui_push_id_int(h.ui, (int)pmenu_pid);
                    cui_rect pgh_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Open in GitHub"));
                    cui_rect pcopy_gh_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Copy Path"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(pgh_r.w > 80.0f && pgh_r.h >= 20.0f);
                    CHECK(pcopy_gh_r.w > 80.0f && pgh_r.y + pgh_r.h <= pcopy_gh_r.y + 1.0f);

                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 4);
                    save_screenshot(&h, "36_project_ctx_github_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 4);
                    save_screenshot(&h, "36_project_ctx_github_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 4);

                    press_key(&h, CUI_KEY_ESCAPE, 0);
                    step_frames(&h, 4);
                }
            }

            mcode_project *restore_p = mcode_store_find_project(&h.mcode.store, proj_id);
            if (restore_p) {
                snprintf(restore_p->remote_url, sizeof restore_p->remote_url, "%s", saved_remote);
            }
        }
        CHECK(h.chrome.last_notify_seq == copy_notify_seq);
    }

    test_provider_comparison(&h, tmp_base, argv[0]);

    /* 38. Status bar provider CLI update pill is icon-only (no "Update" text label) */
    {
        bool saved_avail[APP_AGENT_COUNT];
        for (int i = 0; i < APP_AGENT_COUNT; ++i) {
            saved_avail[i] = h.mcode.cli_status.available[i];
        }
        h.mcode.cli_status.available[APP_AGENT_CLAUDE] = true;
        h.mcode.cli_status.available[APP_AGENT_CODEX] = true;

        mcode_mutex_lock(&h.mcode.cli_updates.mu);
        mcode_cli_update_info *cl = &h.mcode.cli_updates.items[APP_AGENT_CLAUDE];
        memset(cl, 0, sizeof *cl);
        cl->state = MCODE_CLI_UPD_AVAILABLE;
        cl->installed = true;
        cl->update_available = true;
        snprintf(cl->installed_version, sizeof cl->installed_version, "1.0.0");
        snprintf(cl->latest_version, sizeof cl->latest_version, "1.1.0");
        snprintf(cl->update_cmd_display, sizeof cl->update_cmd_display, "claude update");
        mcode_mutex_unlock(&h.mcode.cli_updates.mu);

        step_frames(&h, 3);
        cui_push_id(h.ui, "mcode-status");
        cui_rect one_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-cli-updates"));
        cui_pop_id(h.ui);
        CHECK(one_r.w > 24.0f && one_r.w < 60.0f);
        CHECK(one_r.h >= 20.0f && one_r.h <= 24.0f);

        mcode_mutex_lock(&h.mcode.cli_updates.mu);
        mcode_cli_update_info *cx = &h.mcode.cli_updates.items[APP_AGENT_CODEX];
        memset(cx, 0, sizeof *cx);
        cx->state = MCODE_CLI_UPD_AVAILABLE;
        cx->installed = true;
        cx->update_available = true;
        snprintf(cx->installed_version, sizeof cx->installed_version, "0.5.0");
        snprintf(cx->latest_version, sizeof cx->latest_version, "0.6.0");
        snprintf(cx->update_cmd_display, sizeof cx->update_cmd_display, "npm i -g @openai/codex");
        mcode_mutex_unlock(&h.mcode.cli_updates.mu);

        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 3);
        cui_push_id(h.ui, "mcode-status");
        cui_rect two_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-cli-updates"));
        cui_pop_id(h.ui);
        CHECK(two_r.w > one_r.w + 8.0f && two_r.w < 80.0f);
        save_screenshot(&h, "84_cli_updates_pill_dark.png");

        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "85_cli_updates_pill_light.png");

        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);
        click_rect_center(&h, two_r);
        step_frames(&h, 3);
        cui_push_id(h.ui, "mcode-status");
        CHECK(cui_popover_is_open(h.ui, "mcode-cli-updates-pop"));
        cui_pop_id(h.ui);
        save_screenshot(&h, "86_cli_updates_popover_dark.png");

        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "87_cli_updates_popover_light.png");

        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);
        click_rect_center(&h, two_r);
        step_frames(&h, 3);
        cui_push_id(h.ui, "mcode-status");
        CHECK(!cui_popover_is_open(h.ui, "mcode-cli-updates-pop"));
        cui_pop_id(h.ui);

        for (int i = 0; i < APP_AGENT_COUNT; ++i) {
            h.mcode.cli_status.available[i] = saved_avail[i];
        }
    }

    /* Sidebar filter prioritizes project name matches (exact > prefix > word-start >
     * substring > thread-only) while still matching threads across projects. */
    {
        char d_exact[MCODE_PATH_MAX], d_prefix[MCODE_PATH_MAX], d_word[MCODE_PATH_MAX];
        char d_sub[MCODE_PATH_MAX], d_other[MCODE_PATH_MAX];
        snprintf(d_exact,  sizeof d_exact,  "%s/orion_exact",  tmp_base);
        snprintf(d_prefix, sizeof d_prefix, "%s/orion_prefix", tmp_base);
        snprintf(d_word,   sizeof d_word,   "%s/orion_word",   tmp_base);
        snprintf(d_sub,    sizeof d_sub,    "%s/orion_sub",    tmp_base);
        snprintf(d_other,  sizeof d_other,  "%s/orion_other",  tmp_base);
        make_dir_p(d_exact);
        make_dir_p(d_prefix);
        make_dir_p(d_word);
        make_dir_p(d_sub);
        make_dir_p(d_other);

        /* Add in reverse priority order (add_project inserts at index 0), so Alpha sits
         * above all project-name matches in unfiltered store order. */
        char id_exact[MCODE_ID_MAX] = "", id_prefix[MCODE_ID_MAX] = "", id_word[MCODE_ID_MAX] = "";
        char id_sub[MCODE_ID_MAX] = "", id_other[MCODE_ID_MAX] = "";
        mcode_project *pe = mcode_store_add_project(&h.mcode.store, d_exact,  "Orion");
        if (pe) snprintf(id_exact,  sizeof id_exact,  "%s", pe->id);
        mcode_project *pp = mcode_store_add_project(&h.mcode.store, d_prefix, "orion-cli");
        if (pp) snprintf(id_prefix, sizeof id_prefix, "%s", pp->id);
        mcode_project *pw = mcode_store_add_project(&h.mcode.store, d_word,   "my-orion");
        if (pw) snprintf(id_word,   sizeof id_word,   "%s", pw->id);
        mcode_project *ps = mcode_store_add_project(&h.mcode.store, d_sub,    "chorion");
        if (ps) snprintf(id_sub,    sizeof id_sub,    "%s", ps->id);
        mcode_project *po = mcode_store_add_project(&h.mcode.store, d_other,  "Alpha");
        if (po) {
            po->collapsed = true;
            snprintf(id_other,  sizeof id_other,  "%s", po->id);
        }
        CHECK(id_exact[0] && id_prefix[0] && id_word[0] && id_sub[0] && id_other[0]);
        if (id_exact[0] && id_prefix[0] && id_word[0] && id_sub[0] && id_other[0]) {
            mcode_thread *t_ex = mcode_store_add_thread(
                &h.mcode.store, mcode_store_find_project(&h.mcode.store, id_exact),
                "Build pipeline", APP_AGENT_CLAUDE, "", false, NULL, NULL);
            mcode_thread *t_pr = mcode_store_add_thread(
                &h.mcode.store, mcode_store_find_project(&h.mcode.store, id_prefix),
                "Release script", APP_AGENT_CLAUDE, "", false, NULL, NULL);
            mcode_thread *t_wd = mcode_store_add_thread(
                &h.mcode.store, mcode_store_find_project(&h.mcode.store, id_word),
                "Docs cleanup", APP_AGENT_CLAUDE, "", false, NULL, NULL);
            mcode_thread *t_sb = mcode_store_add_thread(
                &h.mcode.store, mcode_store_find_project(&h.mcode.store, id_sub),
                "CI workflow", APP_AGENT_CLAUDE, "", false, NULL, NULL);
            mcode_thread *t_ot_match = mcode_store_add_thread(
                &h.mcode.store, mcode_store_find_project(&h.mcode.store, id_other),
                "Migrate to orion", APP_AGENT_CLAUDE, "", false, NULL, NULL);
            mcode_thread *t_ot_hide = mcode_store_add_thread(
                &h.mcode.store, mcode_store_find_project(&h.mcode.store, id_other),
                "Unrelated task", APP_AGENT_CLAUDE, "", false, NULL, NULL);
            CHECK(t_ex && t_pr && t_wd && t_sb && t_ot_match && t_ot_hide);
            char tid_ex[MCODE_ID_MAX], tid_ot_match[MCODE_ID_MAX], tid_ot_hide[MCODE_ID_MAX];
            snprintf(tid_ex, sizeof tid_ex, "%s", t_ex ? t_ex->id : "");
            snprintf(tid_ot_match, sizeof tid_ot_match, "%s", t_ot_match ? t_ot_match->id : "");
            snprintf(tid_ot_hide, sizeof tid_ot_hide, "%s", t_ot_hide ? t_ot_hide->id : "");

            h.mcode.store.show_sidebar = true;
            h.mcode.thread_search[0] = '\0';
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);

            /* Unfiltered: Alpha is at top (above Orion) */
            cui_push_id(h.ui, id_other);
            cui_rect r_other_unf = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);
            cui_push_id(h.ui, id_exact);
            cui_rect r_exact_unf = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);
            CHECK(r_other_unf.h > 0.0f && r_exact_unf.h > 0.0f && r_other_unf.y < r_exact_unf.y);

            /* Type "orion" into the sidebar search box */
            cui_rect sr = cui_get_rect(h.ui, cui_make_id(h.ui, "thread-search"));
            CHECK(sr.w > 80.0f && sr.h > 16.0f);
            click_rect_center(&h, sr);
            step_frames(&h, 2);
            type_text(&h, "orion");
            step_frames(&h, 3);
            CHECK_STR(h.mcode.thread_search, "orion");

            cui_push_id(h.ui, id_exact);
            cui_rect r_exact = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_rect r_exact_add = cui_get_rect(h.ui, cui_make_id(h.ui, "padd"));
            cui_push_id(h.ui, tid_ex);
            cui_rect r_ex_thr = cui_get_rect(h.ui, cui_make_id(h.ui, "trow"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);

            cui_push_id(h.ui, id_prefix);
            cui_rect r_prefix = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);

            cui_push_id(h.ui, id_word);
            cui_rect r_word = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);

            cui_push_id(h.ui, id_sub);
            cui_rect r_sub = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);

            cui_push_id(h.ui, id_other);
            cui_rect r_other = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_push_id(h.ui, tid_ot_match);
            cui_rect r_ot_match = cui_get_rect(h.ui, cui_make_id(h.ui, "trow"));
            cui_pop_id(h.ui);
            cui_push_id(h.ui, tid_ot_hide);
            cui_rect r_ot_hide = cui_get_rect(h.ui, cui_make_id(h.ui, "trow"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);

            CHECK(r_exact.h > 0.0f && r_prefix.h > 0.0f && r_word.h > 0.0f &&
                  r_sub.h > 0.0f && r_other.h > 0.0f);
            CHECK(r_exact.y < r_prefix.y);
            CHECK(r_prefix.y < r_word.y);
            CHECK(r_word.y < r_sub.y);
            CHECK(r_sub.y < r_other.y);
            CHECK(r_ex_thr.h > 0.0f);
            CHECK(r_ot_match.h > 0.0f);
            CHECK(r_ot_hide.h == 0.0f);

            save_screenshot(&h, "88_sidebar_filter_priority_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "89_sidebar_filter_priority_light.png");

            /* Clicking "+" on a matched project opens a new draft thread cleanly */
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);
            click_rect_center(&h, r_exact_add);
            step_frames(&h, 3);
            CHECK_STR(h.mcode.store.selected_project_id, id_exact);

            /* Clearing the filter restores normal store order (Alpha back above Orion) */
            h.mcode.thread_search[0] = '\0';
            step_frames(&h, 3);
            cui_push_id(h.ui, id_other);
            cui_rect r_other_after = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);
            cui_push_id(h.ui, id_exact);
            cui_rect r_exact_after = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);
            CHECK(r_other_after.y < r_exact_after.y);

            /* Clean up temporary test projects & their threads */
            mcode_ui_remove_project(&h.mcode, h.ui, id_exact);
            mcode_ui_remove_project(&h.mcode, h.ui, id_prefix);
            mcode_ui_remove_project(&h.mcode, h.ui, id_word);
            mcode_ui_remove_project(&h.mcode, h.ui, id_sub);
            mcode_ui_remove_project(&h.mcode, h.ui, id_other);
            step_frames(&h, 2);
        }
    }

    /* Sidebar per-project 3-thread cap + Show more/less + unfiltered-all search test */
    {
        char cap_dir[MCODE_PATH_MAX];
        snprintf(cap_dir, sizeof cap_dir, "%s/cap_proj", tmp_base);
        make_dir_p(cap_dir);
        mcode_project *cp = mcode_store_add_project(&h.mcode.store, cap_dir, "CapProj");
        CHECK(cp != NULL);
        char cap_pid[MCODE_ID_MAX] = "";
        if (cp) snprintf(cap_pid, sizeof cap_pid, "%s", cp->id);
        if (cap_pid[0]) {
            char tids[5][MCODE_ID_MAX];
            const char *titles[5] = {
                "Hidden Needle Alpha",
                "Hidden Older Beta",
                "Recent Thread Three",
                "Recent Thread Four",
                "Recent Thread Five",
            };
            bool ok_add = true;
            for (int ti = 0; ti < 5; ++ti) {
                mcode_project *cur = mcode_store_find_project(&h.mcode.store, cap_pid);
                mcode_thread *t = mcode_store_add_thread(
                    &h.mcode.store, cur, titles[ti], APP_AGENT_CLAUDE, "", false, NULL, NULL);
                if (t) snprintf(tids[ti], sizeof tids[ti], "%s", t->id);
                else ok_add = false;
            }
            CHECK(ok_add);
            if (ok_add) {
                h.mcode.store.show_sidebar = true;
                h.mcode.thread_search[0] = '\0';
                cui_scroll_to(h.ui, "sidebar-threads", 0.0f);
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 3);

                /* Only the last 3 threads (indices 4, 3, 2) are shown initially */
                cui_rect r4 = thread_row_rect(h.ui, cap_pid, tids[4]);
                cui_rect r3 = thread_row_rect(h.ui, cap_pid, tids[3]);
                cui_rect r2 = thread_row_rect(h.ui, cap_pid, tids[2]);
                CHECK(r4.h > 0.0f && r3.h > 0.0f && r2.h > 0.0f);
                CHECK(r4.y < r3.y && r3.y < r2.y);
                CHECK(thread_row_rect(h.ui, cap_pid, tids[1]).h == 0.0f);
                CHECK(thread_row_rect(h.ui, cap_pid, tids[0]).h == 0.0f);

                cui_push_id(h.ui, cap_pid);
                cui_rect sm_r = cui_get_rect(h.ui, cui_make_id(h.ui, "show-more-proj"));
                cui_rect sl_r = cui_get_rect(h.ui, cui_make_id(h.ui, "show-less-proj"));
                cui_pop_id(h.ui);
                CHECK(sm_r.w > 60.0f && sm_r.h >= 20.0f && sm_r.y > r2.y);
                CHECK(sl_r.h == 0.0f);

                save_screenshot(&h, "90_sidebar_show_more_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "91_sidebar_show_more_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* Filtering searches ALL threads, including ones hidden behind "Show more" */
                snprintf(h.mcode.thread_search, sizeof h.mcode.thread_search, "Hidden Needle");
                step_frames(&h, 3);
                cui_rect r0_filtered = thread_row_rect(h.ui, cap_pid, tids[0]);
                CHECK(r0_filtered.h > 0.0f && fabsf(r0_filtered.y - r4.y) < 1.0f);
                /* Clicking the old "Show more" position while filtering does not expand show_all */
                click_rect_center(&h, sm_r);
                step_frames(&h, 2);
                mcode_project *cp_now = mcode_store_find_project(&h.mcode.store, cap_pid);
                CHECK(cp_now && !cp_now->show_all_threads);

                /* Clearing filter restores the 3-thread cap (top slot selects tids[4], not tids[0]) */
                h.mcode.thread_search[0] = '\0';
                step_frames(&h, 3);
                click_rect_center(&h, r0_filtered);
                step_frames(&h, 2);
                CHECK_STR(h.mcode.store.selected_thread_id, tids[4]);

                /* Clicking "Show more" expands to all 5 threads and shows "Show less" */
                cui_push_id(h.ui, cap_pid);
                sm_r = cui_get_rect(h.ui, cui_make_id(h.ui, "show-more-proj"));
                cui_pop_id(h.ui);
                CHECK(sm_r.w > 60.0f && sm_r.h >= 20.0f);
                click_rect_center(&h, sm_r);
                step_frames(&h, 3);
                cp_now = mcode_store_find_project(&h.mcode.store, cap_pid);
                CHECK(cp_now && cp_now->show_all_threads);
                cui_rect r1_exp = thread_row_rect(h.ui, cap_pid, tids[1]);
                cui_rect r0_exp = thread_row_rect(h.ui, cap_pid, tids[0]);
                cui_push_id(h.ui, cap_pid);
                sl_r = cui_get_rect(h.ui, cui_make_id(h.ui, "show-less-proj"));
                cui_pop_id(h.ui);
                CHECK(r1_exp.h > 0.0f && r0_exp.h > 0.0f);
                CHECK(r2.y < r1_exp.y && r1_exp.y < r0_exp.y && r0_exp.y < sl_r.y);
                CHECK(sl_r.w > 60.0f && sl_r.h >= 20.0f);

                /* Clicking expanded tids[0] selects it */
                click_rect_center(&h, r0_exp);
                step_frames(&h, 2);
                CHECK_STR(h.mcode.store.selected_thread_id, tids[0]);

                /* Clicking "Show less" collapses back to the last 3 threads */
                click_rect_center(&h, sl_r);
                step_frames(&h, 3);
                cp_now = mcode_store_find_project(&h.mcode.store, cap_pid);
                CHECK(cp_now && !cp_now->show_all_threads);
                cui_push_id(h.ui, cap_pid);
                sm_r = cui_get_rect(h.ui, cui_make_id(h.ui, "show-more-proj"));
                cui_pop_id(h.ui);
                CHECK(sm_r.w > 60.0f && sm_r.h >= 20.0f && sm_r.y > r2.y && sm_r.y < sl_r.y);
                /* Old tids[0] position no longer hits tids[0] once collapsed */
                mcode_ui_select_thread(&h.mcode, tids[4]);
                step_frames(&h, 2);
                click_rect_center(&h, r0_exp);
                step_frames(&h, 2);
                CHECK(strcmp(h.mcode.store.selected_thread_id, tids[0]) != 0);

                /* Configurable "Threads per project" setting in Settings -> General */
                CHECK(h.chrome.settings.mcode.sidebar_max_threads == APP_SIDEBAR_MAX_THREADS_DEFAULT);
                h.chrome.settings_open = true;
                h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
                step_frames(&h, 2);
                cui_scroll_to(h.ui, "settings-page", 0.0f);
                step_frames(&h, 4);

                cui_id set_dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
                cui_push_id_int(h.ui, (int)set_dlg_id);
                cui_rect mt_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sidebar-max-threads"));
                cui_push_id(h.ui, "sidebar-max-threads");
                cui_push_id(h.ui, "Decrease");
                cui_rect mt_dec_r = cui_get_rect(h.ui, cui_make_id(h.ui, CUI_ICON_MINUS));
                cui_pop_id(h.ui);
                cui_push_id(h.ui, "Increase");
                cui_rect mt_inc_r = cui_get_rect(h.ui, cui_make_id(h.ui, CUI_ICON_PLUS));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(mt_r.w >= 120.0f && mt_r.h >= 28.0f);
                CHECK(mt_dec_r.w >= 20.0f && mt_inc_r.w >= 20.0f);
                CHECK(mt_dec_r.x + mt_dec_r.w <= mt_inc_r.x + 0.5f);

                /* Click "+" to raise cap from 3 -> 4, persist, and capture Settings screenshots */
                click_rect_center(&h, mt_inc_r);
                step_frames(&h, 3);
                CHECK(h.chrome.settings.mcode.sidebar_max_threads == 4);
                {
                    app_settings saved_mt;
                    memset(&saved_mt, 0, sizeof saved_mt);
                    CHECK(app_settings_load(&saved_mt, settings_path));
                    CHECK(saved_mt.mcode.sidebar_max_threads == 4);
                }
                cui_input_mouse_move(h.ui, mt_r.x - 20.0f, mt_r.y + mt_r.h * 0.5f);
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 3);
                save_screenshot(&h, "154_settings_max_threads_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "155_settings_max_threads_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                h.chrome.settings_open = false;
                step_frames(&h, 3);

                /* Sidebar now always shows 4 threads (4,3,2,1) with "Show more (1)" below tids[1] */
                cui_rect r1_cap4 = thread_row_rect(h.ui, cap_pid, tids[1]);
                cui_push_id(h.ui, cap_pid);
                cui_rect sm4_r = cui_get_rect(h.ui, cui_make_id(h.ui, "show-more-proj"));
                cui_pop_id(h.ui);
                CHECK(r1_cap4.h > 0.0f && r1_cap4.y > r2.y);
                CHECK(sm4_r.w > 60.0f && sm4_r.y > r1_cap4.y);
                save_screenshot(&h, "156_sidebar_max_threads_4_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "157_sidebar_max_threads_4_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* Raise cap from 4 -> 5 via "+" button: all 5 threads shown, no "Show more" row */
                h.chrome.settings_open = true;
                h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
                step_frames(&h, 3);
                click_rect_center(&h, mt_inc_r);
                step_frames(&h, 3);
                CHECK(h.chrome.settings.mcode.sidebar_max_threads == 5);
                h.chrome.settings_open = false;
                step_frames(&h, 3);
                cui_rect r0_cap5 = thread_row_rect(h.ui, cap_pid, tids[0]);
                CHECK(r0_cap5.h > 0.0f && r0_cap5.y > r1_cap4.y);
                /* Old "Show more" slot is now occupied by tids[0], clicking it selects tids[0] */
                click_rect_center(&h, sm4_r);
                step_frames(&h, 2);
                CHECK_STR(h.mcode.store.selected_thread_id, tids[0]);
                cp_now = mcode_store_find_project(&h.mcode.store, cap_pid);
                CHECK(cp_now && !cp_now->show_all_threads);

                /* Type "1" directly in number field, press Escape to blur, Escape again to close */
                h.chrome.settings_open = true;
                h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
                step_frames(&h, 3);
                cui_rect mt_text_r = { mt_r.x + 8.0f, mt_r.y + 4.0f, 36.0f, mt_r.h - 8.0f };
                click_rect_center(&h, mt_text_r);
                step_frames(&h, 2);
                press_key(&h, CUI_KEY_A, CUI_MOD_PRIMARY);
                type_text(&h, "1");
                step_frames(&h, 2);
                CHECK(h.chrome.settings.mcode.sidebar_max_threads == 1);
                /* First Escape blurs the number field without closing Settings */
                press_key(&h, CUI_KEY_ESCAPE, 0);
                step_frames(&h, 2);
                CHECK(h.chrome.settings_open);
                /* Second Escape closes Settings cleanly */
                press_key(&h, CUI_KEY_ESCAPE, 0);
                step_frames(&h, 3);
                CHECK(!h.chrome.settings_open);
                {
                    app_settings saved_mt1;
                    memset(&saved_mt1, 0, sizeof saved_mt1);
                    CHECK(app_settings_load(&saved_mt1, settings_path));
                    CHECK(saved_mt1.mcode.sidebar_max_threads == 1);
                }

                /* With cap == 1, "Show more (4)" sits right below tids[4] (above old r3 slot) */
                cui_push_id(h.ui, cap_pid);
                cui_rect sm1_r = cui_get_rect(h.ui, cui_make_id(h.ui, "show-more-proj"));
                cui_pop_id(h.ui);
                CHECK(sm1_r.w > 60.0f && sm1_r.y > r4.y && sm1_r.y < r2.y);

                /* Restore default setting (3) so subsequent tests remain isolated */
                h.chrome.settings.mcode.sidebar_max_threads = APP_SIDEBAR_MAX_THREADS_DEFAULT;
                CHECK(app_settings_save(&h.chrome.settings, settings_path));
                step_frames(&h, 2);
            }
            mcode_ui_remove_project(&h.mcode, h.ui, cap_pid);
            step_frames(&h, 2);
        }
    }

    /* Live running status pill: tool icons replace raw tool prefixes (read_file, run_command, etc.) */
    {
        char out[160];
        const char *ic = NULL;

        ic = mcode_ui_format_live_status("read_file: /repo/src/crypto/aead_gcm.h", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_FILE_TEXT) == 0);
        CHECK_STR(out, "src/crypto/aead_gcm.h");

        ic = mcode_ui_format_live_status("run_command: rg -n \"sh -lc\" /repo/src/", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_SQUARE_TERMINAL) == 0);
        CHECK_STR(out, "rg -n \"sh -lc\" src/");

        ic = mcode_ui_format_live_status("edit_file: /repo/src/main.c", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_PENCIL) == 0);
        CHECK_STR(out, "src/main.c");

        ic = mcode_ui_format_live_status("write_file: /repo/foo.h", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_PENCIL) == 0);
        CHECK_STR(out, "foo.h");

        ic = mcode_ui_format_live_status("Grep: status_text", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_SEARCH) == 0);
        CHECK_STR(out, "status_text");

        ic = mcode_ui_format_live_status("search_web: C99 snprintf", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_GLOBE) == 0);
        CHECK_STR(out, "C99 snprintf");

        ic = mcode_ui_format_live_status("Running: git status", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_SQUARE_TERMINAL) == 0);
        CHECK_STR(out, "git status");

        ic = mcode_ui_format_live_status("Running read_file...", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_FILE_TEXT) == 0);
        CHECK_STR(out, "Reading file");

        ic = mcode_ui_format_live_status("Running run_command...", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_SQUARE_TERMINAL) == 0);
        CHECK_STR(out, "Running command");

        ic = mcode_ui_format_live_status("Running Bash...", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_SQUARE_TERMINAL) == 0);
        CHECK_STR(out, "Running command");

        ic = mcode_ui_format_live_status("Sub-agent: explore", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_CPU) == 0);
        CHECK_STR(out, "explore");

        ic = mcode_ui_format_live_status("update_steps: Build and test", "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_ZAP) == 0);
        CHECK_STR(out, "Build and test");

        ic = mcode_ui_format_live_status("Thinking...", "/repo", out, sizeof out);
        CHECK(ic == NULL);
        CHECK_STR(out, "Thinking...");

        ic = mcode_ui_format_live_status("Retrying: rate limited", "/repo", out, sizeof out);
        CHECK(ic == NULL);
        CHECK_STR(out, "Retrying: rate limited");

        ic = mcode_ui_format_live_status("", "/repo", out, sizeof out);
        CHECK(ic == NULL);
        CHECK_STR(out, "Working");

        ic = mcode_ui_format_live_status(
            "run_command: rg -n \"sh -lc\" /very/long/path/one/two/three/four/five/six/seven/eight/projects...",
            "/repo", out, sizeof out);
        CHECK(ic != NULL && strcmp(ic, CUI_ICON_SQUARE_TERMINAL) == 0);
        CHECK(strstr(out, "....") == NULL);

        mcode_project *lp = mcode_store_find_project_by_path(&h.mcode.store, repo_dir);
        if (lp) {
            mcode_thread *lt = mcode_ui_create_thread(&h.mcode, h.ui, lp, "Live Tool Status",
                                                      APP_AGENT_AGY, "gemini-3-pro",
                                                      MCODE_PERM_SUPERVISED);
            if (lt) {
                mcode_turn *ltr = mcode_thread_add_turn(lt, "Inspect the crypto header and search usages");
                if (ltr) {
                    ltr->running = true;
                    ltr->started_mono = mcode_now_mono() - 71.0;
                    mcode_block *b1 = mcode_turn_add_block(ltr, MCODE_BLOCK_TOOL);
                    if (b1) {
                        snprintf(b1->tool_name, sizeof b1->tool_name, "read_file");
                        snprintf(b1->tool_detail, sizeof b1->tool_detail, "%s/src/crypto/aead_gcm.h", lt->workdir);
                        b1->status = CUI_TASK_DONE;
                    }
                    snprintf(lt->status_text, sizeof lt->status_text,
                             "read_file: %s/src/crypto/aead_gcm.h", lt->workdir);
                    mcode_ui_select_thread(&h.mcode, lt->id);
                    h.mcode.active_tab = -1;
                    h.mcode.store.show_diff_panel = false;
                    h.mcode.store.show_terminal_panel = false;
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 4);
                    save_screenshot(&h, "92_live_status_read_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 4);
                    save_screenshot(&h, "93_live_status_read_light.png");

                    snprintf(lt->status_text, sizeof lt->status_text,
                             "run_command: rg -n \"sh -lc\" %s/src/ %s/tests/", lt->workdir, lt->workdir);
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 4);
                    save_screenshot(&h, "94_live_status_cmd_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 4);
                    save_screenshot(&h, "95_live_status_cmd_light.png");
                    ltr->running = false;
                }
                char del_lt[MCODE_ID_MAX];
                snprintf(del_lt, sizeof del_lt, "%s", lt->id);
                mcode_ui_delete_thread(&h.mcode, h.ui, del_lt);
                step_frames(&h, 2);
            }
        }
    }

    /* TEST: Inspector tab middle-click close & right-click context menu (Close, Close Other Tabs, Close All) */
    {
        char tab_a_path[MCODE_PATH_MAX + 64], tab_b_path[MCODE_PATH_MAX + 64], tab_c_path[MCODE_PATH_MAX + 64];
        snprintf(tab_a_path, sizeof tab_a_path, "%s/src/tab_ctx_a.c", repo_dir);
        snprintf(tab_b_path, sizeof tab_b_path, "%s/src/tab_ctx_b.c", repo_dir);
        snprintf(tab_c_path, sizeof tab_c_path, "%s/src/tab_ctx_c.c", repo_dir);
        write_text_file(tab_a_path, "int tab_ctx_a(void) { return 1; }\n");
        write_text_file(tab_b_path, "int tab_ctx_b(void) { return 2; }\n");
        write_text_file(tab_c_path, "int tab_ctx_c(void) { return 3; }\n");

        mcode_ui_close_inspector(&h.mcode);
        h.mcode.store.show_diff_panel = true;
        h.mcode.store.show_terminal_panel = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        mcode_ui_refresh_workspace_git(&h.mcode);
        step_frames(&h, 2);

        /* Open a mix of file tabs and a diff (changes) tab */
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/tab_ctx_a.c");
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/tab_ctx_b.c");
        CHECK(h.mcode.git_file_count > 0);
        if (h.mcode.git_file_count > 0) {
            mcode_ui_open_diff_file(&h.mcode, 0);
        }
        step_frames(&h, 3);
        int initial_tabs = h.mcode.tab_count;
        CHECK(initial_tabs == 3);

        /* 1. Middle-click closes an inspector tab (diff tab) immediately */
        if (h.mcode.tab_count >= 2) {
            int last_idx = h.mcode.tab_count - 1;
            int last_id = h.mcode.tabs[last_idx].id;
            CHECK(h.mcode.tabs[last_idx].kind == MCODE_TAB_DIFF);
            cui_rect tab_r = {0};
            get_indexed_id(h.ui, last_id, "ws-tab", &tab_r);
            CHECK(tab_r.w > 20.0f && tab_r.h > 14.0f);
            middle_click_rect_center(&h, tab_r);
            step_frames(&h, 2);
            CHECK(h.mcode.tab_count == initial_tabs - 1);
            bool still_there = false;
            for (int i = 0; i < h.mcode.tab_count; ++i) {
                if (h.mcode.tabs[i].id == last_id) still_there = true;
            }
            CHECK(!still_there);
        }

        /* 2. Middle-clicking the close-icon area on a file tab also closes it */
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/tab_ctx_c.c");
        step_frames(&h, 2);
        {
            int cnt_before = h.mcode.tab_count;
            int close_id = h.mcode.tabs[cnt_before - 1].id;
            cui_rect x_r = {0};
            get_indexed_id(h.ui, close_id, "ws-tab-x", &x_r);
            CHECK(x_r.w >= 16.0f && x_r.h >= 16.0f);
            middle_click_rect_center(&h, x_r);
            step_frames(&h, 2);
            CHECK(h.mcode.tab_count == cnt_before - 1);
        }

        /* 3. Re-open 4 tabs (3 files + 1 diff) and test right-click tab context menu */
        mcode_ui_close_inspector(&h.mcode);
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/tab_ctx_a.c");
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/tab_ctx_b.c");
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/tab_ctx_c.c");
        if (h.mcode.git_file_count > 0) {
            mcode_ui_open_diff_file(&h.mcode, 0);
        }
        step_frames(&h, 3);
        CHECK(h.mcode.tab_count == 4);
        h.mcode.active_tab = h.mcode.tab_count - 1;
        step_frames(&h, 2);

        /* Right-clicking an inactive tab opens MCODE_FILE_CTX_TAB without switching active_tab */
        int target_id = h.mcode.tabs[1].id;
        int prev_active = h.mcode.active_tab;
        cui_rect t1_r = {0};
        get_indexed_id(h.ui, target_id, "ws-tab", &t1_r);
        CHECK(t1_r.w > 20.0f && t1_r.h > 14.0f);
        right_click_point(&h, t1_r.x + t1_r.w * 0.5f, t1_r.y + t1_r.h * 0.5f);
        step_frames(&h, 2);
        CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TAB);
        CHECK(h.mcode.file_ctx_index == target_id);
        CHECK(h.mcode.active_tab == prev_active);

        /* Capture dark & light screenshots of the tab context menu */
        cui_rect reveal_item_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tab-reveal"));
        cui_rect menu_normal_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
        CHECK(reveal_item_r.w > 80.0f && reveal_item_r.h >= 18.0f);
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);
        save_screenshot(&h, "96_tab_ctx_menu_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 2);
        save_screenshot(&h, "97_tab_ctx_menu_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Reveal in Finder is omitted when the file tab is deleted on disk, while Copy Path stays */
        h.mcode.tabs[1].disk_deleted = true;
        step_frames(&h, 2);
        cui_rect menu_deleted_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
        CHECK(menu_deleted_r.h > 40.0f && menu_deleted_r.h + 20.0f < menu_normal_r.h);
        h.mcode.tabs[1].disk_deleted = false;
        step_frames(&h, 2);

        /* Copy Path copies full path to clipboard and closes menu */
        s_fake_clip_set_buf[0] = '\0';
        cui_rect copy_path_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tab-copy-path"));
        CHECK(copy_path_r.w > 80.0f && copy_path_r.h >= 18.0f);
        click_rect_center(&h, copy_path_r);
        step_frames(&h, 2);
        CHECK(!h.mcode.file_ctx_open);
        CHECK(strstr(s_fake_clip_set_buf, "src/tab_ctx_b.c") != NULL &&
              strlen(s_fake_clip_set_buf) > strlen("src/tab_ctx_b.c"));

        /* Copy Relative Path copies relative path to clipboard and closes menu */
        get_indexed_id(h.ui, target_id, "ws-tab", &t1_r);
        right_click_point(&h, t1_r.x + t1_r.w * 0.5f, t1_r.y + t1_r.h * 0.5f);
        step_frames(&h, 2);
        s_fake_clip_set_buf[0] = '\0';
        cui_rect copy_rel_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tab-copy-rel"));
        CHECK(copy_rel_r.w > 80.0f && copy_rel_r.h >= 18.0f);
        click_rect_center(&h, copy_rel_r);
        step_frames(&h, 2);
        CHECK(!h.mcode.file_ctx_open);
        CHECK_STR(s_fake_clip_set_buf, "src/tab_ctx_b.c");

        /* Re-open menu for middle-click dismiss test below */
        get_indexed_id(h.ui, target_id, "ws-tab", &t1_r);
        right_click_point(&h, t1_r.x + t1_r.w * 0.5f, t1_r.y + t1_r.h * 0.5f);
        step_frames(&h, 2);
        CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TAB);

        /* Middle-clicking outside open context menu dismisses it without closing tabs */
        int cnt_before_mclick = h.mcode.tab_count;
        cui_rect t0_r = {0};
        get_indexed_id(h.ui, h.mcode.tabs[0].id, "ws-tab", &t0_r);
        middle_click_rect_center(&h, t0_r);
        step_frames(&h, 2);
        CHECK(!h.mcode.file_ctx_open);
        CHECK(h.mcode.tab_count == cnt_before_mclick);

        /* Context menu "Close" closes the right-clicked inactive tab */
        get_indexed_id(h.ui, target_id, "ws-tab", &t1_r);
        right_click_point(&h, t1_r.x + t1_r.w * 0.5f, t1_r.y + t1_r.h * 0.5f);
        step_frames(&h, 2);
        CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_TAB);
        cui_rect close_item_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tab-close"));
        CHECK(close_item_r.w > 80.0f && close_item_r.h >= 18.0f);
        click_rect_center(&h, close_item_r);
        step_frames(&h, 2);
        CHECK(!h.mcode.file_ctx_open);
        CHECK(h.mcode.tab_count == cnt_before_mclick - 1);
        for (int i = 0; i < h.mcode.tab_count; ++i) {
            CHECK(h.mcode.tabs[i].id != target_id);
        }

        /* Context menu "Close Other Tabs" keeps right-clicked tab even if it is dirty,
         * and prompts only when ANOTHER tab is dirty */
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/tab_ctx_b.c");
        step_frames(&h, 2);
        CHECK(h.mcode.tab_count == 4);
        int keep_id = h.mcode.tabs[0].id;
        h.mcode.tabs[0].dirty = true;
        int other_dirty_idx = h.mcode.tab_count - 1;
        CHECK(h.mcode.tabs[other_dirty_idx].kind == MCODE_TAB_FILE);
        h.mcode.tabs[other_dirty_idx].dirty = true;
        step_frames(&h, 2);

        get_indexed_id(h.ui, keep_id, "ws-tab", &t0_r);
        right_click_point(&h, t0_r.x + t0_r.w * 0.5f, t0_r.y + t0_r.h * 0.5f);
        step_frames(&h, 2);
        cui_rect others_item_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tab-close-others"));
        CHECK(others_item_r.w > 80.0f && others_item_r.h >= 18.0f);
        click_rect_center(&h, others_item_r);
        step_frames(&h, 2);
        CHECK(!h.mcode.file_ctx_open);
        CHECK(h.mcode.unsaved_dialog_open &&
              h.mcode.unsaved_action == MCODE_UNSAVED_CLOSE_OTHER_TABS &&
              h.mcode.unsaved_tab_id == keep_id);
        /* Discard other dirty tabs; kept tab stays open AND remains dirty */
        mcode_ui_finish_unsaved_action(&h.mcode, h.ui, false);
        step_frames(&h, 2);
        CHECK(!h.mcode.unsaved_dialog_open);
        CHECK(h.mcode.tab_count == 1 && h.mcode.tabs[0].id == keep_id && h.mcode.tabs[0].dirty);

        /* With only 1 tab open, "Close Other Tabs" is disabled; middle-click on dirty tab prompts */
        get_indexed_id(h.ui, keep_id, "ws-tab", &t0_r);
        right_click_point(&h, t0_r.x + t0_r.w * 0.5f, t0_r.y + t0_r.h * 0.5f);
        step_frames(&h, 2);
        others_item_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tab-close-others"));
        click_rect_center(&h, others_item_r);
        step_frames(&h, 2);
        /* Disabled item does not close the menu or tab */
        CHECK(h.mcode.file_ctx_open && h.mcode.tab_count == 1);
        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 2);
        CHECK(!h.mcode.file_ctx_open);

        /* Middle-clicking the dirty tab prompts Unsaved Changes; Escape cancels */
        get_indexed_id(h.ui, keep_id, "ws-tab", &t0_r);
        middle_click_rect_center(&h, t0_r);
        step_frames(&h, 2);
        CHECK(h.mcode.unsaved_dialog_open && h.mcode.unsaved_action == MCODE_UNSAVED_CLOSE_TAB);
        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 2);
        CHECK(!h.mcode.unsaved_dialog_open && h.mcode.tab_count == 1 && h.mcode.tabs[0].dirty);

        /* Context menu "Close All" prompts when dirty, and discards all tabs on confirmation */
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/tab_ctx_b.c");
        step_frames(&h, 2);
        CHECK(h.mcode.tab_count == 2);
        get_indexed_id(h.ui, h.mcode.tabs[1].id, "ws-tab", &t1_r);
        right_click_point(&h, t1_r.x + t1_r.w * 0.5f, t1_r.y + t1_r.h * 0.5f);
        step_frames(&h, 2);
        cui_rect all_item_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tab-close-all"));
        CHECK(all_item_r.w > 80.0f && all_item_r.h >= 18.0f);
        click_rect_center(&h, all_item_r);
        step_frames(&h, 2);
        CHECK(!h.mcode.file_ctx_open);
        CHECK(h.mcode.unsaved_dialog_open && h.mcode.unsaved_action == MCODE_UNSAVED_CLOSE_ALL_TABS);
        mcode_ui_finish_unsaved_action(&h.mcode, h.ui, false);
        step_frames(&h, 2);
        CHECK(!h.mcode.unsaved_dialog_open && h.mcode.tab_count == 0 && h.mcode.active_tab == -1);

        /* Context menu "Close All" closes all clean tabs immediately without prompt */
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/tab_ctx_a.c");
        mcode_ui_open_file_preview(&h.mcode, h.ui, repo_dir, "src/tab_ctx_b.c");
        step_frames(&h, 2);
        CHECK(h.mcode.tab_count == 2);
        get_indexed_id(h.ui, h.mcode.tabs[0].id, "ws-tab", &t0_r);
        right_click_point(&h, t0_r.x + t0_r.w * 0.5f, t0_r.y + t0_r.h * 0.5f);
        step_frames(&h, 2);
        all_item_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tab-close-all"));
        click_rect_center(&h, all_item_r);
        step_frames(&h, 2);
        CHECK(!h.mcode.file_ctx_open && !h.mcode.unsaved_dialog_open);
        CHECK(h.mcode.tab_count == 0 && h.mcode.active_tab == -1);
    }

    /* TEST: Codex request_user_input_async question card (live steer + post-turn idle submit & dismiss) */
    {
        char codex_cli[MCODE_PATH_MAX];
        char codex_log[MCODE_PATH_MAX];
        snprintf(codex_log, sizeof codex_log, "%s/codex_async_q.log", tmp_base);
        (void)remove(codex_log);
#ifdef _WIN32
        snprintf(codex_cli, sizeof codex_cli, "%s/mock-codex-async-q.cmd", tmp_base);
        write_text_file(codex_cli, "@more >nul\r\n");
#else
        snprintf(codex_cli, sizeof codex_cli, "%s/mock-codex-async-q.sh", tmp_base);
        char script[4096];
        snprintf(script, sizeof script,
                 "#!/bin/sh\n"
                 "if [ \"$1\" = \"--version\" ]; then echo 'codex-cli 0.174.0'; exit 0; fi\n"
                 "while IFS= read -r line; do\n"
                 "  printf '%%s\\n' \"$line\" >> '%s'\n"
                 "  case \"$line\" in\n"
                 "    *'\"method\":\"initialize\"'*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"userAgent\":\"codex/0.174.0\"}}\\n'\n"
                 "      ;;\n"
                 "    *'\"method\":\"thread/start\"'*|*'\"method\":\"thread/resume\"'*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"thread\":{\"id\":\"thr_async_q_1\"}}}\\n'\n"
                 "      ;;\n"
                 "    *'\"method\":\"turn/start\"'*LIVE_ASYNC_Q*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"turn\":{\"id\":\"turn_live_1\"}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/started\",\"params\":{\"turn\":{\"id\":\"turn_live_1\"}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\",\"params\":{\"item\":{\"type\":\"agentMessage\",\"id\":\"call_aq_1\",\"delivery\":\"async\",\"text\":\"The server firewall already allows all ports. Do you also want every SSH tunnel accessible publicly?\\\\n- Yes, expose all SSH tunnels\\\\n- Only allow traffic through the firewall\",\"questions\":[{\"title\":\"The server firewall already allows all ports. Do you also want every SSH tunnel accessible publicly?\",\"options\":[\"Yes, expose all SSH tunnels\",\"Only allow traffic through the firewall\"]}]}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\",\"params\":{\"item\":{\"type\":\"commandExecution\",\"id\":\"cmd_1\",\"command\":\"nft list ruleset\",\"aggregatedOutput\":\"policy accept;\",\"exitCode\":0,\"status\":\"completed\"}}}\\n'\n"
                 "      ;;\n"
                 "    *'\"method\":\"turn/steer\"'*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":100,\"result\":{\"turnId\":\"turn_live_1\"}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\",\"params\":{\"item\":{\"type\":\"agentMessage\",\"id\":\"msg_after_steer\",\"text\":\"Got it — keeping SSH tunnels local.\"}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":{\"turn\":{\"id\":\"turn_live_1\",\"status\":\"completed\"}}}\\n'\n"
                 "      ;;\n"
                 "    *'\"method\":\"turn/start\"'*IDLE_ASYNC_Q*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"turn\":{\"id\":\"turn_idle_2\"}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/started\",\"params\":{\"turn\":{\"id\":\"turn_idle_2\"}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\",\"params\":{\"item\":{\"type\":\"agentMessage\",\"id\":\"call_aq_2\",\"delivery\":\"async\",\"text\":\"Keep saved iptables rules?\\\\n- Remove saved restriction\\\\n- Keep current rules\",\"questions\":[{\"title\":\"Keep saved iptables rules?\",\"options\":[\"Remove saved restriction\",\"Keep current rules\"]}]}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":{\"turn\":{\"id\":\"turn_idle_2\",\"status\":\"completed\"}}}\\n'\n"
                 "      ;;\n"
                 "    *'\"method\":\"turn/start\"'*DISMISS_IDLE_Q*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"turn\":{\"id\":\"turn_idle_4\"}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/started\",\"params\":{\"turn\":{\"id\":\"turn_idle_4\"}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\",\"params\":{\"item\":{\"type\":\"agentMessage\",\"id\":\"call_aq_3\",\"delivery\":\"async\",\"text\":\"Dismissable question?\\\\n- Option A\",\"questions\":[{\"title\":\"Dismissable question?\",\"options\":[\"Option A\"]}]}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":{\"turn\":{\"id\":\"turn_idle_4\",\"status\":\"completed\"}}}\\n'\n"
                 "      ;;\n"
                 "    *'\"method\":\"turn/start\"'*)\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"turn\":{\"id\":\"turn_followup\"}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/started\",\"params\":{\"turn\":{\"id\":\"turn_followup\"}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\",\"params\":{\"item\":{\"type\":\"agentMessage\",\"id\":\"msg_fu\",\"text\":\"Applied your follow-up answer.\"}}}\\n'\n"
                 "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":{\"turn\":{\"id\":\"turn_followup\",\"status\":\"completed\"}}}\\n'\n"
                 "      ;;\n"
                 "  esac\n"
                 "done\n",
                 codex_log);
        write_text_file(codex_cli, script);
        (void)chmod(codex_cli, 0755);
#endif

        char prev_codex[sizeof h.chrome.settings.mcode.codex_bin];
        snprintf(prev_codex, sizeof prev_codex, "%s", h.chrome.settings.mcode.codex_bin);
        snprintf(h.chrome.settings.mcode.codex_bin, sizeof h.chrome.settings.mcode.codex_bin,
                 "%s", codex_cli);
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);

        mcode_project *cp = mcode_store_find_project(&h.mcode.store, h.mcode.store.selected_project_id);
        if (!cp && h.mcode.store.project_count > 0) cp = &h.mcode.store.projects[0];
        CHECK(cp != NULL);
        if (cp) {
            mcode_thread *tc = mcode_store_add_thread(&h.mcode.store, cp, "Codex Async Question",
                                                      APP_AGENT_CODEX, "", false, cp->path, "main");
            CHECK(tc != NULL);
            if (tc) {
                char tid_c[MCODE_ID_MAX];
                snprintf(tid_c, sizeof tid_c, "%s", tc->id);
                mcode_ui_select_thread(&h.mcode, tid_c);
                step_frames(&h, 2);

                /* 1. Async question while turn stays running -> live steer submission */
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                mcode_ui_send_prompt_ex(&h.mcode, h.ui, tc, "LIVE_ASYNC_Q", NULL, 0);
#ifdef _WIN32
                step_frames(&h, 4);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                if (tc) {
                    tc->pending_question.active = true;
                    tc->pending_question.is_async = true;
                    tc->pending_question.count = 1;
                    snprintf(tc->pending_question.items[0].id, sizeof tc->pending_question.items[0].id, "q1");
                    snprintf(tc->pending_question.items[0].question, sizeof tc->pending_question.items[0].question,
                             "The server firewall already allows all ports. Do you also want every SSH tunnel accessible publicly?");
                    tc->pending_question.items[0].allow_other = true;
                    tc->pending_question.items[0].option_count = 2;
                    snprintf(tc->pending_question.items[0].options[0].label,
                             sizeof tc->pending_question.items[0].options[0].label,
                             "Yes, expose all SSH tunnels");
                    snprintf(tc->pending_question.items[0].options[1].label,
                             sizeof tc->pending_question.items[0].options[1].label,
                             "Only allow traffic through the firewall");
                    tc->pending_question.items[0].selected_mask = 1u;
                }
#else
                for (int w = 0; w < 150; ++w) {
                    step_frame(&h);
                    tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                    if (tc && tc->pending_question.active && tc->pending_question.is_async &&
                        tc->turn_count > 0 && tc->turns[0].block_count >= 1) {
                        break;
                    }
                    usleep(10000);
                }
#endif
                step_frames(&h, 4);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                CHECK(tc && tc->pending_question.active && tc->pending_question.is_async);
                CHECK(tc && tc->pending_question.items[0].selected_mask == 1u);
                /* Verify no plain-text fallback block duplicated the async question */
                if (tc && tc->turn_count > 0) {
                    bool found_fallback_txt = false;
                    for (int bi = 0; bi < tc->turns[0].block_count; ++bi) {
                        if (tc->turns[0].blocks[bi].kind == MCODE_BLOCK_TEXT &&
                            strstr(mcode_str_cstr(&tc->turns[0].blocks[bi].text),
                                   "expose all SSH tunnels") != NULL) {
                            found_fallback_txt = true;
                        }
                    }
                    CHECK(!found_fallback_txt);
                }

                /* Capture dark & light screenshots of Codex async question card */
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 3);
                save_screenshot(&h, "98_codex_async_question_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "99_codex_async_question_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                cui_push_id(h.ui, "thread-transcript");
                cui_push_id(h.ui, tid_c);
                cui_push_id_int(h.ui, 0);
                cui_rect aq_card_r = cui_get_rect(h.ui, cui_make_id(h.ui, "question-card"));
                cui_push_id_int(h.ui, 0);
                cui_push_id_int(h.ui, 1);
                cui_rect aq_opt1_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qopt"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_rect aq_submit_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Submit Answer"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(aq_card_r.w > 200.0f && aq_card_r.h > 100.0f);
                CHECK(aq_opt1_r.w > 100.0f && aq_submit_r.w > 60.0f);

                /* Pick option 2 and submit -> live turn/steer while running */
                click_rect_center(&h, aq_opt1_r);
                step_frames(&h, 2);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                CHECK(tc && tc->pending_question.items[0].selected_mask == 2u);
                click_rect_center(&h, aq_submit_r);
                step_frames(&h, 3);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                CHECK(tc && !tc->pending_question.active);

#ifndef _WIN32
                for (int w = 0; w < 150; ++w) {
                    step_frame(&h);
                    tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                    if (tc && !tc->active_run) break;
                    usleep(10000);
                }
                step_frames(&h, 2);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                CHECK(tc && !tc->active_run && tc->turn_count == 1);
                {
                    char *txt = read_text_file(codex_log);
                    CHECK(txt != NULL);
                    if (txt) {
                        CHECK(strstr(txt, "\"method\":\"turn/steer\"") != NULL);
                        CHECK(strstr(txt, "Only allow traffic through the firewall") != NULL);
                        free(txt);
                    }
                }

                /* 2. Async question persists after clean turn completion; answering starts follow-up turn */
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                mcode_ui_send_prompt_ex(&h.mcode, h.ui, tc, "IDLE_ASYNC_Q", NULL, 0);
                for (int w = 0; w < 150; ++w) {
                    step_frame(&h);
                    tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                    if (tc && !tc->active_run && tc->turn_count == 2) break;
                    usleep(10000);
                }
                step_frames(&h, 4);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                CHECK(tc && !tc->active_run && tc->turn_count == 2);
                CHECK(tc && tc->pending_question.active && tc->pending_question.is_async);
                CHECK(tc && mcode_thread_needs_question(tc));

                cui_push_id(h.ui, "thread-transcript");
                cui_push_id(h.ui, tid_c);
                cui_push_id_int(h.ui, 1);
                cui_rect idle_card_r = cui_get_rect(h.ui, cui_make_id(h.ui, "question-card"));
                cui_push_id_int(h.ui, 0);
                cui_rect idle_other_r = cui_get_rect(h.ui, cui_make_id(h.ui, "q-other"));
                cui_pop_id(h.ui);
                cui_rect idle_submit_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Submit Answer"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(idle_card_r.w > 200.0f && idle_other_r.w > 100.0f && idle_submit_r.w > 60.0f);

                click_rect_center(&h, idle_other_r);
                type_text(&h, "Allow port 8006 only");
                step_frames(&h, 2);
                click_rect_center(&h, idle_submit_r);
                for (int w = 0; w < 150; ++w) {
                    step_frame(&h);
                    tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                    if (tc && !tc->active_run && tc->turn_count == 3) break;
                    usleep(10000);
                }
                step_frames(&h, 2);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                CHECK(tc && !tc->active_run && tc->turn_count == 3 && !tc->pending_question.active);
                if (tc && tc->turn_count == 3) {
                    CHECK_STR(mcode_str_cstr(&tc->turns[2].prompt), "Allow port 8006 only");
                }

                /* 3. Dismissing an idle async question clears it without starting a turn */
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                mcode_ui_send_prompt_ex(&h.mcode, h.ui, tc, "DISMISS_IDLE_Q", NULL, 0);
                for (int w = 0; w < 150; ++w) {
                    step_frame(&h);
                    tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                    if (tc && !tc->active_run && tc->turn_count == 4) break;
                    usleep(10000);
                }
                step_frames(&h, 4);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                CHECK(tc && !tc->active_run && tc->pending_question.active && tc->pending_question.is_async);

                cui_push_id(h.ui, "thread-transcript");
                cui_push_id(h.ui, tid_c);
                cui_push_id_int(h.ui, 3);
                cui_rect idle_dismiss_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Dismiss"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(idle_dismiss_r.w > 50.0f && idle_dismiss_r.h >= 24.0f);
                click_rect_center(&h, idle_dismiss_r);
                step_frames(&h, 3);
                tc = mcode_store_find_thread(&h.mcode.store, tid_c);
                CHECK(tc && !tc->active_run && !tc->pending_question.active && tc->turn_count == 4);
#else
                if (tc && tc->active_run) {
                    mcode_agent_destroy(tc->active_run);
                    tc->active_run = NULL;
                }
#endif
            }
        }
        snprintf(h.chrome.settings.mcode.codex_bin, sizeof h.chrome.settings.mcode.codex_bin,
                 "%s", prev_codex);
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);
    }

    /* Missing provider CLIs show Install buttons across composer, picker, usage, settings & dialogs */
    {
        mcode_cli_status saved_clis = h.mcode.cli_status;
        char saved_sel_tid[64];
        snprintf(saved_sel_tid, sizeof saved_sel_tid, "%s", h.mcode.store.selected_thread_id);

        mcode_thread *t = mcode_store_selected_thread(&h.mcode.store);
        app_agent_kind saved_agent = t ? t->agent : APP_AGENT_CLAUDE;
        if (t) t->agent = APP_AGENT_CODEX;

        h.mcode.cli_status.available[APP_AGENT_CLAUDE] = true;
        h.mcode.cli_status.available[APP_AGENT_CODEX] = false;
        h.mcode.cli_status.available[APP_AGENT_AGY] = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 3);

        /* 1. Composer strip shows Install button for missing thread provider */
        cui_rect cmp_install_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Install Codex###cli-install-1"));
        CHECK(cmp_install_r.w > 60.0f && cmp_install_r.h >= 22.0f);
        save_screenshot(&h, "100_missing_provider_composer_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "101_missing_provider_composer_light.png");

        /* 2. Model/provider picker shows inline not-installed banner + Install button */
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);
        cui_rect model_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "model-btn"));
        CHECK(model_btn_r.w > 40.0f && model_btn_r.h >= 24.0f);
        click_rect_center(&h, model_btn_r);
        step_frames(&h, 3);
        CHECK(cui_popover_is_open(h.ui, "model-picker-pop"));
        cui_id mp_pid = cui_make_id(h.ui, "model-picker-pop");
        cui_push_id_int(h.ui, (int)mp_pid);
        cui_rect pick_install_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Install###cli-install-1"));
        cui_pop_id(h.ui);
        CHECK(pick_install_r.w > 50.0f && pick_install_r.h >= 22.0f);
        save_screenshot(&h, "102_missing_provider_picker_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "103_missing_provider_picker_light.png");
        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 3);
        CHECK(!cui_popover_is_open(h.ui, "model-picker-pop"));

        /* 3. Usage popover shows Install button for missing providers & installing progress state */
        mcode_mutex_lock(&h.mcode.cli_updates.mu);
        mcode_cli_update_info saved_cx_upd = h.mcode.cli_updates.items[APP_AGENT_CODEX];
        mcode_cli_update_info saved_ag_upd = h.mcode.cli_updates.items[APP_AGENT_AGY];
        memset(&h.mcode.cli_updates.items[APP_AGENT_CODEX], 0, sizeof(mcode_cli_update_info));
        memset(&h.mcode.cli_updates.items[APP_AGENT_AGY], 0, sizeof(mcode_cli_update_info));
        h.mcode.cli_updates.items[APP_AGENT_CODEX].installing = true;
        h.mcode.cli_updates.items[APP_AGENT_CODEX].state = MCODE_CLI_UPD_UPDATING;
        snprintf(h.mcode.cli_updates.items[APP_AGENT_CODEX].status_line,
                 sizeof h.mcode.cli_updates.items[APP_AGENT_CODEX].status_line,
                 "Downloading codex release...");
        mcode_mutex_unlock(&h.mcode.cli_updates.mu);

        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 3);
        /* Status bar CLI pill shows active Installing state */
        cui_push_id(h.ui, "mcode-status");
        cui_rect sb_inst_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-cli-updates"));
        cui_rect sb_usage_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sb-usage-track"));
        cui_pop_id(h.ui);
        CHECK(sb_inst_r.w > 70.0f && sb_inst_r.h >= 20.0f);
        CHECK(sb_usage_r.w > 20.0f && sb_usage_r.h >= 18.0f);
        click_rect_center(&h, sb_usage_r);
        step_frames(&h, 3);
        cui_push_id(h.ui, "mcode-status");
        CHECK(cui_popover_is_open(h.ui, "mcode-usage-pop"));
        cui_id usage_pid = cui_make_id(h.ui, "mcode-usage-pop");
        cui_push_id_int(h.ui, (int)usage_pid);
        cui_push_id_int(h.ui, (int)APP_AGENT_CODEX);
        cui_rect usage_cx_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Installing###cli-install-1"));
        cui_pop_id(h.ui);
        cui_push_id_int(h.ui, (int)APP_AGENT_AGY);
        cui_rect usage_ag_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Install###cli-install-2"));
        cui_pop_id(h.ui);
        cui_pop_id(h.ui);
        cui_pop_id(h.ui);
        CHECK(usage_cx_r.w > 60.0f && usage_cx_r.h >= 22.0f);
        CHECK(usage_ag_r.w > 50.0f && usage_ag_r.h >= 22.0f);
        save_screenshot(&h, "104_missing_provider_usage_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "105_missing_provider_usage_light.png");
        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 3);

        mcode_mutex_lock(&h.mcode.cli_updates.mu);
        h.mcode.cli_updates.items[APP_AGENT_CODEX] = saved_cx_upd;
        h.mcode.cli_updates.items[APP_AGENT_AGY] = saved_ag_upd;
        mcode_mutex_unlock(&h.mcode.cli_updates.mu);

        /* 4. Settings -> General shows inline Install buttons only for missing CLIs */
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        h.chrome.settings_open = true;
        h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
        step_frames(&h, 3);
        cui_id set_dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
        cui_push_id_int(h.ui, (int)set_dlg_id);
        cui_rect set_page_r = cui_get_rect(h.ui, cui_make_id(h.ui, "settings-page"));
        cui_pop_id(h.ui);
        if (set_page_r.w > 200.0f && set_page_r.h > 200.0f) {
            cui_input_mouse_move(h.ui, set_page_r.x + set_page_r.w * 0.5f,
                                 set_page_r.y + set_page_r.h * 0.5f);
            for (int si = 0; si < 20; ++si) {
                cui_input_scroll(h.ui, 0.0f, 12.0f);
                step_frame(&h);
            }
            for (int si = 0; si < 5; ++si) {
                cui_input_scroll(h.ui, 0.0f, -2.0f);
                step_frame(&h);
            }
            step_frames(&h, 2);
        }
        cui_push_id_int(h.ui, (int)set_dlg_id);
        cui_rect set_cl_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Install###cli-install-0"));
        cui_rect set_cx_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Install###cli-install-1"));
        cui_rect set_ag_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Install###cli-install-2"));
        cui_pop_id(h.ui);
        CHECK(set_cl_r.w == 0.0f);
        CHECK(set_cx_r.w > 50.0f && set_cx_r.h >= 26.0f);
        CHECK(set_ag_r.w > 50.0f && set_ag_r.h >= 26.0f);
        save_screenshot(&h, "106_missing_provider_settings_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "107_missing_provider_settings_light.png");
        h.chrome.settings_open = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 3);

        /* 5. New Thread dialog shows Install button when missing provider is selected */
        h.mcode.new_thread_open = true;
        h.mcode.new_thread_agent = APP_AGENT_CODEX;
        step_frames(&h, 3);
        cui_id nt_dlg_id = cui_make_id(h.ui, "New Thread") ^ 0xD1A106u;
        cui_push_id_int(h.ui, (int)nt_dlg_id);
        cui_rect nt_inst_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Install Codex###cli-install-1"));
        cui_pop_id(h.ui);
        CHECK(nt_inst_r.w > 60.0f && nt_inst_r.h >= 22.0f);
        h.mcode.new_thread_open = false;
        step_frames(&h, 2);

        /* Restore state */
        if (t) t->agent = saved_agent;
        snprintf(h.mcode.store.selected_thread_id, sizeof h.mcode.store.selected_thread_id,
                 "%s", saved_sel_tid);
        h.mcode.cli_status = saved_clis;
        step_frames(&h, 2);
    }

    /* Remote Relay & Headless Worker end-to-end UI + dark/light screenshots */
    {
        char rkey[80];
        CHECK(mcode_relay_gen_key(rkey, sizeof rkey));
        int rport = 0;
        char rerr[256] = "";
        mcode_relay *relay = mcode_relay_start("127.0.0.1", 0, rkey, false, &rport, rerr, sizeof rerr);
        CHECK(relay != NULL && rport > 0);
        if (relay) {
            char wk_db[MCODE_PATH_MAX], wk_cfg[MCODE_PATH_MAX];
            char mock_rem_hold[MCODE_PATH_MAX] = "";
            snprintf(wk_db, sizeof wk_db, "%s/remote-worker.db", settings_dir);
            snprintf(wk_cfg, sizeof wk_cfg, "%s/remote-worker-settings.json", settings_dir);
            snprintf(mock_rem_hold, sizeof mock_rem_hold, "%s/mock_remote_hold.flag", settings_dir);
            (void)remove(mock_rem_hold);
            {
                app_settings ws;
                memset(&ws, 0, sizeof ws);
                ws.mcode.default_agent = APP_AGENT_CLAUDE;
#ifndef _WIN32
                char mock_rem_cli[MCODE_PATH_MAX];
                snprintf(mock_rem_cli, sizeof mock_rem_cli, "%s/mock_remote_claude.sh", settings_dir);
                FILE *mf = fopen(mock_rem_cli, "wb");
                if (mf) {
                    fprintf(mf,
                            "#!/bin/sh\n"
                            "echo '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"sess-ui-rem\"}'\n"
                            "while [ -f '%s' ]; do sleep 0.03; done\n"
                            "echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"Ready on remote host.\"}]}}'\n"
                            "echo '{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"total_cost_usd\":0.01}'\n",
                            mock_rem_hold);
                    fclose(mf);
                    chmod(mock_rem_cli, 0755);
                }
                snprintf(ws.mcode.claude_bin, sizeof ws.mcode.claude_bin, "%s", mock_rem_cli);
#else
                char mock_rem_cli[MCODE_PATH_MAX];
                snprintf(mock_rem_cli, sizeof mock_rem_cli, "%s/mock_remote_claude.cmd", settings_dir);
                FILE *mf = fopen(mock_rem_cli, "wb");
                if (mf) {
                    fprintf(mf,
                            "@echo off\r\n"
                            "echo {\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"sess-ui-rem\"}\r\n"
                            "echo {\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"Ready on remote host.\"}]}}\r\n"
                            "echo {\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"total_cost_usd\":0.01}\r\n");
                    fclose(mf);
                }
                snprintf(ws.mcode.claude_bin, sizeof ws.mcode.claude_bin, "%s", mock_rem_cli);
#endif
                snprintf(ws.mcode.codex_bin, sizeof ws.mcode.codex_bin, "mcode-nonexistent-codex");
                snprintf(ws.mcode.agy_bin, sizeof ws.mcode.agy_bin, "mcode-nonexistent-agy");
                (void)app_settings_save(&ws, wk_cfg);
            }
            mcode_serve_opts sopts;
            memset(&sopts, 0, sizeof sopts);
            snprintf(sopts.relay_addr, sizeof sopts.relay_addr, "127.0.0.1:%d", rport);
            snprintf(sopts.auth_key, sizeof sopts.auth_key, "%s", rkey);
            snprintf(sopts.worker_name, sizeof sopts.worker_name, "win-pc");
            snprintf(sopts.worker_id, sizeof sopts.worker_id, "win-pc");
            snprintf(sopts.settings_path, sizeof sopts.settings_path, "%s", wk_cfg);
            snprintf(sopts.db_path, sizeof sopts.db_path, "%s", wk_db);
            sopts.skip_update_check = true;
            sopts.verbose = false;

            mcode_serve *srv = mcode_serve_start(&sopts, rerr, sizeof rerr);
            CHECK(srv != NULL);

            h.chrome.settings.mcode.remote_enabled = true;
            snprintf(h.chrome.settings.mcode.remote_relay_url,
                     sizeof h.chrome.settings.mcode.remote_relay_url, "%s", sopts.relay_addr);
            snprintf(h.chrome.settings.mcode.remote_relay_key,
                     sizeof h.chrome.settings.mcode.remote_relay_key, "%s", rkey);
            mcode_remote_configure(h.mcode.remote, true, sopts.relay_addr, rkey);

            for (int i = 0; i < 120; ++i) {
                step_frames(&h, 1);
                const mcode_remote_worker *ww = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                if (ww && ww->state_synced) break;
#ifdef _WIN32
                Sleep(20);
#else
                usleep(20000);
#endif
            }
            CHECK(mcode_remote_worker_count(h.mcode.remote) == 1);

            /* Seed a simulated remote CLI update-available state so dark/light screenshots verify the Update badge & button */
            {
                mcode_remote_worker *wmut = (mcode_remote_worker *)mcode_remote_find_worker(h.mcode.remote, "win-pc");
                if (wmut) {
                    snprintf(wmut->cli_version[APP_AGENT_CODEX], sizeof wmut->cli_version[APP_AGENT_CODEX], "0.112.0");
                    snprintf(wmut->cli_latest[APP_AGENT_CODEX], sizeof wmut->cli_latest[APP_AGENT_CODEX], "0.114.0");
                    wmut->cli_update_available[APP_AGENT_CODEX] = true;
                }
            }

            /* 1. Settings -> Remote screenshots (Dark & Light) + Update All Clients interaction */
            h.chrome.settings_section = SETTINGS_SECTION_REMOTE;
            h.chrome.settings_open = true;
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            cui_scroll_to(h.ui, "settings-page", 0.0f);
            step_frames(&h, 4);
            save_screenshot(&h, "108_remote_settings_dark.png");

            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            cui_scroll_to(h.ui, "settings-page", 0.0f);
            step_frames(&h, 4);
            save_screenshot(&h, "109_remote_settings_light.png");

            /* Click "Update All Clients" in Settings -> Remote and verify roundtrip to worker */
            {
                const mcode_remote_worker *ww = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                CHECK(ww != NULL && ww->supports_app_update_rpc && ww->app_version[0] != '\0');

                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                cui_scroll_to(h.ui, "settings-page", 0.0f);
                step_frames(&h, 3);

                cui_id set_dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
                cui_push_id_int(h.ui, (int)set_dlg_id);
                cui_rect r_upd_all = cui_get_rect(h.ui, cui_make_id(h.ui, "###update-all-clients"));
                cui_pop_id(h.ui);
                CHECK(r_upd_all.w > 90.0f && r_upd_all.h >= 24.0f);

                if (r_upd_all.w > 90.0f) {
                    click_rect_center(&h, r_upd_all);
                    step_frames(&h, 2);
                    CHECK(strstr(h.chrome.last_notify_message, "Checking Mcode updates on 1 remote host") != NULL ||
                          strstr(h.chrome.last_notify_message, "--no-auto-update") != NULL);

                    bool saw_worker_reply = false;
                    for (int wi = 0; wi < 80; ++wi) {
                        step_frames(&h, 1);
                        ww = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                        if (ww && ww->app_update_state == MCODE_REMOTE_APP_UPDATE_ERROR &&
                            strstr(ww->app_update_error, "--no-auto-update") != NULL) {
                            saw_worker_reply = true;
                            break;
                        }
#ifdef _WIN32
                        Sleep(15);
#else
                        usleep(15000);
#endif
                    }
                    CHECK(saw_worker_reply);
                    CHECK(strstr(h.chrome.last_notify_message, "--no-auto-update") != NULL);

                    /* Verify Updating state renders loading button & badge cleanly, then test legacy warning */
                    mcode_remote_worker *wmut = (mcode_remote_worker *)mcode_remote_find_worker(h.mcode.remote, "win-pc");
                    if (wmut) {
                        wmut->app_update_state = MCODE_REMOTE_APP_UPDATE_UPDATING;
                        snprintf(wmut->app_update_target, sizeof wmut->app_update_target, "v0.1.30");
                        wmut->app_update_error[0] = '\0';
                        step_frames(&h, 3);
                        /* Clicking while loading is ignored */
                        uint64_t seq_before = h.chrome.last_notify_seq;
                        cui_push_id_int(h.ui, (int)set_dlg_id);
                        r_upd_all = cui_get_rect(h.ui, cui_make_id(h.ui, "###update-all-clients"));
                        cui_pop_id(h.ui);
                        if (r_upd_all.w > 90.0f) {
                            click_rect_center(&h, r_upd_all);
                            step_frames(&h, 2);
                        }
                        CHECK(h.chrome.last_notify_seq == seq_before);

                        /* Legacy worker shows helpful warning toast on click */
                        wmut->app_update_state = MCODE_REMOTE_APP_UPDATE_IDLE;
                        wmut->supports_app_update_rpc = false;
                        step_frames(&h, 2);
                        cui_push_id_int(h.ui, (int)set_dlg_id);
                        r_upd_all = cui_get_rect(h.ui, cui_make_id(h.ui, "###update-all-clients"));
                        cui_pop_id(h.ui);
                        if (r_upd_all.w > 90.0f) {
                            click_rect_center(&h, r_upd_all);
                            step_frames(&h, 2);
                        }
                        CHECK(strstr(h.chrome.last_notify_message, "older mcode --serve") != NULL);
                        CHECK(h.chrome.last_notify_tone == CUI_TONE_WARNING);

                        /* Restore clean state */
                        wmut->supports_app_update_rpc = true;
                        wmut->app_update_target[0] = '\0';
                        wmut->app_update_error[0] = '\0';
                        wmut->app_update_state = MCODE_REMOTE_APP_UPDATE_IDLE;
                    }
                }
            }

            h.chrome.settings_open = false;
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* 1b. Remote Add/Create Project dialog: New Project (name + location + git init) & Open Folder */
            {
                const mcode_remote_worker *ww = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                CHECK(ww != NULL && ww->default_project_dir[0] != '\0');

                mcode_ui_open_remote_project_modal(&h.mcode, "win-pc");
                step_frames(&h, 3);
                CHECK(h.mcode.remote_proj_modal_open);
                CHECK(h.mcode.remote_proj_mode == 0);
                CHECK(h.mcode.remote_proj_init_git);
                CHECK(h.mcode.remote_proj_parent[0] != '\0');
                if (ww) CHECK_STR(h.mcode.remote_proj_parent, ww->default_project_dir);

                /* Escape dismisses the modal cleanly even while name input has focus */
                press_key(&h, CUI_KEY_ESCAPE, 0);
                step_frames(&h, 2);
                CHECK(!h.mcode.remote_proj_modal_open);

                /* Re-open, type a project name + temp location, and capture dark & light screenshots */
                mcode_ui_open_remote_project_modal(&h.mcode, "win-pc");
                step_frames(&h, 3);
                CHECK(h.mcode.remote_proj_modal_open);

                char remote_new_parent[MCODE_PATH_MAX];
                snprintf(remote_new_parent, sizeof remote_new_parent, "%s/remote-projects", settings_dir);
                snprintf(h.mcode.remote_proj_parent, sizeof h.mcode.remote_proj_parent, "%s", remote_new_parent);
                type_text(&h, "my-remote-app");
                step_frames(&h, 3);
                CHECK_STR(h.mcode.remote_proj_new_name, "my-remote-app");

                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 3);
                save_screenshot(&h, "112_remote_new_project_dark.png");

                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "113_remote_new_project_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* Invalid project name with slash stays open and surfaces inline error */
                snprintf(h.mcode.remote_proj_new_name, sizeof h.mcode.remote_proj_new_name, "bad/name");
                step_frames(&h, 2);
                cui_id rem_dlg_id = cui_make_id(h.ui, "Add Project on win-pc###remote-proj-dialog") ^ 0xD1A106u;
                cui_push_id_int(h.ui, (int)rem_dlg_id);
                cui_rect r_create = cui_get_rect(h.ui, cui_make_id(h.ui, "Create Project"));
                cui_rect r_seg = cui_get_rect(h.ui, cui_make_id(h.ui, "remote-proj-mode"));
                cui_pop_id(h.ui);
                CHECK(r_create.w > 60.0f && r_create.h >= 24.0f);
                CHECK(r_seg.w > 120.0f && r_seg.h >= 24.0f);
                if (r_create.w > 60.0f) {
                    click_rect_center(&h, r_create);
                    step_frames(&h, 2);
                }
                CHECK(h.mcode.remote_proj_modal_open);
                CHECK(h.mcode.remote_proj_err[0] != '\0');

                /* Switch segmented control across all 4 tabs: Open Folder, Clone URL, GitHub, and back to New Project
                 * (re-query rect after inline alert shifted dialog height) */
                cui_push_id_int(h.ui, (int)rem_dlg_id);
                r_seg = cui_get_rect(h.ui, cui_make_id(h.ui, "remote-proj-mode"));
                cui_pop_id(h.ui);
                if (r_seg.w > 160.0f) {
                    float qw = r_seg.w * 0.25f;
                    cui_rect r_open_tab = { r_seg.x + qw * 1.0f, r_seg.y, qw, r_seg.h };
                    click_rect_center(&h, r_open_tab);
                    step_frames(&h, 2);
                    CHECK(h.mcode.remote_proj_mode == 1);
                    CHECK(h.mcode.remote_proj_err[0] == '\0');

                    /* Switch to Clone URL tab and capture screenshot */
                    cui_push_id_int(h.ui, (int)rem_dlg_id);
                    r_seg = cui_get_rect(h.ui, cui_make_id(h.ui, "remote-proj-mode"));
                    cui_pop_id(h.ui);
                    qw = r_seg.w * 0.25f;
                    cui_rect r_clone_tab = { r_seg.x + qw * 2.0f, r_seg.y, qw, r_seg.h };
                    click_rect_center(&h, r_clone_tab);
                    step_frames(&h, 2);
                    CHECK(h.mcode.remote_proj_mode == 2);
                    snprintf(h.mcode.remote_clone_url, sizeof h.mcode.remote_clone_url,
                             "https://github.com/acme/remote-service.git");
                    mcode_git_repo_name_from_url(h.mcode.remote_clone_url,
                                                 h.mcode.remote_clone_folder,
                                                 sizeof h.mcode.remote_clone_folder);
                    step_frames(&h, 3);
                    save_screenshot(&h, "114_remote_clone_url_dark.png");

                    /* Switch to GitHub tab with seeded repos & remote token-not-configured banner; capture dark & light */
                    mcode_github_state saved_github_state = h.mcode.github_state;
                    int saved_github_count = h.mcode.github_repo_count;
                    char saved_github_user[64];
                    snprintf(saved_github_user, sizeof saved_github_user, "%s", h.mcode.github_username);
                    mcode_github_repo *saved_github_repos = h.mcode.github_repos;
                    mcode_github_repo mock_repos[3];
                    memset(mock_repos, 0, sizeof mock_repos);
                    snprintf(mock_repos[0].full_name, sizeof mock_repos[0].full_name, "mustafa/mcode-engine");
                    snprintf(mock_repos[0].name, sizeof mock_repos[0].name, "mcode-engine");
                    snprintf(mock_repos[0].clone_url, sizeof mock_repos[0].clone_url, "https://github.com/mustafa/mcode-engine.git");
                    snprintf(mock_repos[0].description, sizeof mock_repos[0].description, "Core remote workspace engine");
                    snprintf(mock_repos[0].language, sizeof mock_repos[0].language, "C");
                    mock_repos[0].is_private = true;
                    snprintf(mock_repos[1].full_name, sizeof mock_repos[1].full_name, "mustafa/starter-kit");
                    snprintf(mock_repos[1].name, sizeof mock_repos[1].name, "starter-kit");
                    snprintf(mock_repos[1].clone_url, sizeof mock_repos[1].clone_url, "https://github.com/mustafa/starter-kit.git");
                    snprintf(mock_repos[1].description, sizeof mock_repos[1].description, "Cross-platform desktop template");
                    snprintf(mock_repos[1].language, sizeof mock_repos[1].language, "TypeScript");
                    h.mcode.github_state = MCODE_GITHUB_READY;
                    snprintf(h.mcode.github_username, sizeof h.mcode.github_username, "mustafa");
                    h.mcode.github_repos = mock_repos;
                    h.mcode.github_repo_count = 2;
                    mcode_remote_worker *wmut2 = (mcode_remote_worker *)mcode_remote_find_worker(h.mcode.remote, "win-pc");
                    int8_t saved_github_auth = wmut2 ? wmut2->github_auth : -1;
                    if (wmut2) { wmut2->github_auth = 0; }

                    cui_push_id_int(h.ui, (int)rem_dlg_id);
                    r_seg = cui_get_rect(h.ui, cui_make_id(h.ui, "remote-proj-mode"));
                    cui_pop_id(h.ui);
                    qw = r_seg.w * 0.25f;
                    cui_rect r_github_tab = { r_seg.x + qw * 3.0f, r_seg.y, qw, r_seg.h };
                    click_rect_center(&h, r_github_tab);
                    step_frames(&h, 3);
                    CHECK(h.mcode.remote_proj_mode == 3);

                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 3);
                    save_screenshot(&h, "115_remote_github_dark.png");

                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 3);
                    save_screenshot(&h, "116_remote_github_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);

                    /* Restore mocked GitHub state and settle layout before clicking back to New Project */
                    h.mcode.github_state = saved_github_state;
                    h.mcode.github_repo_count = saved_github_count;
                    h.mcode.github_repos = saved_github_repos;
                    snprintf(h.mcode.github_username, sizeof h.mcode.github_username, "%s", saved_github_user);
                    if (wmut2) { wmut2->github_auth = saved_github_auth; }
                    step_frames(&h, 2);

                    /* Switch back to New Project */
                    cui_push_id_int(h.ui, (int)rem_dlg_id);
                    r_seg = cui_get_rect(h.ui, cui_make_id(h.ui, "remote-proj-mode"));
                    cui_pop_id(h.ui);
                    qw = r_seg.w * 0.25f;
                    cui_rect r_new_tab = { r_seg.x, r_seg.y, qw, r_seg.h };
                    click_rect_center(&h, r_new_tab);
                    step_frames(&h, 2);
                    CHECK(h.mcode.remote_proj_mode == 0);
                }

                /* Submit a valid new remote project and verify it is created & synced */
                snprintf(h.mcode.remote_proj_new_name, sizeof h.mcode.remote_proj_new_name, "RemoteUIApp");
                step_frames(&h, 2);
                cui_push_id_int(h.ui, (int)rem_dlg_id);
                r_create = cui_get_rect(h.ui, cui_make_id(h.ui, "Create Project"));
                cui_pop_id(h.ui);
                if (r_create.w > 60.0f) {
                    click_rect_center(&h, r_create);
                    step_frames(&h, 2);
                }
                CHECK(!h.mcode.remote_proj_modal_open);

                int created_rem_pi = -1;
                for (int i = 0; i < 120 && created_rem_pi < 0; ++i) {
                    step_frames(&h, 1);
                    for (int pi = 0; pi < h.mcode.store.project_count; ++pi) {
                        const mcode_project *pp = &h.mcode.store.projects[pi];
                        if (mcode_project_is_remote(pp) && strcmp(pp->name, "RemoteUIApp") == 0) {
                            created_rem_pi = pi;
                            break;
                        }
                    }
#ifdef _WIN32
                    Sleep(20);
#else
                    usleep(20000);
#endif
                }
                CHECK(created_rem_pi >= 0);
                if (created_rem_pi >= 0) {
                    CHECK(h.mcode.store.projects[created_rem_pi].is_git_repo);
                    /* Remove the extra test project so subsequent single-remote-project assertions stay exact */
                    char crid[MCODE_ID_MAX];
                    snprintf(crid, sizeof crid, "%s", h.mcode.store.projects[created_rem_pi].remote_project_id);
                    CHECK(mcode_remote_remove_project(h.mcode.remote, "win-pc", crid));
                    for (int i = 0; i < 100; ++i) {
                        step_frames(&h, 1);
                        bool still = false;
                        for (int pi = 0; pi < h.mcode.store.project_count; ++pi) {
                            if (mcode_project_is_remote(&h.mcode.store.projects[pi]) &&
                                strcmp(h.mcode.store.projects[pi].name, "RemoteUIApp") == 0) {
                                still = true;
                                break;
                            }
                        }
                        if (!still) break;
#ifdef _WIN32
                        Sleep(20);
#else
                        usleep(20000);
#endif
                    }
                }
            }

            /* 2. Add a remote project & thread on win-pc and inspect Sidebar + Remote Chat */
            CHECK(mcode_remote_add_project(h.mcode.remote, "win-pc", repo_dir, "WinApp"));
            int rem_pi = -1;
            for (int i = 0; i < 100 && rem_pi < 0; ++i) {
                step_frames(&h, 1);
                for (int pi = 0; pi < h.mcode.store.project_count; ++pi) {
                    if (mcode_project_is_remote(&h.mcode.store.projects[pi])) { rem_pi = pi; break; }
                }
#ifdef _WIN32
                Sleep(20);
#else
                usleep(20000);
#endif
            }
            CHECK(rem_pi >= 0);
            if (rem_pi >= 0) {
                char rpid[MCODE_ID_MAX];
                char rem_local_pid[MCODE_ID_MAX];
                snprintf(rpid, sizeof rpid, "%s", h.mcode.store.projects[rem_pi].remote_project_id);
                snprintf(rem_local_pid, sizeof rem_local_pid, "%s", h.mcode.store.projects[rem_pi].id);

                /* Rename remote project via the Rename Project dialog and verify it survives reconnect */
                mcode_ui_open_rename_project(&h.mcode, &h.mcode.store.projects[rem_pi]);
                step_frames(&h, 3);
                CHECK(h.mcode.rename_project_open);
                snprintf(h.mcode.rename_project_buf, sizeof h.mcode.rename_project_buf, "WinApp Renamed");
                step_frames(&h, 1);
                cui_id ren_proj_dlg_id = cui_make_id(h.ui, "Rename Project") ^ 0xD1A106u;
                cui_push_id_int(h.ui, (int)ren_proj_dlg_id);
                cui_rect r_save = cui_get_rect(h.ui, cui_make_id(h.ui, "Save"));
                cui_pop_id(h.ui);
                CHECK(r_save.w > 20.0f && r_save.h > 16.0f);
                if (r_save.w > 20.0f && r_save.h > 16.0f) {
                    click_rect_center(&h, r_save);
                    step_frames(&h, 2);
                }
                CHECK(!h.mcode.rename_project_open);
                for (int i = 0; i < 20; ++i) {
                    step_frames(&h, 1);
#ifdef _WIN32
                    Sleep(20);
#else
                    usleep(20000);
#endif
                }
                {
                    mcode_project *rp_mut = mcode_store_find_project(&h.mcode.store, rem_local_pid);
                    if (rp_mut) snprintf(rp_mut->name, sizeof rp_mut->name, "Stale Before Resync");
                }
                mcode_remote_reconnect(h.mcode.remote);
                bool rename_persisted = false;
                for (int i = 0; i < 200; ++i) {
                    step_frames(&h, 1);
                    const mcode_remote_worker *ww = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                    mcode_project *rp_check = mcode_store_find_project(&h.mcode.store, rem_local_pid);
                    CHECK(rp_check != NULL);
                    if (ww && ww->online && ww->state_synced &&
                        rp_check && strcmp(rp_check->name, "WinApp Renamed") == 0) {
                        rename_persisted = true;
                        break;
                    }
#ifdef _WIN32
                    Sleep(20);
#else
                    usleep(20000);
#endif
                }
                CHECK(rename_persisted);

                /* Add & remove quick actions and edit overrides on remote project via Project Quick Actions
                 * dialog, capture dark/light screenshots, and verify persistence across reconnect. */
                {
                    mcode_project *rp_qa = mcode_store_find_project(&h.mcode.store, rem_local_pid);
                    CHECK(rp_qa != NULL);
                    int initial_actions = rp_qa ? rp_qa->action_count : 0;
                    CHECK(initial_actions >= 1);

                    mcode_ui_open_project_actions_for(&h.mcode, h.ui, rem_local_pid);
                    step_frames(&h, 3);
                    CHECK(h.mcode.actions_dialog_open);

                    /* Fill Label & Shell command and click Add */
                    cui_id qa_dlg_id = cui_make_id(h.ui, "Project Quick Actions") ^ 0xD1A106u;
                    cui_push_id_int(h.ui, (int)qa_dlg_id);
                    cui_rect r_name = cui_get_rect(h.ui, cui_make_id(h.ui, "qa-name"));
                    cui_rect r_cmd = cui_get_rect(h.ui, cui_make_id(h.ui, "qa-cmd"));
                    cui_rect r_browse = cui_get_rect(h.ui, cui_make_id(h.ui, "Browse"));
                    cui_pop_id(h.ui);
                    CHECK(r_name.w > 40.0f && r_name.h > 16.0f);
                    CHECK(r_cmd.w > 40.0f && r_cmd.h > 16.0f);
                    CHECK(r_browse.w == 0.0f); /* Local file Browse button is hidden on remote projects */

                    click_rect_center(&h, r_name);
                    type_text(&h, "Lint");
                    step_frames(&h, 2);
                    click_rect_center(&h, r_cmd);
                    type_text(&h, "npm run lint");
                    step_frames(&h, 2);

                    cui_push_id_int(h.ui, (int)qa_dlg_id);
                    cui_rect r_add = cui_get_rect(h.ui, cui_make_id(h.ui, "Add"));
                    cui_pop_id(h.ui);
                    CHECK(r_add.w > 20.0f && r_add.h > 16.0f);
                    if (r_add.w > 20.0f && r_add.h > 16.0f) {
                        click_rect_center(&h, r_add);
                        step_frames(&h, 3);
                    }
                    rp_qa = mcode_store_find_project(&h.mcode.store, rem_local_pid);
                    CHECK(rp_qa != NULL && rp_qa->action_count == initial_actions + 1);

                    /* Add a temporary second action and remove it via the Trash icon button */
                    cui_push_id_int(h.ui, (int)qa_dlg_id);
                    r_name = cui_get_rect(h.ui, cui_make_id(h.ui, "qa-name"));
                    r_cmd = cui_get_rect(h.ui, cui_make_id(h.ui, "qa-cmd"));
                    cui_pop_id(h.ui);
                    click_rect_center(&h, r_name);
                    type_text(&h, "DropMe");
                    step_frames(&h, 2);
                    click_rect_center(&h, r_cmd);
                    type_text(&h, "echo drop");
                    step_frames(&h, 2);
                    cui_push_id_int(h.ui, (int)qa_dlg_id);
                    r_add = cui_get_rect(h.ui, cui_make_id(h.ui, "Add"));
                    cui_pop_id(h.ui);
                    if (r_add.w > 20.0f && r_add.h > 16.0f) {
                        click_rect_center(&h, r_add);
                        step_frames(&h, 3);
                    }
                    rp_qa = mcode_store_find_project(&h.mcode.store, rem_local_pid);
                    CHECK(rp_qa != NULL && rp_qa->action_count == initial_actions + 2);
                    if (rp_qa && rp_qa->action_count == initial_actions + 2) {
                        cui_push_id_int(h.ui, (int)qa_dlg_id);
                        cui_push_id_int(h.ui, rp_qa->action_count - 1);
                        cui_push_id(h.ui, "Remove action");
                        cui_rect r_del = cui_get_rect(h.ui, cui_make_id(h.ui, CUI_ICON_TRASH_2));
                        cui_pop_id(h.ui);
                        cui_pop_id(h.ui);
                        cui_pop_id(h.ui);
                        CHECK(r_del.w > 12.0f && r_del.h > 12.0f);
                        if (r_del.w > 12.0f && r_del.h > 12.0f) {
                            click_rect_center(&h, r_del);
                            step_frames(&h, 3);
                        }
                    }
                    rp_qa = mcode_store_find_project(&h.mcode.store, rem_local_pid);
                    CHECK(rp_qa != NULL && rp_qa->action_count == initial_actions + 1);

                    /* Edit project custom instructions */
                    cui_push_id_int(h.ui, (int)qa_dlg_id);
                    cui_rect r_inst = cui_get_rect(h.ui, cui_make_id(h.ui, "proj-inst"));
                    cui_pop_id(h.ui);
                    CHECK(r_inst.w > 80.0f && r_inst.h > 24.0f);
                    if (r_inst.w > 80.0f && r_inst.h > 24.0f) {
                        click_rect_center(&h, r_inst);
                        type_text(&h, "Remote rules");
                        step_frames(&h, 2);
                    }

                    /* Capture dark & light screenshots of remote Project Quick Actions dialog */
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 3);
                    save_screenshot(&h, "140_remote_quick_actions_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 3);
                    save_screenshot(&h, "141_remote_quick_actions_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);

                    /* Click Done to close & flush pending remote override edits */
                    cui_push_id_int(h.ui, (int)qa_dlg_id);
                    cui_rect r_done = cui_get_rect(h.ui, cui_make_id(h.ui, "Done"));
                    cui_pop_id(h.ui);
                    CHECK(r_done.w > 20.0f && r_done.h > 16.0f);
                    if (r_done.w > 20.0f && r_done.h > 16.0f) {
                        click_rect_center(&h, r_done);
                        step_frames(&h, 2);
                    }
                    CHECK(!h.mcode.actions_dialog_open);

                    /* Let worker persist & echo state before forcing reconnect */
                    for (int i = 0; i < 20; ++i) {
                        step_frames(&h, 1);
#ifdef _WIN32
                        Sleep(20);
#else
                        usleep(20000);
#endif
                    }

                    /* Force full reconnect (preserves mirrors while resyncing from worker SQLite DB) */
                    {
                        mcode_project *rp_mut = mcode_store_find_project(&h.mcode.store, rem_local_pid);
                        if (rp_mut) {
                            rp_mut->action_count = 0;
                            rp_mut->custom_instructions[0] = '\0';
                        }
                    }
                    mcode_remote_reconnect(h.mcode.remote);
                    bool qa_persisted = false;
                    for (int i = 0; i < 200; ++i) {
                        step_frames(&h, 1);
                        const mcode_remote_worker *ww = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                        mcode_project *rp_check = mcode_store_find_project(&h.mcode.store, rem_local_pid);
                        CHECK(rp_check != NULL);
                        if (ww && ww->online && ww->state_synced &&
                            rp_check && rp_check->action_count == initial_actions + 1 &&
                            strcmp(rp_check->actions[rp_check->action_count - 1].name, "Lint") == 0 &&
                            strcmp(rp_check->actions[rp_check->action_count - 1].command, "npm run lint") == 0 &&
                            strcmp(rp_check->custom_instructions, "Remote rules") == 0) {
                            qa_persisted = true;
                            break;
                        }
#ifdef _WIN32
                        Sleep(20);
#else
                        usleep(20000);
#endif
                    }
                    CHECK(qa_persisted);
                }

                /* Clicking a remote project in the sidebar (or its "+" button) must open
                 * an unsent draft without creating or saving a remote thread until a message is sent. */
                cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                step_frames(&h, 4);
                cui_push_id(h.ui, "win-pc");
                cui_push_id(h.ui, rem_local_pid);
                cui_rect r_phdr = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                cui_rect r_padd = cui_get_rect(h.ui, cui_make_id(h.ui, "padd"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(r_phdr.w > 40.0f && r_phdr.h >= 20.0f);
                CHECK(r_padd.w >= 20.0f && r_padd.h >= 20.0f);
                if (r_phdr.w > 40.0f && r_phdr.h >= 20.0f) {
                    click_rect_center(&h, r_phdr);
                    for (int i = 0; i < 8; ++i) {
                        step_frames(&h, 1);
#ifdef _WIN32
                        Sleep(20);
#else
                        usleep(20000);
#endif
                    }
                    mcode_thread *dsel = mcode_store_selected_thread(&h.mcode.store);
                    CHECK(dsel != NULL);
                    if (dsel) {
                        CHECK(mcode_thread_is_remote(dsel));
                        CHECK(dsel->is_draft);
                        CHECK(dsel->remote_thread_id[0] == '\0');
                    }
                    /* Click project header again and click "+" — still no real remote thread created */
                    cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                    step_frames(&h, 2);
                    cui_push_id(h.ui, "win-pc");
                    cui_push_id(h.ui, rem_local_pid);
                    r_phdr = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    click_rect_center(&h, r_phdr);
                    step_frames(&h, 3);
                    cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                    step_frames(&h, 2);
                    cui_push_id(h.ui, "win-pc");
                    cui_push_id(h.ui, rem_local_pid);
                    r_padd = cui_get_rect(h.ui, cui_make_id(h.ui, "padd"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    click_rect_center(&h, r_padd);
                    for (int i = 0; i < 8; ++i) {
                        step_frames(&h, 1);
#ifdef _WIN32
                        Sleep(20);
#else
                        usleep(20000);
#endif
                    }
                    CHECK(!h.mcode.remote_proj_modal_open);
                    int real_rem_threads = 0;
                    int draft_rem_threads = 0;
                    for (int ti = 0; ti < h.mcode.store.thread_count; ++ti) {
                        const mcode_thread *tt = &h.mcode.store.threads[ti];
                        if (!mcode_thread_is_remote(tt)) continue;
                        if (tt->is_draft) ++draft_rem_threads;
                        else ++real_rem_threads;
                    }
                    CHECK(draft_rem_threads == 1);
                    CHECK(real_rem_threads == 0);

                    /* Selecting a local thread discards the unsent remote draft cleanly */
                    for (int ti = 0; ti < h.mcode.store.thread_count; ++ti) {
                        if (!mcode_thread_is_remote(&h.mcode.store.threads[ti]) &&
                            !h.mcode.store.threads[ti].is_draft) {
                            mcode_ui_select_thread(&h.mcode, h.mcode.store.threads[ti].id);
                            break;
                        }
                    }
                    step_frames(&h, 2);
                    int any_rem_after_leave = 0;
                    for (int ti = 0; ti < h.mcode.store.thread_count; ++ti) {
                        if (mcode_thread_is_remote(&h.mcode.store.threads[ti])) ++any_rem_after_leave;
                    }
                    CHECK(any_rem_after_leave == 0);
                }

                CHECK(mcode_remote_create_thread(h.mcode.remote, "win-pc", rpid,
                                                 "Build Windows Target", APP_AGENT_CODEX, "",
                                                 MCODE_PERM_ACCEPT_EDITS));
                int rem_ti = -1;
                for (int i = 0; i < 100 && rem_ti < 0; ++i) {
                    step_frames(&h, 1);
                    for (int ti = 0; ti < h.mcode.store.thread_count; ++ti) {
                        if (mcode_thread_is_remote(&h.mcode.store.threads[ti])) { rem_ti = ti; break; }
                    }
#ifdef _WIN32
                    Sleep(20);
#else
                    usleep(20000);
#endif
                }
                CHECK(rem_ti >= 0);
                if (rem_ti >= 0) {
                    mcode_ui_select_thread(&h.mcode, h.mcode.store.threads[rem_ti].id);
                    cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                    step_frames(&h, 4);
                    save_screenshot(&h, "110_remote_workspace_dark.png");

                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                    step_frames(&h, 4);
                    save_screenshot(&h, "111_remote_workspace_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                }

                /* Creating a second remote project must place it at the top of this worker's
                 * sidebar list, and starting a thread on a lower remote project must promote
                 * it to the top — matching local project behavior without displacing local[0]. */
                {
                    char order_parent[MCODE_PATH_MAX];
                    snprintf(order_parent, sizeof order_parent, "%s/remote-order-ui", settings_dir);
                    CHECK(mcode_remote_create_project(h.mcode.remote, "win-pc",
                                                      order_parent, "RemoteTopApp", true));
                    int top_pi = -1, old_pi = -1;
                    char top_local_pid[MCODE_ID_MAX] = "";
                    for (int i = 0; i < 120; ++i) {
                        step_frames(&h, 1);
                        top_pi = -1;
                        old_pi = -1;
                        for (int pi = 0; pi < h.mcode.store.project_count; ++pi) {
                            const mcode_project *pp = &h.mcode.store.projects[pi];
                            if (!mcode_project_is_remote(pp)) continue;
                            if (strcmp(pp->name, "RemoteTopApp") == 0) top_pi = pi;
                            if (strcmp(pp->id, rem_local_pid) == 0) old_pi = pi;
                        }
                        if (top_pi >= 0 && old_pi >= 0) break;
#ifdef _WIN32
                        Sleep(20);
#else
                        usleep(20000);
#endif
                    }
                    CHECK(top_pi >= 0 && old_pi >= 0 && top_pi < old_pi);
                    CHECK(!mcode_project_is_remote(&h.mcode.store.projects[0]));
                    if (top_pi >= 0 && old_pi >= 0) {
                        snprintf(top_local_pid, sizeof top_local_pid, "%s",
                                 h.mcode.store.projects[top_pi].id);

                        cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                        step_frames(&h, 4);
                        cui_push_id(h.ui, "win-pc");
                        cui_push_id(h.ui, top_local_pid);
                        cui_rect r_top = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                        cui_pop_id(h.ui);
                        cui_push_id(h.ui, rem_local_pid);
                        cui_rect r_old = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                        cui_pop_id(h.ui);
                        cui_pop_id(h.ui);
                        CHECK(r_top.w > 40.0f && r_old.w > 40.0f);
                        CHECK(r_top.y < r_old.y);

                        /* Creating a thread on the lower remote project promotes it above RemoteTopApp */
                        CHECK(mcode_remote_create_thread(h.mcode.remote, "win-pc", rpid,
                                                         "Promote WinApp Thread", APP_AGENT_CODEX,
                                                         "", MCODE_PERM_ACCEPT_EDITS));
                        bool promoted_ui = false;
                        for (int i = 0; i < 120; ++i) {
                            step_frames(&h, 1);
                            top_pi = -1;
                            old_pi = -1;
                            for (int pi = 0; pi < h.mcode.store.project_count; ++pi) {
                                const mcode_project *pp = &h.mcode.store.projects[pi];
                                if (strcmp(pp->id, top_local_pid) == 0) top_pi = pi;
                                if (strcmp(pp->id, rem_local_pid) == 0) old_pi = pi;
                            }
                            if (old_pi >= 0 && top_pi >= 0 && old_pi < top_pi) {
                                promoted_ui = true;
                                break;
                            }
#ifdef _WIN32
                            Sleep(20);
#else
                            usleep(20000);
#endif
                        }
                        CHECK(promoted_ui);
                        cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                        step_frames(&h, 4);
                        cui_push_id(h.ui, "win-pc");
                        cui_push_id(h.ui, top_local_pid);
                        r_top = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                        cui_pop_id(h.ui);
                        cui_push_id(h.ui, rem_local_pid);
                        r_old = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                        cui_pop_id(h.ui);
                        cui_pop_id(h.ui);
                        CHECK(r_old.w > 40.0f && r_top.w > 40.0f);
                        CHECK(r_old.y < r_top.y);

                        /* Starting a draft thread via UI send on the now-lower RemoteTopApp
                         * promotes it immediately and holds its top spot across subsequent polls. */
                        mcode_project *tp = mcode_store_find_project(&h.mcode.store, top_local_pid);
                        CHECK(tp != NULL);
                        if (tp) {
                            mcode_thread *draft = mcode_ui_quick_new_thread(&h.mcode, h.ui, tp);
                            CHECK(draft != NULL && draft->is_draft);
                            if (draft) {
                                draft->agent = APP_AGENT_CLAUDE;
                                draft->model[0] = '\0';
                                CHECK(mcode_ui_send_prompt_ex(&h.mcode, h.ui, draft,
                                                              "Start remote thread at top",
                                                              NULL, 0));
                                /* Sent message must appear immediately before the remote worker replies */
                                CHECK(draft->turn_count == 1 && draft->turns[0].optimistic &&
                                      draft->turns[0].running && draft->remote_running);
                                CHECK_STR(mcode_str_cstr(&draft->turns[0].prompt),
                                          "Start remote thread at top");
                                for (int i = 0; i < 150; ++i) {
                                    step_frames(&h, 1);
                                    const mcode_thread *sel = mcode_store_selected_thread(&h.mcode.store);
                                    if (sel && !sel->is_draft && sel->turn_count > 0 && !sel->remote_running) {
                                        break;
                                    }
#ifdef _WIN32
                                    Sleep(20);
#else
                                    usleep(20000);
#endif
                                }
                                /* Confirm the temporary remote draft was discarded with no ghost duplicate */
                                {
                                    int leftover_drafts = 0;
                                    for (int di = 0; di < h.mcode.store.thread_count; ++di) {
                                        const mcode_thread *dt = &h.mcode.store.threads[di];
                                        if (mcode_thread_is_remote(dt) && dt->is_draft) ++leftover_drafts;
                                    }
                                    CHECK(leftover_drafts == 0);
                                }
                                cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                                step_frames(&h, 4);
                                cui_push_id(h.ui, "win-pc");
                                cui_push_id(h.ui, top_local_pid);
                                r_top = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                                cui_pop_id(h.ui);
                                cui_push_id(h.ui, rem_local_pid);
                                r_old = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                                cui_pop_id(h.ui);
                                cui_pop_id(h.ui);
                                CHECK(!mcode_project_is_remote(&h.mcode.store.projects[0]));
                                CHECK(r_top.w > 40.0f && r_old.w > 40.0f);
                                CHECK(r_top.y < r_old.y);

                                save_screenshot(&h, "117_remote_sidebar_order_dark.png");
                                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                                cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                                step_frames(&h, 4);
                                save_screenshot(&h, "118_remote_sidebar_order_light.png");
                                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;

                                /* Remote machine sidebar expand/collapse interaction test */
                                {
                                    const mcode_remote_worker *w_ec = mcode_remote_find_worker(
                                        h.mcode.remote, "win-pc");
                                    CHECK(w_ec && !w_ec->collapsed);
                                    cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                                    step_frames(&h, 4);
                                    cui_push_id(h.ui, "win-pc");
                                    cui_rect r_whdr_exp = cui_get_rect(h.ui, cui_make_id(h.ui, "whdr"));
                                    cui_pop_id(h.ui);
                                    CHECK(r_whdr_exp.w > 40.0f && r_whdr_exp.h >= 20.0f);
                                    if (r_whdr_exp.w > 40.0f && r_whdr_exp.h >= 20.0f) {
                                        /* 1. Click machine header -> collapses machine and hides its projects */
                                        click_rect_center(&h, r_whdr_exp);
                                        step_frames(&h, 4);
                                        w_ec = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                                        CHECK(w_ec && w_ec->collapsed);
                                        cui_push_id(h.ui, "win-pc");
                                        cui_rect r_whdr = cui_get_rect(h.ui, cui_make_id(h.ui, "whdr"));
                                        cui_pop_id(h.ui);
                                        /* Collapsing hides both remote projects, shifting win-pc down to bottom */
                                        CHECK(r_whdr.y > r_whdr_exp.y + 80.0f);

                                        save_screenshot(&h, "152_remote_machine_collapsed_dark.png");
                                        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                                        step_frames(&h, 3);
                                        save_screenshot(&h, "153_remote_machine_collapsed_light.png");
                                        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                        step_frames(&h, 2);

                                        /* 2. Clicking '+' sibling button opens modal without expanding */
                                        cui_rect r_plus_btn = {
                                            r_whdr.x + r_whdr.w + 4.0f, r_whdr.y, 26.0f, r_whdr.h
                                        };
                                        click_rect_center(&h, r_plus_btn);
                                        step_frames(&h, 2);
                                        CHECK(h.mcode.remote_proj_modal_open);
                                        w_ec = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                                        CHECK(w_ec && w_ec->collapsed);
                                        h.mcode.remote_proj_modal_open = false;
                                        step_frames(&h, 2);

                                        /* 3. Filtering temporarily reveals matching remote project without mutating collapsed */
                                        snprintf(h.mcode.thread_search, sizeof h.mcode.thread_search,
                                                 "RemoteTopApp");
                                        cui_scroll_to(h.ui, "sidebar-threads", 0.0f);
                                        step_frames(&h, 4);
                                        cui_push_id(h.ui, "win-pc");
                                        cui_rect r_whdr_flt = cui_get_rect(h.ui, cui_make_id(h.ui, "whdr"));
                                        cui_push_id(h.ui, top_local_pid);
                                        r_top = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                                        cui_pop_id(h.ui);
                                        cui_pop_id(h.ui);
                                        CHECK(r_top.w > 40.0f && r_top.y > r_whdr_flt.y);
                                        w_ec = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                                        CHECK(w_ec && w_ec->collapsed);
                                        /* Clicking header while filtering must not mutate collapsed */
                                        if (r_whdr_flt.w > 40.0f && r_whdr_flt.h >= 20.0f) {
                                            click_rect_center(&h, r_whdr_flt);
                                            step_frames(&h, 2);
                                        }
                                        w_ec = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                                        CHECK(w_ec && w_ec->collapsed);
                                        h.mcode.thread_search[0] = '\0';
                                        /* Step 1 frame so full sidebar height updates before scrolling to bottom */
                                        step_frames(&h, 1);
                                        cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                                        step_frames(&h, 4);
                                        cui_push_id(h.ui, "win-pc");
                                        r_whdr = cui_get_rect(h.ui, cui_make_id(h.ui, "whdr"));
                                        cui_pop_id(h.ui);
                                        CHECK(r_whdr.y > r_whdr_exp.y + 80.0f);

                                        /* 4. Click machine header again -> expands back */
                                        click_rect_center(&h, r_whdr);
                                        step_frames(&h, 1);
                                        cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                                        step_frames(&h, 4);
                                        w_ec = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                                        CHECK(w_ec && !w_ec->collapsed);
                                        cui_push_id(h.ui, "win-pc");
                                        cui_rect r_whdr_reexp = cui_get_rect(h.ui, cui_make_id(h.ui, "whdr"));
                                        cui_push_id(h.ui, top_local_pid);
                                        r_top = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                                        cui_pop_id(h.ui);
                                        cui_push_id(h.ui, rem_local_pid);
                                        r_old = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                                        cui_pop_id(h.ui);
                                        cui_pop_id(h.ui);
                                        CHECK(r_whdr_reexp.y < r_top.y && r_top.y < r_old.y);

                                        /* 5. Keyboard Space/Enter on focused whdr collapses & expands */
                                        press_key(&h, CUI_KEY_SPACE, 0);
                                        step_frames(&h, 2);
                                        w_ec = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                                        CHECK(w_ec && w_ec->collapsed);
                                        press_key(&h, CUI_KEY_ENTER, 0);
                                        step_frames(&h, 2);
                                        w_ec = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                                        CHECK(w_ec && !w_ec->collapsed);

                                        /* 6. Starting a quick new thread on a remote project auto-expands its machine */
                                        char saved_tid_ec[MCODE_ID_MAX];
                                        snprintf(saved_tid_ec, sizeof saved_tid_ec, "%s",
                                                 h.mcode.store.selected_thread_id);
                                        CHECK(mcode_remote_set_worker_collapsed(
                                            h.mcode.remote, "win-pc", true));
                                        mcode_project *tp_ec = mcode_store_find_project(
                                            &h.mcode.store, top_local_pid);
                                        CHECK(tp_ec != NULL);
                                        if (tp_ec) {
                                            (void)mcode_ui_quick_new_thread(&h.mcode, h.ui, tp_ec);
                                            w_ec = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                                            CHECK(w_ec && !w_ec->collapsed);
                                        }
                                        if (saved_tid_ec[0]) {
                                            mcode_ui_select_thread(&h.mcode, saved_tid_ec);
                                        }
                                        step_frames(&h, 2);

                                        /* 7. Remote PC & remote project collapse/expand state persists across restart */
                                        {
                                            bool orig_caret = h.chrome.settings.mcode.project_collapse_caret_only;
                                            h.chrome.settings.mcode.project_collapse_caret_only = false;
                                            mcode_project *tp_p = mcode_store_find_project(&h.mcode.store, top_local_pid);
                                            mcode_project *rp_p = mcode_store_find_project(&h.mcode.store, rem_local_pid);
                                            CHECK(tp_p && !tp_p->collapsed && rp_p && !rp_p->collapsed);

                                            /* Collapse top_local_pid by clicking its header */
                                            step_frames(&h, 1);
                                            cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                                            step_frames(&h, 4);
                                            cui_push_id(h.ui, "win-pc");
                                            cui_push_id(h.ui, top_local_pid);
                                            cui_rect r_tp_hdr = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                                            cui_pop_id(h.ui);
                                            cui_pop_id(h.ui);
                                            CHECK(r_tp_hdr.w > 40.0f && r_tp_hdr.h >= 20.0f);
                                            h.mcode.state_dirty = false;
                                            click_rect_center(&h, r_tp_hdr);
                                            step_frames(&h, 2);
                                            tp_p = mcode_store_find_project(&h.mcode.store, top_local_pid);
                                            CHECK(tp_p && tp_p->collapsed);
                                            CHECK(h.mcode.state_dirty);
                                            CHECK(mcode_store_is_remote_project_collapsed(
                                                &h.mcode.store, top_local_pid));

                                            /* Caret-only toggle on rem_local_pid also marks dirty & updates store */
                                            h.chrome.settings.mcode.project_collapse_caret_only = true;
                                            step_frames(&h, 1);
                                            cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                                            step_frames(&h, 4);
                                            cui_push_id(h.ui, "win-pc");
                                            cui_push_id(h.ui, rem_local_pid);
                                            cui_rect r_rp_caret = cui_get_rect(h.ui, cui_make_id(h.ui, "pcaret"));
                                            cui_pop_id(h.ui);
                                            cui_pop_id(h.ui);
                                            CHECK(r_rp_caret.w >= 16.0f && r_rp_caret.h >= 16.0f);
                                            h.mcode.state_dirty = false;
                                            click_rect_center(&h, r_rp_caret);
                                            step_frames(&h, 2);
                                            rp_p = mcode_store_find_project(&h.mcode.store, rem_local_pid);
                                            CHECK(rp_p && rp_p->collapsed);
                                            CHECK(h.mcode.state_dirty);
                                            CHECK(mcode_store_is_remote_project_collapsed(
                                                &h.mcode.store, rem_local_pid));
                                            /* Expand rem_local_pid back via caret */
                                            step_frames(&h, 1);
                                            cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                                            step_frames(&h, 4);
                                            cui_push_id(h.ui, "win-pc");
                                            cui_push_id(h.ui, rem_local_pid);
                                            r_rp_caret = cui_get_rect(h.ui, cui_make_id(h.ui, "pcaret"));
                                            cui_pop_id(h.ui);
                                            cui_pop_id(h.ui);
                                            h.mcode.state_dirty = false;
                                            click_rect_center(&h, r_rp_caret);
                                            step_frames(&h, 2);
                                            rp_p = mcode_store_find_project(&h.mcode.store, rem_local_pid);
                                            CHECK(rp_p && !rp_p->collapsed);
                                            CHECK(h.mcode.state_dirty);
                                            CHECK(!mcode_store_is_remote_project_collapsed(
                                                &h.mcode.store, rem_local_pid));
                                            h.chrome.settings.mcode.project_collapse_caret_only = orig_caret;
                                            step_frames(&h, 2);

                                            /* Collapse remote machine win-pc via header click */
                                            cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                                            step_frames(&h, 4);
                                            cui_push_id(h.ui, "win-pc");
                                            cui_rect r_wh_p = cui_get_rect(h.ui, cui_make_id(h.ui, "whdr"));
                                            cui_pop_id(h.ui);
                                            CHECK(r_wh_p.w > 40.0f && r_wh_p.h >= 20.0f);
                                            h.mcode.state_dirty = false;
                                            click_rect_center(&h, r_wh_p);
                                            step_frames(&h, 2);
                                            w_ec = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                                            CHECK(w_ec && w_ec->collapsed);
                                            CHECK(h.mcode.state_dirty);
                                            CHECK(mcode_store_is_remote_worker_collapsed(
                                                &h.mcode.store, "win-pc"));

                                            /* Save DB and simulate a cold restart connecting to the live worker */
                                            CHECK(mcode_store_save(&h.mcode.store, h.mcode.state_path));
                                            h.mcode.state_dirty = false;

                                            mcode_store reloaded_rem;
                                            mcode_store_init(&reloaded_rem);
                                            CHECK(mcode_store_load(&reloaded_rem, h.mcode.state_path));
                                            mcode_remote_client *rc_re = mcode_remote_create();
                                            CHECK(rc_re != NULL);
                                            mcode_remote_configure(rc_re, true, sopts.relay_addr, rkey);
                                            bool re_synced = false;
                                            for (int ri = 0; ri < 160; ++ri) {
                                                (void)mcode_remote_poll(rc_re, &reloaded_rem,
                                                                        NULL, 0, NULL, 0);
                                                const mcode_remote_worker *ww_re =
                                                    mcode_remote_find_worker(rc_re, "win-pc");
                                                if (ww_re && ww_re->state_synced &&
                                                    mcode_store_find_project(&reloaded_rem, top_local_pid) &&
                                                    mcode_store_find_project(&reloaded_rem, rem_local_pid)) {
                                                    re_synced = true;
                                                    break;
                                                }
#ifdef _WIN32
                                                Sleep(25);
#else
                                                usleep(25000);
#endif
                                            }
                                            CHECK(re_synced);
                                            const mcode_remote_worker *ww_re =
                                                mcode_remote_find_worker(rc_re, "win-pc");
                                            const mcode_project *tp_re =
                                                mcode_store_find_project(&reloaded_rem, top_local_pid);
                                            const mcode_project *rp_re =
                                                mcode_store_find_project(&reloaded_rem, rem_local_pid);
                                            CHECK(ww_re && ww_re->collapsed);
                                            CHECK(tp_re && tp_re->collapsed);
                                            CHECK(rp_re && !rp_re->collapsed);
                                            mcode_remote_destroy(rc_re);
                                            mcode_store_free(&reloaded_rem);

                                            /* Expand win-pc and top_local_pid back via UI and clean up */
                                            cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                                            step_frames(&h, 4);
                                            cui_push_id(h.ui, "win-pc");
                                            r_wh_p = cui_get_rect(h.ui, cui_make_id(h.ui, "whdr"));
                                            cui_pop_id(h.ui);
                                            h.mcode.state_dirty = false;
                                            click_rect_center(&h, r_wh_p);
                                            step_frames(&h, 1);
                                            cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                                            step_frames(&h, 4);
                                            w_ec = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                                            CHECK(w_ec && !w_ec->collapsed);
                                            CHECK(h.mcode.state_dirty);
                                            CHECK(!mcode_store_is_remote_worker_collapsed(
                                                &h.mcode.store, "win-pc"));

                                            cui_push_id(h.ui, "win-pc");
                                            cui_push_id(h.ui, top_local_pid);
                                            r_tp_hdr = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
                                            cui_pop_id(h.ui);
                                            cui_pop_id(h.ui);
                                            h.mcode.state_dirty = false;
                                            click_rect_center(&h, r_tp_hdr);
                                            step_frames(&h, 2);
                                            tp_p = mcode_store_find_project(&h.mcode.store, top_local_pid);
                                            CHECK(tp_p && !tp_p->collapsed);
                                            CHECK(h.mcode.state_dirty);
                                            CHECK(!mcode_store_is_remote_project_collapsed(
                                                &h.mcode.store, top_local_pid));

                                            if (saved_tid_ec[0]) {
                                                mcode_ui_select_thread(&h.mcode, saved_tid_ec);
                                            }
                                            step_frames(&h, 2);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            /* 3. Remote Git & File Explorer interactive UI flow + dark/light screenshots */
            {
                char rem_ws_dir[MCODE_PATH_MAX], werr[256] = "";
                snprintf(rem_ws_dir, sizeof rem_ws_dir, "%s/remote-git-explorer", settings_dir);
                CHECK(mcode_mkdir_p(rem_ws_dir));
                CHECK(mcode_git_init_repo(rem_ws_dir, werr, sizeof werr));
                const char *g_main[] = { "git", "checkout", "-B", "main", NULL };
                const char *g_name[] = { "git", "config", "user.name", "Remote UI", NULL };
                const char *g_mail[] = { "git", "config", "user.email", "remote-ui@mcode.local", NULL };
                CHECK(run_git(rem_ws_dir, g_main));
                CHECK(run_git(rem_ws_dir, g_name));
                CHECK(run_git(rem_ws_dir, g_mail));
                CHECK(mcode_file_write(rem_ws_dir, "README.md", "# Remote Explorer\nLive over relay.\n", 35, werr, sizeof werr));
                CHECK(mcode_dir_create(rem_ws_dir, "src", werr, sizeof werr));
                CHECK(mcode_file_write(rem_ws_dir, "src/engine.c",
                                       "int compute(int x) {\n    return x + 1;\n}\n", 41, werr, sizeof werr));
                CHECK(mcode_git_commit_all(rem_ws_dir, "Initial remote repo", werr, sizeof werr));
                CHECK(mcode_file_write(rem_ws_dir, "src/engine.c",
                                       "int compute(int x) {\n    return x * 42;\n}\n", 42, werr, sizeof werr));
                CHECK(mcode_file_write(rem_ws_dir, "todo.txt", "ship remote git explorer\n", 25, werr, sizeof werr));

                CHECK(mcode_remote_add_project(h.mcode.remote, "win-pc", rem_ws_dir, "RemoteGitExplorer"));
                int rge_pi = -1;
                for (int i = 0; i < 120 && rge_pi < 0; ++i) {
                    step_frames(&h, 1);
                    for (int pi = 0; pi < h.mcode.store.project_count; ++pi) {
                        const mcode_project *pp = &h.mcode.store.projects[pi];
                        if (mcode_project_is_remote(pp) && strcmp(pp->name, "RemoteGitExplorer") == 0) {
                            rge_pi = pi;
                            break;
                        }
                    }
#ifdef _WIN32
                    Sleep(20);
#else
                    usleep(20000);
#endif
                }
                CHECK(rge_pi >= 0);
                if (rge_pi >= 0) {
                    char rge_rpid[MCODE_ID_MAX];
                    snprintf(rge_rpid, sizeof rge_rpid, "%s", h.mcode.store.projects[rge_pi].remote_project_id);
                    CHECK(mcode_remote_create_thread(h.mcode.remote, "win-pc", rge_rpid,
                                                     "Inspect Remote Changes", APP_AGENT_CLAUDE, "",
                                                     MCODE_PERM_ACCEPT_EDITS));
                    char rge_tid[MCODE_ID_MAX] = "";
                    for (int i = 0; i < 120 && !rge_tid[0]; ++i) {
                        step_frames(&h, 1);
                        for (int ti = 0; ti < h.mcode.store.thread_count; ++ti) {
                            const mcode_thread *tt = &h.mcode.store.threads[ti];
                            if (mcode_thread_is_remote(tt) && strcmp(tt->title, "Inspect Remote Changes") == 0) {
                                snprintf(rge_tid, sizeof rge_tid, "%s", tt->id);
                                break;
                            }
                        }
#ifdef _WIN32
                        Sleep(20);
#else
                        usleep(20000);
#endif
                    }
                    CHECK(rge_tid[0] != '\0');
                    if (rge_tid[0]) {
                        mcode_ui_select_thread(&h.mcode, rge_tid);
                        h.mcode.store.show_diff_panel = true;
                        h.mcode.store.changes_expanded = true;
                        h.mcode.store.files_expanded = true;

                        bool ws_loaded = false;
                        for (int i = 0; i < 150; ++i) {
                            step_frames(&h, 1);
                            if (h.mcode.git_remote_loaded && h.mcode.git_file_count >= 2 &&
                                h.mcode.file_tree.is_remote && h.mcode.file_tree.count >= 2) {
                                ws_loaded = true;
                                break;
                            }
#ifdef _WIN32
                            Sleep(20);
#else
                            usleep(20000);
#endif
                        }
                        CHECK(ws_loaded);
                        CHECK(mcode_file_tree_find_node(&h.mcode.file_tree, "README.md") >= 0);
                        CHECK(mcode_file_tree_find_node(&h.mcode.file_tree, "src") >= 0);

                        /* Verify Source Control commit box & Explorer header are rendered */
                        step_frames(&h, 3);
                        cui_rect r_cbtn = cui_get_rect(h.ui, cui_make_id(h.ui, "Commit###sc-primary-action"));
                        cui_rect r_exp = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-proj-hdr"));
                        CHECK(r_cbtn.w > 40.0f && r_cbtn.h >= 20.0f);
                        CHECK(r_exp.w > 40.0f && r_exp.h >= 16.0f);

                        /* Click remote "src" folder row -> triggers lazy fs.list_dir */
                        cui_rect r_src = file_tree_row_rect(&h, "src");
                        CHECK(r_src.w > 40.0f && r_src.h >= 16.0f);
                        if (r_src.w > 40.0f && r_src.h >= 16.0f) {
                            click_rect_center(&h, r_src);
                            bool sub_loaded = false;
                            for (int i = 0; i < 120; ++i) {
                                step_frames(&h, 1);
                                if (mcode_file_tree_find_node(&h.mcode.file_tree, "src/engine.c") >= 0) {
                                    sub_loaded = true;
                                    break;
                                }
#ifdef _WIN32
                                Sleep(20);
#else
                                usleep(20000);
#endif
                            }
                            CHECK(sub_loaded);
                        }

                        /* Capture Remote Git & File Explorer screenshots (Dark & Light) */
                        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                        step_frames(&h, 4);
                        save_screenshot(&h, "119_remote_git_explorer_dark.png");
                        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                        step_frames(&h, 4);
                        save_screenshot(&h, "120_remote_git_explorer_light.png");
                        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                        step_frames(&h, 2);

                        /* Click changed file src/engine.c -> opens remote MCODE_TAB_DIFF */
                        int eng_diff_i = -1;
                        for (int gi = 0; gi < h.mcode.git_file_count; ++gi) {
                            if (strcmp(h.mcode.git_files[gi].path, "src/engine.c") == 0) {
                                eng_diff_i = gi;
                                break;
                            }
                        }
                        CHECK(eng_diff_i >= 0);
                        if (eng_diff_i >= 0) {
                            cui_push_id(h.ui, "chg");
                            cui_push_id_int(h.ui, eng_diff_i);
                            cui_rect r_chg = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
                            cui_pop_id(h.ui);
                            cui_pop_id(h.ui);
                            CHECK(r_chg.w > 40.0f && r_chg.h >= 16.0f);
                            if (r_chg.w > 40.0f && r_chg.h >= 16.0f) {
                                click_rect_center(&h, r_chg);
                                bool diff_loaded = false;
                                for (int i = 0; i < 120; ++i) {
                                    step_frames(&h, 1);
                                    if (h.mcode.active_tab >= 0 &&
                                        h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_DIFF &&
                                        !h.mcode.tabs[h.mcode.active_tab].remote_loading &&
                                        h.mcode.tabs[h.mcode.active_tab].diff_old &&
                                        h.mcode.tabs[h.mcode.active_tab].diff_new) {
                                        diff_loaded = true;
                                        break;
                                    }
#ifdef _WIN32
                                    Sleep(20);
#else
                                    usleep(20000);
#endif
                                }
                                CHECK(diff_loaded);
                                if (diff_loaded) {
                                    const mcode_inspector_tab *dt = &h.mcode.tabs[h.mcode.active_tab];
                                    CHECK(strstr(dt->diff_old, "x + 1") != NULL);
                                    CHECK(strstr(dt->diff_new, "x * 42") != NULL);
                                    step_frames(&h, 4);
                                    save_screenshot(&h, "121_remote_diff_tab_dark.png");
                                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                                    step_frames(&h, 4);
                                    save_screenshot(&h, "122_remote_diff_tab_light.png");
                                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                    step_frames(&h, 2);
                                }
                            }
                        }

                        /* Click src/engine.c in remote tree -> open editable tab, edit, Cmd+S save */
                        cui_rect r_eng_tree = file_tree_row_rect(&h, "src/engine.c");
                        CHECK(r_eng_tree.w > 40.0f && r_eng_tree.h >= 16.0f);
                        if (r_eng_tree.w > 40.0f && r_eng_tree.h >= 16.0f) {
                            click_rect_center(&h, r_eng_tree);
                            bool file_loaded = false;
                            for (int i = 0; i < 120; ++i) {
                                step_frames(&h, 1);
                                if (h.mcode.active_tab >= 0 &&
                                    h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_FILE &&
                                    !h.mcode.tabs[h.mcode.active_tab].remote_loading &&
                                    h.mcode.tabs[h.mcode.active_tab].text) {
                                    file_loaded = true;
                                    break;
                                }
#ifdef _WIN32
                                Sleep(20);
#else
                                usleep(20000);
#endif
                            }
                            CHECK(file_loaded);
                            if (file_loaded) {
                                mcode_inspector_tab *ft = &h.mcode.tabs[h.mcode.active_tab];
                                CHECK(strstr(ft->text, "x * 42") != NULL);
                                snprintf(ft->text, ft->buf_cap,
                                         "int compute(int x) {\n    return x * 99;\n}\n");
                                ft->dirty = true;
                                step_frames(&h, 2);
                                uint64_t notify_seq_before = h.chrome.last_notify_seq;
                                press_key(&h, CUI_KEY_S, CUI_MOD_PRIMARY);
                                bool saved = false;
                                for (int i = 0; i < 120; ++i) {
                                    step_frames(&h, 1);
                                    if (!h.mcode.tabs[h.mcode.active_tab].remote_saving &&
                                        !h.mcode.tabs[h.mcode.active_tab].dirty) {
                                        saved = true;
                                        break;
                                    }
#ifdef _WIN32
                                    Sleep(20);
#else
                                    usleep(20000);
#endif
                                }
                                CHECK(saved);
                                CHECK(h.chrome.last_notify_seq == notify_seq_before);
                                char eng_path[MCODE_PATH_MAX];
                                snprintf(eng_path, sizeof eng_path, "%s/src/engine.c", rem_ws_dir);
                                FILE *ef = fopen(eng_path, "rb");
                                CHECK(ef != NULL);
                                if (ef) {
                                    char ebuf[256] = "";
                                    size_t en = fread(ebuf, 1, sizeof ebuf - 1, ef);
                                    fclose(ef);
                                    ebuf[en] = '\0';
                                    CHECK(strstr(ebuf, "x * 99") != NULL);
                                }
                            }
                        }

                        /* Right-click README.md in remote tree -> local-only OS actions must be hidden */
                        cui_rect r_readme = file_tree_row_rect(&h, "README.md");
                        CHECK(r_readme.w > 40.0f && r_readme.h >= 16.0f);
                        if (r_readme.w > 40.0f && r_readme.h >= 16.0f) {
                            right_click_point(&h, r_readme.x + r_readme.w * 0.5f,
                                              r_readme.y + r_readme.h * 0.5f);
                            step_frames(&h, 3);
                            CHECK(h.mcode.file_ctx_open);
                            cui_rect r_ren = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-rename"));
                            cui_rect r_del = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-delete"));
                            cui_rect r_cpy = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-copy-path"));
                            cui_rect r_rev = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-reveal"));
                            cui_rect r_ed  = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-editor"));
                            cui_rect r_ext = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-ext"));
                            CHECK(r_ren.w > 40.0f && r_del.w > 40.0f && r_cpy.w > 40.0f);
                            CHECK(r_rev.w == 0.0f && r_ed.w == 0.0f && r_ext.w == 0.0f);
                            press_key(&h, CUI_KEY_ESCAPE, 0);
                            step_frames(&h, 2);
                            CHECK(!h.mcode.file_ctx_open);
                        }

                        /* Verify Committing loading/disabled UI in sidebar & Commit Dialog (dark + light) */
                        snprintf(h.mcode.sidebar_commit_msg, sizeof h.mcode.sidebar_commit_msg,
                                 "Remote UI commit");
                        h.mcode.remote_commit_active = true;
                        h.mcode.remote_commit_from_dialog = false;
                        h.mcode.remote_commit_dialog_push = false;
                        h.mcode.remote_commit_waiting_status = false;
                        h.mcode.remote_commit_ws = h.mcode.git_remote;
                        snprintf(h.mcode.remote_commit_req, sizeof h.mcode.remote_commit_req,
                                 "req-committing-check");
                        step_frames(&h, 4);
                        CHECK(mcode_ui_is_remote_commit_running(&h.mcode, h.mcode.git_workdir));
                        CHECK(mcode_ui_is_git_op_running(&h.mcode, h.mcode.git_workdir));
                        r_cbtn = cui_get_rect(h.ui, cui_make_id(h.ui, "###sc-primary-action"));
                        CHECK(r_cbtn.w > 120.0f && r_cbtn.h >= 20.0f);
                        {
                            uint64_t seq_busy = h.chrome.last_notify_seq;
                            click_rect_center(&h, r_cbtn);
                            CHECK(h.chrome.last_notify_seq == seq_busy);
                            CHECK_STR(h.mcode.remote_commit_req, "req-committing-check");
                            cui_input_mouse_move(h.ui, 40.0f, 40.0f);
                            step_frames(&h, 4);
                            save_screenshot(&h, "132_remote_commit_loading_dark.png");
                            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                            step_frames(&h, 6);
                            save_screenshot(&h, "133_remote_commit_loading_light.png");
                            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                            step_frames(&h, 4);
                        }
                        mcode_app_action_commit(h.ui, &h.mcode);
                        snprintf(h.mcode.commit_msg, sizeof h.mcode.commit_msg, "Remote dialog commit");
                        h.mcode.remote_commit_from_dialog = true;
                        h.mcode.remote_commit_dialog_push = false;
                        step_frames(&h, 6);
                        {
                            cui_id cdlg_id = cui_make_id(h.ui, "Commit Changes") ^ 0xD1A106u;
                            cui_push_id_int(h.ui, (int)cdlg_id);
                            cui_rect r_committing = cui_get_rect(h.ui, cui_make_id(h.ui, "Committing..."));
                            cui_rect r_cpush = cui_get_rect(h.ui, cui_make_id(h.ui, "Commit & Push"));
                            cui_pop_id(h.ui);
                            CHECK(r_committing.w > 80.0f && r_committing.h >= 20.0f);
                            CHECK(r_cpush.w > 80.0f && r_cpush.h >= 20.0f);
                            uint64_t seq_busy = h.chrome.last_notify_seq;
                            click_rect_center(&h, r_committing);
                            click_rect_center(&h, r_cpush);
                            CHECK(h.chrome.last_notify_seq == seq_busy);
                            CHECK_STR(h.mcode.remote_commit_req, "req-committing-check");
                            cui_input_mouse_move(h.ui, 40.0f, 40.0f);
                            step_frames(&h, 4);
                            save_screenshot(&h, "134_remote_commit_dlg_loading_dark.png");
                            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                            step_frames(&h, 6);
                            save_screenshot(&h, "135_remote_commit_dlg_loading_light.png");
                            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                        }
                        h.mcode.git_dialog_open = false;
                        mcode_ui_clear_remote_commit(&h.mcode);
                        step_frames(&h, 3);

                        /* Commit all remote changes from the Source Control sidebar */
                        snprintf(h.mcode.sidebar_commit_msg, sizeof h.mcode.sidebar_commit_msg,
                                 "Remote UI commit");
                        step_frames(&h, 2);
                        r_cbtn = cui_get_rect(h.ui, cui_make_id(h.ui, "Commit###sc-primary-action"));
                        CHECK(r_cbtn.w > 40.0f && r_cbtn.h >= 20.0f);
                        if (r_cbtn.w > 40.0f && r_cbtn.h >= 20.0f) {
                            click_rect_center(&h, r_cbtn);
                            CHECK(h.mcode.remote_commit_active);
                            CHECK(h.mcode.remote_commit_req[0] != '\0');
                            CHECK(mcode_ui_is_remote_commit_running(&h.mcode, h.mcode.git_workdir));
                            bool committed = false;
                            for (int i = 0; i < 150; ++i) {
                                step_frames(&h, 1);
                                if (h.mcode.git_file_count == 0 &&
                                    h.mcode.sidebar_commit_msg[0] == '\0' &&
                                    !h.mcode.remote_commit_active) {
                                    committed = true;
                                    break;
                                }
#ifdef _WIN32
                                Sleep(20);
#else
                                usleep(20000);
#endif
                            }
                            CHECK(committed);
                            CHECK(!h.mcode.remote_commit_active);
                            CHECK(!mcode_ui_is_remote_commit_running(&h.mcode, h.mcode.git_workdir));
                        }

                        /* Git Tools (History tab) on remote repo -> click latest commit -> MCODE_TAB_COMMIT */
                        mcode_ui_open_git_tools(&h.mcode, h.ui, 2);
                        bool gt_loaded = false;
                        for (int i = 0; i < 120; ++i) {
                            step_frames(&h, 1);
                            if (!h.mcode.git_tools_loading && h.mcode.git_commit_count >= 2) {
                                gt_loaded = true;
                                break;
                            }
#ifdef _WIN32
                            Sleep(20);
#else
                            usleep(20000);
#endif
                        }
                        CHECK(gt_loaded);
                        if (gt_loaded) {
                            CHECK(strstr(h.mcode.git_commits[0].subject, "Remote UI commit") != NULL);
                            step_frames(&h, 2);
                            cui_id gt_dlg_id = cui_make_id(h.ui, "Git Repository Tools") ^ 0xD1A106u;
                            cui_push_id_int(h.ui, (int)gt_dlg_id);
                            cui_push_id_int(h.ui, 0);
                            cui_rect r_cm = cui_get_rect(h.ui, cui_make_id(h.ui, "gt-commit-row"));
                            cui_pop_id(h.ui);
                            cui_pop_id(h.ui);
                            CHECK(r_cm.w > 80.0f && r_cm.h >= 24.0f);
                            if (r_cm.w > 80.0f && r_cm.h >= 24.0f) {
                                click_rect_center(&h, r_cm);
                                bool patch_loaded = false;
                                for (int i = 0; i < 120; ++i) {
                                    step_frames(&h, 1);
                                    if (h.mcode.active_tab >= 0 &&
                                        h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_COMMIT &&
                                        !h.mcode.tabs[h.mcode.active_tab].remote_loading &&
                                        h.mcode.tabs[h.mcode.active_tab].text) {
                                        patch_loaded = true;
                                        break;
                                    }
#ifdef _WIN32
                                    Sleep(20);
#else
                                    usleep(20000);
#endif
                                }
                                CHECK(patch_loaded);
                                if (patch_loaded) {
                                    CHECK(strstr(h.mcode.tabs[h.mcode.active_tab].text,
                                                 "Remote UI commit") != NULL);
                                }
                            }
                        }
                        h.mcode.git_tools_open = false;
                        step_frames(&h, 2);

                        /* Commit Changes dialog on remote repo -> sets loading/disabled then completes */
                        CHECK(mcode_file_write(rem_ws_dir, "dialog_change.txt", "from dialog\n", 12, werr, sizeof werr));
                        mcode_ui_refresh_workspace_git(&h.mcode);
                        {
                            bool dlg_dirty = false;
                            for (int i = 0; i < 120; ++i) {
                                step_frames(&h, 1);
                                if (!h.mcode.git_remote_loading && h.mcode.git_file_count >= 1) {
                                    dlg_dirty = true;
                                    break;
                                }
#ifdef _WIN32
                                Sleep(20);
#else
                                usleep(20000);
#endif
                            }
                            CHECK(dlg_dirty);
                            if (dlg_dirty) {
                                mcode_app_action_commit(h.ui, &h.mcode);
                                snprintf(h.mcode.commit_msg, sizeof h.mcode.commit_msg, "Remote dialog commit");
                                step_frames(&h, 3);
                                cui_id cdlg_id = cui_make_id(h.ui, "Commit Changes") ^ 0xD1A106u;
                                cui_push_id_int(h.ui, (int)cdlg_id);
                                cui_rect r_dlg_commit = cui_get_rect(h.ui, cui_make_id(h.ui, "Commit"));
                                cui_pop_id(h.ui);
                                CHECK(r_dlg_commit.w > 40.0f && r_dlg_commit.h >= 20.0f);
                                if (r_dlg_commit.w > 40.0f && r_dlg_commit.h >= 20.0f) {
                                    click_rect_center(&h, r_dlg_commit);
                                    CHECK(h.mcode.remote_commit_active);
                                    CHECK(h.mcode.remote_commit_from_dialog);
                                    CHECK(!h.mcode.remote_commit_dialog_push);
                                    bool dlg_done = false;
                                    for (int i = 0; i < 150; ++i) {
                                        step_frames(&h, 1);
                                        if (!h.mcode.git_dialog_open &&
                                            h.mcode.commit_msg[0] == '\0' &&
                                            h.mcode.git_file_count == 0 &&
                                            !h.mcode.remote_commit_active) {
                                            dlg_done = true;
                                            break;
                                        }
#ifdef _WIN32
                                        Sleep(20);
#else
                                        usleep(20000);
#endif
                                    }
                                    CHECK(dlg_done);
                                    CHECK(!h.mcode.remote_commit_active);
                                }
                            }
                        }

                        /* Quick Open on remote repo */
                        mcode_ui_open_quick_open(&h.mcode, h.ui);
                        bool qo_loaded = false;
                        for (int i = 0; i < 120; ++i) {
                            step_frames(&h, 1);
                            if (!h.mcode.cached_project_files_loading &&
                                h.mcode.cached_project_file_count >= 3) {
                                qo_loaded = true;
                                break;
                            }
#ifdef _WIN32
                            Sleep(20);
#else
                            usleep(20000);
#endif
                        }
                        CHECK(qo_loaded);
                        press_key(&h, CUI_KEY_ESCAPE, 0);
                        step_frames(&h, 2);
                        CHECK(!h.mcode.quick_open_open);

                        /* Project Search on remote repo */
                        mcode_ui_open_project_search(&h.mcode, h.ui);
                        snprintf(h.mcode.project_search_query, sizeof h.mcode.project_search_query,
                                 "compute");
                        step_frames(&h, 2);
                        press_key(&h, CUI_KEY_ENTER, 0);
                        bool ps_loaded = false;
                        for (int i = 0; i < 120; ++i) {
                            step_frames(&h, 1);
                            if (!h.mcode.project_search_loading &&
                                h.mcode.project_search_hit_count >= 1) {
                                ps_loaded = true;
                                break;
                            }
#ifdef _WIN32
                            Sleep(20);
#else
                            usleep(20000);
#endif
                        }
                        CHECK(ps_loaded);
                        if (ps_loaded) {
                            CHECK_STR(h.mcode.project_search_hits[0].rel_path, "src/engine.c");
                        }
                        press_key(&h, CUI_KEY_ESCAPE, 0);
                        step_frames(&h, 2);
                        CHECK(!h.mcode.project_search_open);

                        /* Remote Integrated Terminal: open via Cmd/Ctrl+J, type via keyboard,
                         * verify remote PTY output, multi-tab shift safety, quick-cmd routing,
                         * dark/light screenshots, disconnect & legacy fallback. */
                        {
                            mcode_ui_destroy_all_terminals(&h.mcode);
                            h.mcode.store.show_terminal_panel = false;
                            step_frames(&h, 2);

                            press_key(&h, CUI_KEY_J, CUI_MOD_PRIMARY);
                            bool rterm_ready = false;
                            for (int i = 0; i < 150; ++i) {
                                step_frames(&h, 1);
                                if (h.mcode.active_term >= 0 &&
                                    h.mcode.active_term < h.mcode.term_count &&
                                    h.mcode.terms[h.mcode.active_term].is_remote &&
                                    h.mcode.terms[h.mcode.active_term].remote_ready) {
                                    rterm_ready = true;
                                    break;
                                }
#ifdef _WIN32
                                Sleep(20);
#else
                                usleep(20000);
#endif
                            }
                            CHECK(h.mcode.store.show_terminal_panel);
                            CHECK(rterm_ready);
                            if (rterm_ready) {
                                mcode_term_tab *rt0 = &h.mcode.terms[h.mcode.active_term];
                                CHECK(rt0->remote_term_id[0] != '\0');
                                CHECK(mcode_ui_terminal_is_focused(&h.mcode, h.ui));

                                /* Type a real command into the focused remote terminal widget.
                                 * Split/escape the marker inside the input so the literal marker
                                 * only appears once the shell executes it (immune to line-wrapping). */
#ifdef _WIN32
                                wait_win_term_prompt(&h);
                                bool win_ps = mcode_default_terminal_shell(NULL, 0);
                                type_text(&h, win_ps ? "echo ('MCODE_UI_'+'REM_TERM_77')"
                                                     : "echo MCODE_UI_^REM_TERM_77");
#else
                                type_text(&h, "echo MCODE_UI_\"\"REM_TERM_77");
#endif
                                press_key(&h, CUI_KEY_ENTER, 0);
                                bool saw_out = false;
                                for (int i = 0; i < 250 && !saw_out; ++i) {
                                    step_frames(&h, 1);
                                    cui_vterm_session *ts = mcode_ui_active_terminal(&h.mcode);
                                    char *scr = ts ? cui_vterm_copy_screen(ts) : NULL;
                                    if (scr && strstr(scr, "MCODE_UI_REM_TERM_77") != NULL) {
                                        saw_out = true;
                                    }
                                    free(scr);
#ifdef _WIN32
                                    Sleep(20);
#else
                                    usleep(20000);
#endif
                                }
                                CHECK(saw_out);

                                /* Dark & light screenshots of active remote terminal */
                                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                step_frames(&h, 3);
                                save_screenshot(&h, "123_remote_terminal_dark.png");
                                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                                step_frames(&h, 3);
                                save_screenshot(&h, "124_remote_terminal_light.png");
                                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                step_frames(&h, 2);

                                /* Terminal Find inside remote terminal (Cmd/Ctrl+F -> Escape) */
                                press_key(&h, CUI_KEY_F, CUI_MOD_PRIMARY);
                                step_frames(&h, 2);
                                CHECK(h.mcode.term_search_open);
                                type_text(&h, "MCODE_UI_REM_TERM_77");
                                step_frames(&h, 2);
                                cui_vterm_session *ts_f = mcode_ui_active_terminal(&h.mcode);
                                CHECK(ts_f && cui_vterm_search_count(ts_f) >= 1);
                                press_key(&h, CUI_KEY_ESCAPE, 0);
                                step_frames(&h, 2);
                                CHECK(!h.mcode.term_search_open);

                                /* Multi-tab remote terminal + close tab 0 to verify memmove callback safety */
                                mcode_thread *sel_rt = mcode_store_selected_thread(&h.mcode.store);
                                CHECK(sel_rt != NULL);
                                if (sel_rt) {
                                    int before_tc = h.mcode.term_count;
                                    CHECK(mcode_ui_add_terminal_tab(&h.mcode, rem_ws_dir, sel_rt->project_id));
                                    CHECK(h.mcode.term_count == before_tc + 1);
                                    bool tab2_ready = false;
                                    for (int i = 0; i < 150; ++i) {
                                        step_frames(&h, 1);
                                        if (h.mcode.active_term >= 0 &&
                                            h.mcode.terms[h.mcode.active_term].is_remote &&
                                            h.mcode.terms[h.mcode.active_term].remote_ready) {
                                            tab2_ready = true;
                                            break;
                                        }
#ifdef _WIN32
                                        Sleep(20);
#else
                                        usleep(20000);
#endif
                                    }
                                    CHECK(tab2_ready);

                                    /* Close tab 0 so tab 1 shifts down to index 0, then type into shifted tab */
                                    mcode_ui_close_terminal_tab(&h.mcode, 0);
                                    step_frames(&h, 2);
                                    CHECK(h.mcode.term_count == 1 && h.mcode.active_term == 0);
                                    CHECK(h.mcode.terms[0].is_remote && h.mcode.terms[0].remote_ready);

#ifdef _WIN32
                                    wait_win_term_prompt(&h);
                                    type_text(&h, win_ps ? "echo ('SHIFTED_'+'REMOTE_OK_88')"
                                                         : "echo SHIFTED_^REMOTE_OK_88");
#else
                                    type_text(&h, "echo SHIFTED_\"\"REMOTE_OK_88");
#endif
                                    press_key(&h, CUI_KEY_ENTER, 0);
                                    bool saw_shifted = false;
                                    for (int i = 0; i < 250 && !saw_shifted; ++i) {
                                        step_frames(&h, 1);
                                        cui_vterm_session *ts2 = mcode_ui_active_terminal(&h.mcode);
                                        char *scr2 = ts2 ? cui_vterm_copy_screen(ts2) : NULL;
                                        if (scr2 && strstr(scr2, "SHIFTED_REMOTE_OK_88") != NULL) {
                                            saw_shifted = true;
                                        }
                                        free(scr2);
#ifdef _WIN32
                                        Sleep(20);
#else
                                        usleep(20000);
#endif
                                    }
                                    CHECK(saw_shifted);

                                    /* Quick action command routes to remote tab when cwd matches remote project */
#ifdef _WIN32
                                    mcode_ui_run_terminal_cmd(
                                        &h.mcode, h.ui,
                                        win_ps ? "echo ('QUICK_'+'REM_99')"
                                               : "echo QUICK_^REM_99",
                                        rem_ws_dir);
#else
                                    mcode_ui_run_terminal_cmd(&h.mcode, h.ui, "echo QUICK_\"\"REM_99", rem_ws_dir);
#endif
                                    bool saw_quick = false;
                                    for (int i = 0; i < 250 && !saw_quick; ++i) {
                                        step_frames(&h, 1);
                                        cui_vterm_session *ts3 = mcode_ui_active_terminal(&h.mcode);
                                        char *scr3 = ts3 ? cui_vterm_copy_screen(ts3) : NULL;
                                        if (scr3 && strstr(scr3, "QUICK_REM_99") != NULL) {
                                            saw_quick = true;
                                        }
                                        free(scr3);
#ifdef _WIN32
                                        Sleep(20);
#else
                                        usleep(20000);
#endif
                                    }
                                    CHECK(saw_quick);

                                    /* Local utility command (cwd = home) must NOT hijack remote project */
                                    mcode_ui_run_terminal_cmd(&h.mcode, h.ui, "echo LOCAL_UTIL_OK", mcode_home_dir());
                                    CHECK(h.mcode.active_term >= 0 && !h.mcode.terms[h.mcode.active_term].is_remote);
                                    step_frames(&h, 2);
                                }

                                /* Disconnect state preserves tab screen and marks it disconnected */
                                mcode_remote_worker *w_term = (mcode_remote_worker *)mcode_remote_find_worker(
                                    h.mcode.remote, "win-pc");
                                CHECK(w_term != NULL);
                                if (w_term) {
                                    /* Switch back to the remote terminal tab */
                                    mcode_ui_ensure_terminal_for(&h.mcode, h.mcode.terms[0].project_id,
                                                                 h.mcode.terms[0].cwd, true);
                                    step_frames(&h, 1);
                                    w_term->online = false;
                                    mcode_ui_sync_remote_terminals(&h.mcode);
                                    step_frames(&h, 2);
                                    CHECK(h.mcode.terms[0].is_remote &&
                                          h.mcode.terms[0].remote_exited &&
                                          h.mcode.terms[0].remote_error[0] != '\0');
                                    w_term->online = true;

                                    /* Legacy worker without supports_terminal_rpc renders placeholder cleanly */
                                    mcode_ui_destroy_all_terminals(&h.mcode);
                                    h.mcode.store.show_terminal_panel = true;
                                    w_term->supports_terminal_rpc = false;
                                    step_frames(&h, 3);
                                    cui_rect r_tph = cui_get_rect(
                                        h.ui, cui_make_id(h.ui, "remote-term-placeholder"));
                                    CHECK(r_tph.w > 100.0f && r_tph.h > 80.0f);
                                    CHECK(h.mcode.term_count == 0);
                                    w_term->supports_terminal_rpc = true;
                                }
                            }
                            mcode_ui_destroy_all_terminals(&h.mcode);
                            h.mcode.store.show_terminal_panel = false;
                            step_frames(&h, 2);
                        }

                        /* Legacy worker fallback: supports_workspace_rpc = false renders update notice cleanly */
                        mcode_remote_worker *w_leg = (mcode_remote_worker *)mcode_remote_find_worker(
                            h.mcode.remote, "win-pc");
                        CHECK(w_leg != NULL);
                        if (w_leg) {
                            w_leg->supports_workspace_rpc = false;
                            step_frames(&h, 3);
                            cui_rect r_ph = cui_get_rect(
                                h.ui, cui_make_id(h.ui, "remote-ws-placeholder"));
                            CHECK(r_ph.w > 100.0f && r_ph.h > 100.0f);
                            CHECK(!h.mcode.git_remote_loaded && h.mcode.file_tree.count == 0);
                            w_leg->supports_workspace_rpc = true;
                            step_frames(&h, 2);
                        }

                        /* 4. Remote Images UI flow: chat markdown file:// & inline images, lightbox, and file tab */
                        {
                            char assets_dir[MCODE_PATH_MAX], repo_png[MCODE_PATH_MAX];
                            char scratch_dir[MCODE_PATH_MAX], dark_shot[MCODE_PATH_MAX], bloat_shot[MCODE_PATH_MAX];
                            snprintf(assets_dir, sizeof assets_dir, "%s/assets", rem_ws_dir);
                            snprintf(scratch_dir, sizeof scratch_dir, "%s/remote-brain-scratch", settings_dir);
                            CHECK(mcode_mkdir_p(assets_dir) && mcode_mkdir_p(scratch_dir));
                            snprintf(repo_png, sizeof repo_png, "%s/preview.png", assets_dir);
                            snprintf(dark_shot, sizeof dark_shot, "%s/dark.png", scratch_dir);
                            snprintf(bloat_shot, sizeof bloat_shot, "%s/selected_bloat.png", scratch_dir);
                            write_test_png(repo_png, 38, 108, 224, 240, 246, 255);
                            CHECK(mcode_git_commit_all(rem_ws_dir, "Add preview image", werr, sizeof werr));
                            write_test_png(repo_png, 22, 178, 112, 255, 214, 68);
                            write_test_png(dark_shot, 28, 34, 52, 110, 152, 245);
                            write_test_png(bloat_shot, 195, 72, 116, 255, 220, 115);

                            while (h.mcode.tab_count > 0) mcode_ui_close_inspector_tab(&h.mcode, h.mcode.tab_count - 1);
                            mcode_ui_refresh_workspace_git(&h.mcode);
                            mcode_thread *rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                            CHECK(rth && mcode_thread_is_remote(rth));
                            if (rth) {
                                char md[MCODE_PATH_MAX * 3];
                                snprintf(md, sizeof md,
                                         "Remote screenshots:\n\n"
                                         "- Dark: [dark.png](file://%s%s)\n"
                                         "- Selected: [selected_bloat.png](file://%s%s)\n\n"
                                         "![Preview](assets/preview.png)\n",
                                         dark_shot[0] == '/' ? "" : "/", dark_shot,
                                         bloat_shot[0] == '/' ? "" : "/", bloat_shot);
                                mcode_turn *rt0 = mcode_thread_add_turn(rth, "Capture screenshots");
                                if (rt0) {
                                    CHECK(mcode_image_list_add(&rt0->prompt_images, dark_shot));
                                    mcode_block *tb = mcode_turn_add_block(rt0, MCODE_BLOCK_TEXT);
                                    if (tb) mcode_str_set(&tb->text, md);
                                    mcode_block *ib = mcode_turn_add_block(rt0, MCODE_BLOCK_IMAGE);
                                    if (ib) snprintf(ib->image_path, sizeof ib->image_path, "%s", bloat_shot);
                                }
                                rth->scroll_to_bottom_frames = 3;

                                cui_rect r_in = {0}, r_ref0 = {0}, r_ref1 = {0}, r_blk = {0};
                                bool ready = false;
                                for (int i = 0; i < 200 && !ready; ++i) {
                                    step_frames(&h, 1);
                                    cui_push_id(h.ui, "thread-transcript");
                                    cui_push_id(h.ui, rth->id);
                                    cui_push_id_int(h.ui, 0);
                                    r_in   = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0-img-0"));
                                    r_ref0 = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0-refimg-0"));
                                    r_ref1 = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0-refimg-1"));
                                    r_blk  = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-1"));
                                    cui_pop_id(h.ui); cui_pop_id(h.ui); cui_pop_id(h.ui);
                                    if (r_in.w > 40 && r_ref0.w > 40 && r_ref1.w > 40 && r_blk.w > 40) ready = true;
                                    else {
#ifdef _WIN32
                                        Sleep(20);
#else
                                        usleep(20000);
#endif
                                    }
                                }
                                CHECK(ready);
                                if (ready) {
                                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                    step_frames(&h, 4);
                                    save_screenshot(&h, "125_remote_chat_images_dark.png");
                                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                                    step_frames(&h, 4);
                                    save_screenshot(&h, "126_remote_chat_images_light.png");
                                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                    step_frames(&h, 2);

                                    /* Right-click remote card -> remote-safe menu (Copy Path, no local OS actions) */
                                    cui_push_id(h.ui, "thread-transcript");
                                    cui_push_id(h.ui, rth->id);
                                    cui_push_id_int(h.ui, 0);
                                    r_ref0 = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0-refimg-0"));
                                    cui_pop_id(h.ui); cui_pop_id(h.ui); cui_pop_id(h.ui);
                                    right_click_point(&h, r_ref0.x + r_ref0.w * 0.5f, r_ref0.y + r_ref0.h * 0.5f);
                                    step_frames(&h, 3);
                                    CHECK(h.mcode.file_ctx_open &&
                                          cui_get_rect(h.ui, cui_make_id(h.ui, "chat-copy-path")).w > 40.0f &&
                                          cui_get_rect(h.ui, cui_make_id(h.ui, "chat-reveal")).w == 0.0f);
                                    press_key(&h, CUI_KEY_ESCAPE, 0);
                                    step_frames(&h, 2);

                                    /* Click thumbnail -> opens lightbox */
                                    click_rect_center(&h, r_ref0);
                                    step_frames(&h, 4);
                                    CHECK(h.mcode.image_lightbox_open);
                                    save_screenshot(&h, "127_remote_image_lightbox_dark.png");
                                    press_key(&h, CUI_KEY_ESCAPE, 0);
                                    step_frames(&h, 2);
                                    CHECK(!h.mcode.image_lightbox_open);

                                    /* Async remote lightbox resolves uncached image */
                                    char extra_shot[MCODE_PATH_MAX];
                                    snprintf(extra_shot, sizeof extra_shot, "%s/extra.png", scratch_dir);
                                    write_test_png(extra_shot, 120, 82, 215, 235, 240, 255);
                                    mcode_remote_ws_ref lws = { .worker_id = "win-pc" };
                                    snprintf(lws.project_id, sizeof lws.project_id, "%s", rge_rpid);
                                    mcode_ui_open_remote_image_lightbox(&h.mcode, &lws, extra_shot, "extra.png");
                                    bool lb_ok = false;
                                    for (int i = 0; i < 120 && !lb_ok; ++i) {
                                        step_frames(&h, 1);
                                        if (h.mcode.image_lightbox_open && h.mcode.image_lightbox_path[0]) lb_ok = true;
                                        else {
#ifdef _WIN32
                                            Sleep(20);
#else
                                            usleep(20000);
#endif
                                        }
                                    }
                                    CHECK(lb_ok);
                                    press_key(&h, CUI_KEY_ESCAPE, 0);
                                    step_frames(&h, 2);
                                }
                            }

                            /* Open remote image in File Explorer tab -> renders cui_image_viewer */
                            mcode_ui_open_file_at_line(&h.mcode, h.ui, h.mcode.git_workdir, "assets/preview.png", 0);
                            bool tab_ok = false;
                            for (int i = 0; i < 150 && !tab_ok; ++i) {
                                step_frames(&h, 1);
                                if (h.mcode.active_tab >= 0 &&
                                    h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_FILE &&
                                    !h.mcode.tabs[h.mcode.active_tab].remote_loading &&
                                    h.mcode.tabs[h.mcode.active_tab].img_path[0]) tab_ok = true;
                                else {
#ifdef _WIN32
                                    Sleep(20);
#else
                                    usleep(20000);
#endif
                                }
                            }
                            CHECK(tab_ok);
                            if (tab_ok) {
                                save_screenshot(&h, "128_remote_file_image_dark.png");
                                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                                step_frames(&h, 4);
                                save_screenshot(&h, "129_remote_file_image_light.png");
                                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                step_frames(&h, 2);
                            }

                            /* Remote Git Visual Image Diff (Before HEAD blue vs After working tree green) */
                            int png_di = -1;
                            for (int i = 0; i < 150 && png_di < 0; ++i) {
                                step_frames(&h, 1);
                                for (int gi = 0; gi < h.mcode.git_file_count; ++gi)
                                    if (strcmp(h.mcode.git_files[gi].path, "assets/preview.png") == 0) { png_di = gi; break; }
                                if (png_di < 0) {
#ifdef _WIN32
                                    Sleep(20);
#else
                                    usleep(20000);
#endif
                                }
                            }
                            CHECK(png_di >= 0);
                            if (png_di >= 0) {
                                mcode_ui_open_diff_file(&h.mcode, png_di);
                                bool diff_ok = false;
                                for (int i = 0; i < 150 && !diff_ok; ++i) {
                                    step_frames(&h, 1);
                                    if (h.mcode.active_tab >= 0 &&
                                        h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_DIFF &&
                                        h.mcode.tabs[h.mcode.active_tab].img_old_path[0] &&
                                        h.mcode.tabs[h.mcode.active_tab].img_path[0]) diff_ok = true;
                                    else {
#ifdef _WIN32
                                        Sleep(20);
#else
                                        usleep(20000);
#endif
                                    }
                                }
                                CHECK(diff_ok);
                                if (diff_ok) {
                                    save_screenshot(&h, "130_remote_image_diff_dark.png");
                                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                                    step_frames(&h, 4);
                                    save_screenshot(&h, "131_remote_image_diff_light.png");
                                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                    step_frames(&h, 2);
                                }
                            }

#ifndef _WIN32
                            /* 5. Remote prompt images UI flow: image-only & text+image submission via composer */
                            {
                                while (h.mcode.tab_count > 0) {
                                    mcode_ui_close_inspector_tab(&h.mcode, h.mcode.tab_count - 1);
                                }
                                h.mcode.store.show_diff_panel = false;
                                mcode_ui_select_thread(&h.mcode, rge_tid);
                                /* Let any prior test toasts expire so cmp-img-send is unobstructed
                                 * and we can assert zero warning toasts are shown on remote image send. */
                                cui_input_mouse_move(h.ui, 10.0f, 10.0f);
                                for (int ti = 0; ti < 10; ++ti) {
                                    cui_begin_frame(h.ui, 1.0f);
                                    app_chrome_begin_frame(&h.chrome, h.ui);
                                    mcode_app_frame(&h.mcode, h.ui);
                                    app_chrome_end_frame(&h.chrome, h.ui);
                                    cui_end_frame(h.ui);
                                }
                                step_frames(&h, 3);

                                mcode_thread *rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                CHECK(rth != NULL && mcode_thread_is_remote(rth));
                                if (rth) {
                                    char client_shot[MCODE_PATH_MAX];
                                    snprintf(client_shot, sizeof client_shot, "%s/client_upload_shot.png", scratch_dir);
                                    write_test_png(client_shot, 42, 134, 218, 255, 224, 96);

                                    /* Attach local image and send image-only prompt via cmp-img-send */
                                    uint64_t notify_before = h.chrome.last_notify_seq;
                                    bool was_img = false;
                                    CHECK(mcode_ui_attach_composer_path(&h.mcode, h.ui, rth, client_shot, &was_img));
                                    CHECK(was_img && rth->composer_images.count == 1);
                                    step_frames(&h, 4);
                                    cui_rect send_r = cui_get_rect(h.ui, cui_make_id(h.ui, "cmp-img-send"));
                                    CHECK(send_r.w >= 30.0f && send_r.h >= 30.0f);
                                    click_rect_center(&h, send_r);
                                    step_frames(&h, 2);

                                    rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                    CHECK(rth != NULL && rth->composer_images.count == 0);
                                    CHECK(h.chrome.last_notify_seq == notify_before);
                                    bool turn0_done = false;
                                    for (int i = 0; i < 200 && !turn0_done; ++i) {
                                        step_frames(&h, 1);
                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                        if (rth && rth->turn_count == 1 && !rth->remote_running &&
                                            rth->turns[0].prompt_images.count == 1 &&
                                            strstr(rth->turns[0].prompt_images.items[0], "client_upload_shot") != NULL) {
                                            turn0_done = true;
                                        } else {
                                            usleep(20000);
                                        }
                                    }
                                    CHECK(turn0_done);

                                    /* Now send text + attached local image via Enter key */
                                    rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                    if (rth) {
                                        uint64_t notify_before2 = h.chrome.last_notify_seq;
                                        CHECK(mcode_ui_attach_composer_path(&h.mcode, h.ui, rth, dark_shot, &was_img));
                                        focus_composer_and_type(&h, rth, "Check this remote screenshot");
                                        press_key(&h, CUI_KEY_ENTER, 0);
                                        step_frames(&h, 2);
                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                        CHECK(rth != NULL && rth->composer_images.count == 0 &&
                                              mcode_str_cstr(&rth->composer_draft)[0] == '\0');
                                        CHECK(h.chrome.last_notify_seq == notify_before2);
                                        bool turn1_done = false;
                                        for (int i = 0; i < 200 && !turn1_done; ++i) {
                                            step_frames(&h, 1);
                                            rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                            if (rth && rth->turn_count == 2 && !rth->remote_running &&
                                                rth->turns[1].prompt_images.count == 1) {
                                                turn1_done = true;
                                            } else {
                                                usleep(20000);
                                            }
                                        }
                                        CHECK(turn1_done);

                                        /* Wait for uploaded prompt image thumbnails to load back via fs.read_image */
                                        bool thumbs_ready = false;
                                        for (int i = 0; i < 200 && !thumbs_ready; ++i) {
                                            step_frames(&h, 1);
                                            rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                            if (!rth) break;
                                            cui_push_id(h.ui, "thread-transcript");
                                            cui_push_id(h.ui, rth->id);
                                            cui_push_id_int(h.ui, 1);
                                            cui_push_id(h.ui, rth->id);
                                            cui_push_id(h.ui, "user-msg");
                                            cui_rect uimg = cui_get_rect(h.ui, cui_make_id(h.ui, "uimg-0"));
                                            cui_pop_id(h.ui); cui_pop_id(h.ui);
                                            cui_pop_id(h.ui); cui_pop_id(h.ui); cui_pop_id(h.ui);
                                            if (uimg.w > 40.0f && uimg.h > 40.0f) thumbs_ready = true;
                                            else usleep(20000);
                                        }
                                        CHECK(thumbs_ready);
                                        if (thumbs_ready) {
                                            cui_input_mouse_move(h.ui, 10.0f, 10.0f);
                                            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                            step_frames(&h, 4);
                                            save_screenshot(&h, "140_remote_prompt_images_dark.png");
                                            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                                            step_frames(&h, 4);
                                            save_screenshot(&h, "141_remote_prompt_images_light.png");
                                            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                            step_frames(&h, 2);
                                        }

                                        /* Outdated worker without supports_prompt_image_rpc preserves composer images
                                         * and shows an actionable update-needed toast. */
                                        mcode_remote_worker *w_old = (mcode_remote_worker *)mcode_remote_find_worker(
                                            h.mcode.remote, "win-pc");
                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                        if (w_old && rth) {
                                            uint64_t notify_old = h.chrome.last_notify_seq;
                                            w_old->supports_prompt_image_rpc = false;
                                            CHECK(mcode_ui_attach_composer_path(&h.mcode, h.ui, rth, client_shot, NULL));
                                            step_frames(&h, 3);
                                            cui_rect osend = cui_get_rect(h.ui, cui_make_id(h.ui, "cmp-img-send"));
                                            CHECK(osend.w >= 30.0f);
                                            click_rect_center(&h, osend);
                                            step_frames(&h, 3);
                                            rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                            CHECK(rth != NULL && rth->composer_images.count == 1 && !rth->remote_running);
                                            CHECK(h.chrome.last_notify_seq > notify_old &&
                                                  strstr(h.chrome.last_notify_message, "update") != NULL);
                                            mcode_image_list_clear(&rth->composer_images);
                                            w_old->supports_prompt_image_rpc = true;
                                            step_frames(&h, 2);
                                        }

                                        /* Interactive keyboard send on an existing remote thread & a new remote draft:
                                         * verify sent messages (and live steers) render immediately before the worker responds. */
                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                        if (rth) {
                                            mcode_ui_select_thread(&h.mcode, rge_tid);
                                            step_frames(&h, 3);
                                            rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                            int before_turns = rth ? rth->turn_count : 0;

                                            FILE *hf = fopen(mock_rem_hold, "wb");
                                            if (hf) { fputs("hold", hf); fclose(hf); }

                                            mcode_ui_focus_composer(&h.mcode, h.ui);
                                            step_frames(&h, 1);
                                            type_text(&h, "Immediate optimistic remote prompt");
                                            step_frames(&h, 1);
                                            /* Check right after Enter keydown frame, before a second frame polls loopback */
                                            cui_input_key(h.ui, CUI_KEY_ENTER, true, 0);
                                            step_frame(&h);

                                            /* Immediately after Enter (zero sleeps): optimistic turn is already present */
                                            rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                            CHECK(rth != NULL && rth->turn_count == before_turns + 1);
                                            if (rth && rth->turn_count == before_turns + 1) {
                                                CHECK(rth->turns[before_turns].optimistic);
                                                CHECK(rth->turns[before_turns].running);
                                                CHECK(rth->remote_running);
                                                CHECK_STR(mcode_str_cstr(&rth->turns[before_turns].prompt),
                                                          "Immediate optimistic remote prompt");
                                                CHECK(mcode_str_cstr(&rth->composer_draft)[0] == '\0');
                                            }
                                            cui_input_key(h.ui, CUI_KEY_ENTER, false, 0);
                                            step_frame(&h);

                                            /* Next frame renders the new user message bubble and live status pill */
                                            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                            step_frames(&h, 2);
                                            cui_push_id(h.ui, "thread-transcript");
                                            cui_push_id(h.ui, rge_tid);
                                            cui_push_id_int(h.ui, before_turns);
                                            cui_rect opt_turn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "turn-box"));
                                            cui_pop_id(h.ui);
                                            cui_pop_id(h.ui);
                                            cui_pop_id(h.ui);
                                            CHECK(opt_turn_r.w > 120.0f && opt_turn_r.h > 20.0f);
                                            save_screenshot(&h, "142_remote_optimistic_send_dark.png");

                                            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                                            step_frames(&h, 2);
                                            save_screenshot(&h, "143_remote_optimistic_send_light.png");
                                            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                            step_frames(&h, 1);

                                            /* Wait for worker confirmation while turn stays running, then test immediate steer */
                                            bool confirmed_running = false;
                                            for (int i = 0; i < 120; ++i) {
                                                step_frames(&h, 1);
                                                rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                if (rth && rth->turn_count == before_turns + 1 &&
                                                    !rth->turns[before_turns].optimistic && rth->remote_running) {
                                                    confirmed_running = true;
                                                    break;
                                                }
                                                usleep(15000);
                                            }
                                            CHECK(confirmed_running);

                                            if (confirmed_running) {
                                                app_busy_submit_mode saved_bsm = h.chrome.settings.mcode.busy_submit_mode;
                                                h.chrome.settings.mcode.busy_submit_mode = APP_BUSY_SUBMIT_STEER;
                                                mcode_ui_focus_composer(&h.mcode, h.ui);
                                                step_frames(&h, 1);
                                                type_text(&h, "Immediate optimistic steer");
                                                step_frames(&h, 1);
                                                /* Check right after Enter keydown frame, before a second frame polls loopback */
                                                cui_input_key(h.ui, CUI_KEY_ENTER, true, 0);
                                                step_frame(&h);
                                                rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                bool has_opt_steer = false;
                                                if (rth && rth->turn_count == before_turns + 1) {
                                                    const mcode_turn *ct = &rth->turns[before_turns];
                                                    if (ct->block_count > 0 &&
                                                        ct->blocks[ct->block_count - 1].kind == MCODE_BLOCK_STEER &&
                                                        ct->blocks[ct->block_count - 1].optimistic &&
                                                        strcmp(mcode_str_cstr(&ct->blocks[ct->block_count - 1].text),
                                                               "Immediate optimistic steer") == 0) {
                                                        has_opt_steer = true;
                                                    }
                                                }
                                                CHECK(has_opt_steer);
                                                cui_input_key(h.ui, CUI_KEY_ENTER, false, 0);
                                                step_frame(&h);
                                                h.chrome.settings.mcode.busy_submit_mode = saved_bsm;
                                            }

                                            (void)remove(mock_rem_hold);
                                            bool opt_finished = false;
                                            for (int i = 0; i < 150; ++i) {
                                                step_frames(&h, 1);
                                                rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                if (rth && rth->turn_count == before_turns + 1 &&
                                                    !rth->remote_running && !rth->turns[before_turns].optimistic) {
                                                    opt_finished = true;
                                                    break;
                                                }
                                                usleep(20000);
                                            }
                                            CHECK(opt_finished);

                                            /* New remote draft via keyboard Enter exits hero screen on the very next frame */
                                            mcode_project *rge_p = mcode_store_find_project(
                                                &h.mcode.store, rth ? rth->project_id : "");
                                            if (rge_p) {
                                                mcode_thread *ndraft = mcode_ui_quick_new_thread(&h.mcode, h.ui, rge_p);
                                                CHECK(ndraft != NULL && ndraft->is_draft);
                                                if (ndraft) {
                                                    ndraft->agent = APP_AGENT_CLAUDE;
                                                    ndraft->model[0] = '\0';
                                                    char ndraft_id[MCODE_ID_MAX];
                                                    snprintf(ndraft_id, sizeof ndraft_id, "%s", ndraft->id);
                                                    step_frames(&h, 2);
                                                    mcode_ui_focus_composer(&h.mcode, h.ui);
                                                    step_frames(&h, 1);
                                                    type_text(&h, "Instant draft remote message");
                                                    step_frames(&h, 1);
                                                    press_key(&h, CUI_KEY_ENTER, 0);

                                                    mcode_thread *dcur = mcode_store_find_thread(&h.mcode.store, ndraft_id);
                                                    CHECK(dcur != NULL && dcur->turn_count == 1 &&
                                                          dcur->turns[0].optimistic && dcur->remote_running);
                                                    step_frames(&h, 1);
                                                    cui_push_id(h.ui, "thread-transcript");
                                                    cui_push_id(h.ui, ndraft_id);
                                                    cui_rect dtr_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-transcript"));
                                                    cui_pop_id(h.ui);
                                                    cui_pop_id(h.ui);
                                                    CHECK(dtr_r.w > 120.0f && dtr_r.h > 80.0f);

                                                    bool draft_done = false;
                                                    for (int i = 0; i < 150; ++i) {
                                                        step_frames(&h, 1);
                                                        const mcode_thread *sel = mcode_store_selected_thread(&h.mcode.store);
                                                        if (sel && !sel->is_draft && sel->turn_count == 1 &&
                                                            !sel->turns[0].optimistic && !sel->remote_running) {
                                                            draft_done = true;
                                                            break;
                                                        }
                                                        usleep(20000);
                                                    }
                                                    CHECK(draft_done);
                                                    int rem_drafts_left = 0;
                                                    for (int di = 0; di < h.mcode.store.thread_count; ++di) {
                                                        const mcode_thread *dt = &h.mcode.store.threads[di];
                                                        if (mcode_thread_is_remote(dt) && dt->is_draft) ++rem_drafts_left;
                                                    }
                                                    CHECK(rem_drafts_left == 0);
                                                }
                                            }

                                            /* Remote thread Queue & Steer full interactive UI workflow:
                                             * Enter queues while busy, Move up, Up-arrow recall, Edit swap,
                                             * Cmd/Ctrl+Enter steers, worker auto-drains on completion,
                                             * "Steer now" dock button, and legacy worker client-side fallback. */
                                            rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                            if (rth) {
                                                mcode_ui_select_thread(&h.mcode, rge_tid);
                                                step_frames(&h, 3);
                                                rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                int base_qt = rth ? rth->turn_count : 0;
                                                app_busy_submit_mode saved_qbsm = h.chrome.settings.mcode.busy_submit_mode;
                                                h.chrome.settings.mcode.busy_submit_mode = APP_BUSY_SUBMIT_QUEUE;

                                                FILE *qhf = fopen(mock_rem_hold, "wb");
                                                if (qhf) { fputs("hold", qhf); fclose(qhf); }

                                                mcode_ui_focus_composer(&h.mcode, h.ui);
                                                step_frames(&h, 1);
                                                type_text(&h, "Remote base turn for queue");
                                                step_frames(&h, 1);
                                                press_key(&h, CUI_KEY_ENTER, 0);

                                                bool qbase_running = false;
                                                for (int i = 0; i < 120; ++i) {
                                                    step_frames(&h, 1);
                                                    rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                    if (rth && rth->turn_count == base_qt + 1 &&
                                                        !rth->turns[base_qt].optimistic && rth->remote_running) {
                                                        qbase_running = true;
                                                        break;
                                                    }
                                                    usleep(15000);
                                                }
                                                CHECK(qbase_running);

                                                if (qbase_running) {
                                                    /* Enter while busy queues two follow-ups */
                                                    mcode_ui_focus_composer(&h.mcode, h.ui);
                                                    step_frames(&h, 1);
                                                    type_text(&h, "Remote queued A");
                                                    step_frames(&h, 1);
                                                    press_key(&h, CUI_KEY_ENTER, 0);
                                                    step_frames(&h, 2);

                                                    rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                    CHECK(rth != NULL && rth->queued_count == 1 && mcode_str_cstr(&rth->composer_draft)[0] == '\0');
                                                    if (rth && rth->queued_count == 1) {
                                                        CHECK_STR(mcode_str_cstr(&rth->queued_msgs[0].text), "Remote queued A");
                                                    }

                                                    type_text(&h, "Remote queued B");
                                                    step_frames(&h, 1);
                                                    press_key(&h, CUI_KEY_ENTER, 0);

                                                    bool q2_synced = false;
                                                    for (int i = 0; i < 120; ++i) {
                                                        step_frames(&h, 1);
                                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                        if (rth && rth->queued_count == 2 && !rth->remote_pending_queue_req[0]) {
                                                            q2_synced = true;
                                                            break;
                                                        }
                                                        usleep(15000);
                                                    }
                                                    CHECK(q2_synced);
                                                    cui_rect qdock_r = cui_get_rect(h.ui, cui_make_id(h.ui, "msg-queue-dock"));
                                                    CHECK(qdock_r.w > 120.0f && qdock_r.h > 40.0f);

                                                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                                    step_frames(&h, 3);
                                                    save_screenshot(&h, "146_remote_queue_dock_dark.png");
                                                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                                                    step_frames(&h, 3);
                                                    save_screenshot(&h, "147_remote_queue_dock_light.png");
                                                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                                                    step_frames(&h, 2);

                                                    /* Click Move Up on row 1 ("Remote queued B") -> order [B, A] */
                                                    rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                    if (rth && rth->queued_count == 2) {
                                                        cui_push_id(h.ui, rth->queued_msgs[1].id);
                                                        cui_rect qr1 = cui_get_rect(h.ui, cui_make_id(h.ui, "qrow"));
                                                        cui_pop_id(h.ui);
                                                        CHECK(qr1.w > 100.0f && qr1.h >= 24.0f);
                                                        cui_rect up_btn = {
                                                            qr1.x + qr1.w - 8.0f - 24.0f - 2.0f - 24.0f - 2.0f - 24.0f - 2.0f - 24.0f,
                                                            qr1.y, 24.0f, qr1.h
                                                        };
                                                        click_rect_center(&h, up_btn);
                                                        bool moved_ok = false;
                                                        for (int i = 0; i < 120; ++i) {
                                                            step_frames(&h, 1);
                                                            rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                            if (rth && rth->queued_count == 2 &&
                                                                !rth->remote_pending_queue_req[0] &&
                                                                strcmp(mcode_str_cstr(&rth->queued_msgs[0].text), "Remote queued B") == 0) {
                                                                moved_ok = true;
                                                                break;
                                                            }
                                                            usleep(15000);
                                                        }
                                                        CHECK(moved_ok);
                                                    }

                                                    /* Up-arrow in empty composer recalls last queued item ("Remote queued A") */
                                                    mcode_ui_focus_composer(&h.mcode, h.ui);
                                                    step_frames(&h, 1);
                                                    press_key(&h, CUI_KEY_UP, 0);
                                                    bool recalled_ok = false;
                                                    for (int i = 0; i < 120; ++i) {
                                                        step_frames(&h, 1);
                                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                        if (rth && rth->queued_count == 1 &&
                                                            !rth->remote_pending_queue_req[0] &&
                                                            strcmp(mcode_str_cstr(&rth->composer_draft), "Remote queued A") == 0) {
                                                            recalled_ok = true;
                                                            break;
                                                        }
                                                        usleep(15000);
                                                    }
                                                    CHECK(recalled_ok);

                                                    /* Click Edit on row 0 ("Remote queued B") -> swaps "Remote queued A" into queue */
                                                    rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                    if (rth && rth->queued_count == 1) {
                                                        cui_push_id(h.ui, rth->queued_msgs[0].id);
                                                        cui_rect qr0 = cui_get_rect(h.ui, cui_make_id(h.ui, "qrow"));
                                                        cui_pop_id(h.ui);
                                                        cui_rect edit_btn = {
                                                            qr0.x + qr0.w - 8.0f - 24.0f - 2.0f - 24.0f,
                                                            qr0.y, 24.0f, qr0.h
                                                        };
                                                        click_rect_center(&h, edit_btn);
                                                        bool swapped_ok = false;
                                                        for (int i = 0; i < 120; ++i) {
                                                            step_frames(&h, 1);
                                                            rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                            if (rth && rth->queued_count == 1 &&
                                                                !rth->remote_pending_queue_req[0] &&
                                                                strcmp(mcode_str_cstr(&rth->queued_msgs[0].text), "Remote queued A") == 0 &&
                                                                strcmp(mcode_str_cstr(&rth->composer_draft), "Remote queued B") == 0) {
                                                                swapped_ok = true;
                                                                break;
                                                            }
                                                            usleep(15000);
                                                        }
                                                        CHECK(swapped_ok);
                                                    }

                                                    /* Cmd/Ctrl+Enter while APP_BUSY_SUBMIT_QUEUE steers with "Remote queued B" */
                                                    mcode_ui_focus_composer(&h.mcode, h.ui);
                                                    step_frames(&h, 1);
                                                    press_key(&h, CUI_KEY_ENTER, CUI_MOD_PRIMARY);
                                                    bool prim_steered = false;
                                                    for (int i = 0; i < 120; ++i) {
                                                        step_frames(&h, 1);
                                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                        if (rth && rth->turn_count == base_qt + 1 &&
                                                            !rth->remote_pending_steer_req[0]) {
                                                            const mcode_turn *ct = &rth->turns[base_qt];
                                                            for (int bi = 0; bi < ct->block_count; ++bi) {
                                                                if (ct->blocks[bi].kind == MCODE_BLOCK_STEER &&
                                                                    !ct->blocks[bi].optimistic &&
                                                                    strcmp(mcode_str_cstr(&ct->blocks[bi].text),
                                                                           "Remote queued B") == 0) {
                                                                    prim_steered = true;
                                                                    break;
                                                                }
                                                            }
                                                            if (prim_steered) break;
                                                        }
                                                        usleep(15000);
                                                    }
                                                    CHECK(prim_steered);

                                                    /* Release hold -> Turn finishes and worker auto-drains "Remote queued A" */
                                                    (void)remove(mock_rem_hold);
                                                    bool drained_ok = false;
                                                    for (int i = 0; i < 200; ++i) {
                                                        step_frames(&h, 1);
                                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                        if (rth && rth->turn_count == base_qt + 2 &&
                                                            !rth->remote_running && rth->queued_count == 0) {
                                                            drained_ok = true;
                                                            break;
                                                        }
                                                        usleep(20000);
                                                    }
                                                    CHECK(drained_ok);
                                                    if (drained_ok) {
                                                        CHECK_STR(mcode_str_cstr(&rth->turns[base_qt + 1].prompt),
                                                                  "Remote queued A");
                                                    }
                                                }

                                                /* Click "Steer now" on a queued item while remote turn is busy */
                                                rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                int base_st = rth ? rth->turn_count : 0;
                                                qhf = fopen(mock_rem_hold, "wb");
                                                if (qhf) { fputs("hold", qhf); fclose(qhf); }
                                                mcode_ui_focus_composer(&h.mcode, h.ui);
                                                step_frames(&h, 1);
                                                type_text(&h, "Remote base for dock steer");
                                                step_frames(&h, 1);
                                                press_key(&h, CUI_KEY_ENTER, 0);
                                                bool sbase_run = false;
                                                for (int i = 0; i < 120; ++i) {
                                                    step_frames(&h, 1);
                                                    rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                    if (rth && rth->turn_count == base_st + 1 &&
                                                        !rth->turns[base_st].optimistic && rth->remote_running) {
                                                        sbase_run = true;
                                                        break;
                                                    }
                                                    usleep(15000);
                                                }
                                                CHECK(sbase_run);
                                                if (sbase_run) {
                                                    mcode_ui_focus_composer(&h.mcode, h.ui);
                                                    step_frames(&h, 1);
                                                    type_text(&h, "Steer from remote dock");
                                                    step_frames(&h, 1);
                                                    press_key(&h, CUI_KEY_ENTER, 0);
                                                    bool dq_ready = false;
                                                    for (int i = 0; i < 120; ++i) {
                                                        step_frames(&h, 1);
                                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                        if (rth && rth->queued_count == 1 && !rth->remote_pending_queue_req[0]) {
                                                            dq_ready = true;
                                                            break;
                                                        }
                                                        usleep(15000);
                                                    }
                                                    CHECK(dq_ready);
                                                    if (dq_ready) {
                                                        cui_push_id(h.ui, rth->queued_msgs[0].id);
                                                        cui_rect qr0 = cui_get_rect(h.ui, cui_make_id(h.ui, "qrow"));
                                                        cui_pop_id(h.ui);
                                                        cui_rect steer_btn = {
                                                            qr0.x + qr0.w - 8.0f - 24.0f - 2.0f - 24.0f - 2.0f - 24.0f,
                                                            qr0.y, 24.0f, qr0.h
                                                        };
                                                        click_rect_center(&h, steer_btn);
                                                        bool dock_steered = false;
                                                        for (int i = 0; i < 120; ++i) {
                                                            step_frames(&h, 1);
                                                            rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                            if (rth && rth->queued_count == 0 &&
                                                                rth->turn_count == base_st + 1 &&
                                                                !rth->remote_pending_steer_req[0] &&
                                                                !rth->remote_pending_queue_req[0]) {
                                                                const mcode_turn *ct = &rth->turns[base_st];
                                                                for (int bi = 0; bi < ct->block_count; ++bi) {
                                                                    if (ct->blocks[bi].kind == MCODE_BLOCK_STEER &&
                                                                        !ct->blocks[bi].optimistic &&
                                                                        strcmp(mcode_str_cstr(&ct->blocks[bi].text),
                                                                               "Steer from remote dock") == 0) {
                                                                        dock_steered = true;
                                                                        break;
                                                                    }
                                                                }
                                                                if (dock_steered) break;
                                                            }
                                                            usleep(15000);
                                                        }
                                                        CHECK(dock_steered);
                                                    }
                                                }
                                                (void)remove(mock_rem_hold);
                                                for (int i = 0; i < 150; ++i) {
                                                    step_frames(&h, 1);
                                                    rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                    if (rth && !rth->remote_running) break;
                                                    usleep(20000);
                                                }

                                                /* Legacy worker fallback (supports_queue_rpc == false): client queues
                                                 * locally (no thread.queue RPC) and can steer/send via turn.steer/turn.start. */
                                                mcode_remote_worker *w_leg = (mcode_remote_worker *)mcode_remote_find_worker(
                                                    h.mcode.remote, "win-pc");
                                                rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                if (w_leg && rth) {
                                                    int base_lt = rth->turn_count;
                                                    qhf = fopen(mock_rem_hold, "wb");
                                                    if (qhf) { fputs("hold", qhf); fclose(qhf); }
                                                    mcode_ui_focus_composer(&h.mcode, h.ui);
                                                    step_frames(&h, 1);
                                                    type_text(&h, "Legacy worker base turn");
                                                    step_frames(&h, 1);
                                                    press_key(&h, CUI_KEY_ENTER, 0);
                                                    bool lbase_run = false;
                                                    for (int i = 0; i < 120; ++i) {
                                                        step_frames(&h, 1);
                                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                        if (rth && rth->turn_count == base_lt + 1 &&
                                                            !rth->turns[base_lt].optimistic && rth->remote_running) {
                                                            lbase_run = true;
                                                            break;
                                                        }
                                                        usleep(15000);
                                                    }
                                                    CHECK(lbase_run);
                                                    if (lbase_run) {
                                                        w_leg->supports_queue_rpc = false;
                                                        mcode_ui_focus_composer(&h.mcode, h.ui);
                                                        step_frames(&h, 1);
                                                        type_text(&h, "Legacy queued follow-up");
                                                        step_frames(&h, 1);
                                                        press_key(&h, CUI_KEY_ENTER, 0);
                                                        step_frames(&h, 4);
                                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                        CHECK(rth != NULL && rth->queued_count == 1 &&
                                                              rth->remote_pending_queue_req[0] == '\0');
                                                        /* Stop while legacy queue exists pauses it locally */
                                                        mcode_ui_stop_thread(&h.mcode, h.ui, rth);
                                                        CHECK(rth->queue_paused);
                                                    }
                                                    (void)remove(mock_rem_hold);
                                                    bool leg_stopped = false;
                                                    for (int i = 0; i < 150; ++i) {
                                                        w_leg->supports_queue_rpc = false;
                                                        step_frames(&h, 1);
                                                        rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                        if (rth && !rth->remote_running) {
                                                            leg_stopped = true;
                                                            break;
                                                        }
                                                        usleep(20000);
                                                    }
                                                    CHECK(leg_stopped);
                                                    rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                    if (leg_stopped && rth && rth->queued_count == 1) {
                                                        /* Send next on legacy worker dispatches turn.start */
                                                        w_leg->supports_queue_rpc = false;
                                                        mcode_ui_send_next_queued(&h.mcode, h.ui, rth);
                                                        bool leg_sent = false;
                                                        for (int i = 0; i < 200; ++i) {
                                                            w_leg->supports_queue_rpc = false;
                                                            step_frames(&h, 1);
                                                            rth = mcode_store_find_thread(&h.mcode.store, rge_tid);
                                                            if (rth && rth->turn_count == base_lt + 2 &&
                                                                !rth->remote_running && rth->queued_count == 0) {
                                                                leg_sent = true;
                                                                break;
                                                            }
                                                            usleep(20000);
                                                        }
                                                        CHECK(leg_sent);
                                                        if (leg_sent) {
                                                            CHECK_STR(mcode_str_cstr(&rth->turns[base_lt + 1].prompt),
                                                                      "Legacy queued follow-up");
                                                        }
                                                    }
                                                    w_leg->supports_queue_rpc = true;
                                                }
                                                h.chrome.settings.mcode.busy_submit_mode = saved_qbsm;
                                            }
                                        }
                                    }
                                }
                            }
#endif
                        }
                    }
                }
            }

            /* 5. Network drop -> MCODE_REMOTE_ERROR UI wakeup -> auto-reconnect -> click remote thread opens */
            {
                char test_rem_tid[MCODE_ID_MAX] = "";
                char test_rem_pid[MCODE_ID_MAX] = "";
                for (int ti = 0; ti < h.mcode.store.thread_count; ++ti) {
                    const mcode_thread *tt = &h.mcode.store.threads[ti];
                    if (mcode_thread_is_remote(tt) && !tt->is_draft &&
                        tt->remote_thread_id[0] &&
                        strcmp(tt->title, "Inspect Remote Changes") == 0) {
                        snprintf(test_rem_tid, sizeof test_rem_tid, "%s", tt->id);
                        snprintf(test_rem_pid, sizeof test_rem_pid, "%s", tt->project_id);
                        break;
                    }
                }
                CHECK(test_rem_tid[0] != '\0');
                if (test_rem_tid[0]) {
                    /* Select the remote thread, load its diff/file panel, and type an unsent draft
                     * before simulating an outage: everything must stay visible and preserved. */
                    while (h.mcode.tab_count > 0) {
                        mcode_ui_close_inspector_tab(&h.mcode, h.mcode.tab_count - 1);
                    }
                    h.mcode.store.show_sidebar = true;
                    h.mcode.store.show_diff_panel = true;
                    h.mcode.thread_search[0] = '\0';
                    h.chrome.settings_open = false;
                    h.chrome.palette_open = false;
                    mcode_ui_select_thread(&h.mcode, test_rem_tid);
                    /* On Windows the POSIX-only prompt-image block above is skipped, so this thread
                     * only has client-side synthetic turns (stored_turn_count == 0). Drop them and
                     * run one real turn on the worker so reconnect & hydration match POSIX. */
                    {
                        mcode_thread *rt_seed = mcode_store_find_thread(&h.mcode.store, test_rem_tid);
                        if (rt_seed && rt_seed->stored_turn_count == 0) {
                            mcode_store_truncate_turns(rt_seed, 0);
                            CHECK(mcode_ui_send_prompt_ex(&h.mcode, h.ui, rt_seed,
                                                          "Seed remote turn for reconnect check",
                                                          NULL, 0));
                            bool seeded = false;
                            for (int i = 0; i < 200; ++i) {
                                step_frames(&h, 1);
                                rt_seed = mcode_store_find_thread(&h.mcode.store, test_rem_tid);
                                if (rt_seed && rt_seed->remote_hydrated && !rt_seed->remote_running &&
                                    rt_seed->turn_count > 0 && !rt_seed->turns[0].optimistic &&
                                    rt_seed->stored_turn_count > 0) {
                                    seeded = true;
                                    break;
                                }
#ifdef _WIN32
                                Sleep(20);
#else
                                usleep(20000);
#endif
                            }
                            CHECK(seeded);
                        }
                    }
                    for (int i = 0; i < 120; ++i) {
                        step_frames(&h, 1);
                        mcode_thread *rt_pre = mcode_store_find_thread(&h.mcode.store, test_rem_tid);
                        if (rt_pre && rt_pre->remote_hydrated && rt_pre->turn_count > 0 &&
                            rt_pre->stored_turn_count > 0 && h.mcode.git_remote_loaded &&
                            (h.mcode.file_tree.count > 0 || h.mcode.git_file_count > 0)) {
                            break;
                        }
#ifdef _WIN32
                        Sleep(20);
#else
                        usleep(20000);
#endif
                    }
                    mcode_thread *rt_pre = mcode_store_find_thread(&h.mcode.store, test_rem_tid);
                    CHECK(rt_pre != NULL && rt_pre->remote_hydrated &&
                          rt_pre->turn_count > 0 && rt_pre->stored_turn_count > 0);
                    if (rt_pre) {
                        mcode_thread_set_composer_draft(rt_pre, "Draft kept while Mac drops");
                    }
                    mcode_project *rp_pre = mcode_store_find_project(&h.mcode.store, test_rem_pid);
                    if (rp_pre) {
                        rp_pre->collapsed = false;
                        rp_pre->show_all_threads = true;
                    }
                    cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                    step_frames(&h, 2);

                    /* Simulate full network/relay outage while app stays idle (no manual Reconnect click) */
                    mcode_relay_stop(relay);
                    relay = NULL;
                    bool saw_err_wakeup = false;
                    for (int i = 0; i < 160; ++i) {
                        step_frames(&h, 1);
                        const mcode_remote_worker *ww = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                        if (mcode_remote_get_status(h.mcode.remote, NULL, 0) == MCODE_REMOTE_ERROR &&
                            ww && !ww->online) {
                            /* UI must keep scheduling wakeups in MCODE_REMOTE_ERROR so it never sleeps forever */
                            float wake = cui_next_wakeup(h.ui);
                            CHECK(wake >= 0.0f && wake <= 0.5f);
                            /* Worker, project, thread, selection, transcript, and composer draft must stay intact */
                            CHECK(mcode_remote_worker_count(h.mcode.remote) == 1);
                            CHECK(mcode_store_find_project(&h.mcode.store, test_rem_pid) != NULL);
                            mcode_thread *rt_off = mcode_store_find_thread(&h.mcode.store, test_rem_tid);
                            CHECK(rt_off != NULL && rt_off->turn_count > 0 && rt_off->remote_stale);
                            CHECK_STR(h.mcode.store.selected_thread_id, test_rem_tid);
                            if (rt_off) CHECK_STR(mcode_str_cstr(&rt_off->composer_draft), "Draft kept while Mac drops");
                            saw_err_wakeup = true;
                            break;
                        }
#ifdef _WIN32
                        Sleep(20);
#else
                        usleep(20000);
#endif
                    }
                    CHECK(saw_err_wakeup);

                    /* Screenshot Reconnecting & Offline UI states across dark/light themes */
                    CHECK(h.mcode.file_tree.count > 0 || h.mcode.git_file_count > 0);
                    mcode_remote_set_offline_grace_ms(h.mcode.remote, -1, 60000);
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);
                    cui_rect r_banner_reconn = cui_get_rect(h.ui, cui_make_id(h.ui, "remote-chat-offline-banner"));
                    cui_rect r_ws_reconn = cui_get_rect(h.ui, cui_make_id(h.ui, "remote-ws-offline-banner"));
                    CHECK(r_banner_reconn.w > 100.0f && r_banner_reconn.h >= 20.0f);
                    CHECK(r_ws_reconn.w > 100.0f && r_ws_reconn.h >= 20.0f);
                    save_screenshot(&h, "146_remote_reconnecting_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 2);
                    save_screenshot(&h, "147_remote_reconnecting_light.png");

                    mcode_remote_set_offline_grace_ms(h.mcode.remote, -1, -1);
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);
                    cui_rect r_banner_off = cui_get_rect(h.ui, cui_make_id(h.ui, "remote-chat-offline-banner"));
                    cui_rect r_ws_off = cui_get_rect(h.ui, cui_make_id(h.ui, "remote-ws-offline-banner"));
                    CHECK(r_banner_off.w > 100.0f && r_banner_off.h >= 20.0f);
                    CHECK(r_ws_off.w > 100.0f && r_ws_off.h >= 20.0f);
                    save_screenshot(&h, "148_remote_offline_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 2);
                    save_screenshot(&h, "149_remote_offline_light.png");

                    /* Also verify offline worker card + Remove button in Settings -> Remote */
                    h.chrome.settings_section = SETTINGS_SECTION_REMOTE;
                    h.chrome.settings_open = true;
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);
                    save_screenshot(&h, "150_remote_settings_offline_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 2);
                    save_screenshot(&h, "151_remote_settings_offline_light.png");
                    h.chrome.settings_open = false;
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);

                    /* Trying to send while offline must fail cleanly and keep composer_draft intact */
                    {
                        mcode_thread *rt_off = mcode_store_find_thread(&h.mcode.store, test_rem_tid);
                        CHECK(rt_off != NULL);
                        if (rt_off) {
                            CHECK(!mcode_ui_send_prompt_ex(&h.mcode, h.ui, rt_off,
                                                           "Draft kept while Mac drops", NULL, 0));
                            CHECK(strstr(h.chrome.last_notify_message, "offline") != NULL);
                            CHECK_STR(mcode_str_cstr(&rt_off->composer_draft), "Draft kept while Mac drops");
                        }
                    }
                    mcode_remote_set_offline_grace_ms(h.mcode.remote, 0, 0);

                    /* Collapse the offline machine and verify collapsed state survives reconnect */
                    CHECK(mcode_remote_set_worker_collapsed(h.mcode.remote, "win-pc", true));

                    /* Bring relay back live on the same port; worker must auto-reconnect and clear stale */
                    int restarted_port = 0;
                    relay = mcode_relay_start("127.0.0.1", rport, rkey, false,
                                              &restarted_port, rerr, sizeof rerr);
                    CHECK(relay != NULL && restarted_port == rport);
                    bool rem_reappeared = false;
                    for (int i = 0; i < 320; ++i) {
                        step_frames(&h, 1);
                        const mcode_remote_worker *ww = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                        mcode_project *rp_back = mcode_store_find_project(&h.mcode.store, test_rem_pid);
                        mcode_thread *rt_back = mcode_store_find_thread(&h.mcode.store, test_rem_tid);
                        if (ww && ww->online && ww->state_synced &&
                            rp_back && rt_back && rt_back->remote_hydrated && !rt_back->remote_stale) {
                            CHECK(ww->collapsed);
                            CHECK_STR(mcode_str_cstr(&rt_back->composer_draft), "Draft kept while Mac drops");
                            rem_reappeared = true;
                            break;
                        }
#ifdef _WIN32
                        Sleep(25);
#else
                        usleep(25000);
#endif
                    }
                    CHECK(rem_reappeared);
                    CHECK(mcode_remote_set_worker_collapsed(h.mcode.remote, "win-pc", false));

                    /* Verify unhydrated loading placeholder renders cleanly, then clicking the remote
                     * thread row in the sidebar hydrates it. */
                    if (rem_reappeared) {
                        mcode_project *rp_back = mcode_store_find_project(&h.mcode.store, test_rem_pid);
                        if (rp_back) {
                            rp_back->collapsed = false;
                            rp_back->show_all_threads = true;
                        }
                        mcode_thread *rt_back = mcode_store_find_thread(&h.mcode.store, test_rem_tid);
                        CHECK(rt_back != NULL && rt_back->stored_turn_count > 0);
                        if (rt_back) {
                            mcode_str_clear(&rt_back->composer_draft);
                            for (int k = 0; k < rt_back->turn_count; ++k) mcode_turn_free(&rt_back->turns[k]);
                            free(rt_back->turns);
                            rt_back->turns = NULL;
                            rt_back->turn_count = 0;
                            rt_back->turn_cap = 0;
                            rt_back->turns_loaded = false;
                            rt_back->remote_hydrated = false;
                            /* Preview & screenshot the unhydrated loading state across dark/light themes */
                            snprintf(h.mcode.store.selected_thread_id,
                                     sizeof h.mcode.store.selected_thread_id, "%s", test_rem_tid);
                            rt_back->remote_hydrating = true;
                            rt_back->remote_hydrate_req_mono = mcode_now_mono() + 60.0; /* hold loading for screenshot */
                            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                            step_frames(&h, 1);
                            cui_scroll_to(h.ui, "sidebar-threads", 10000.0f);
                            step_frames(&h, 4);
                            cui_rect r_load = cui_get_rect(h.ui, cui_make_id(h.ui, "remote-thread-loading"));
                            CHECK(r_load.w > 100.0f && r_load.h > 80.0f);
                            save_screenshot(&h, "142_remote_thread_loading_dark.png");
                            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                            step_frames(&h, 2);
                            save_screenshot(&h, "143_remote_thread_loading_light.png");
                            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;

                            /* Simulate a stuck remote_hydrating (below the 2.5s auto-retry threshold, above the
                             * 1.0s click-retry cooldown) and click the already-selected thread row in the sidebar:
                             * select_thread() must not early-return before retrying thread.get. */
                            rt_back->remote_hydrate_req_mono = mcode_now_mono() - 1.2;
                            cui_push_id(h.ui, "win-pc");
                            cui_push_id(h.ui, test_rem_pid);
                            cui_push_id(h.ui, test_rem_tid);
                            cui_rect r_trow = cui_get_rect(h.ui, cui_make_id(h.ui, "trow"));
                            cui_pop_id(h.ui);
                            cui_pop_id(h.ui);
                            cui_pop_id(h.ui);
                            CHECK(r_trow.w > 40.0f && r_trow.h >= 20.0f);
                            if (r_trow.w > 40.0f && r_trow.h >= 20.0f) {
                                click_rect_center(&h, r_trow);
                            }
                            bool opened_ok = false;
                            for (int i = 0; i < 120; ++i) {
                                step_frames(&h, 1);
                                mcode_thread *cur = mcode_store_find_thread(&h.mcode.store, test_rem_tid);
                                if (cur && cur->remote_hydrated && cur->turn_count > 0) {
                                    opened_ok = true;
                                    break;
                                }
#ifdef _WIN32
                                Sleep(20);
#else
                                usleep(20000);
#endif
                            }
                            CHECK(opened_ok);
                            step_frames(&h, 2);
                            save_screenshot(&h, "144_remote_reconnected_open_dark.png");
                            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                            step_frames(&h, 2);
                            save_screenshot(&h, "145_remote_reconnected_open_light.png");
                            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                        }
                    }

                    /* Stop worker while relay stays live -> worker stays in sidebar as Offline ->
                     * click "Remove" in Settings -> Remote to dismiss it cleanly. */
                    mcode_serve_stop(srv);
                    srv = NULL;
                    mcode_remote_set_offline_grace_ms(h.mcode.remote, -1, -1);
                    bool saw_worker_offline = false;
                    for (int i = 0; i < 160; ++i) {
                        step_frames(&h, 1);
                        const mcode_remote_worker *ww = mcode_remote_find_worker(h.mcode.remote, "win-pc");
                        if (ww && !ww->online) {
                            saw_worker_offline = true;
                            break;
                        }
#ifdef _WIN32
                        Sleep(20);
#else
                        usleep(20000);
#endif
                    }
                    CHECK(saw_worker_offline);
                    CHECK(mcode_store_find_project(&h.mcode.store, test_rem_pid) != NULL);
                    h.chrome.settings_section = SETTINGS_SECTION_REMOTE;
                    h.chrome.settings_open = true;
                    cui_scroll_to(h.ui, "settings-page", 0.0f);
                    step_frames(&h, 3);
                    cui_id set_dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
                    cui_push_id_int(h.ui, (int)set_dlg_id);
                    cui_push_id(h.ui, "win-pc");
                    cui_rect r_rem_btn = cui_get_rect(h.ui, cui_make_id(h.ui, "Remove"));
                    cui_pop_id(h.ui);
                    cui_pop_id(h.ui);
                    CHECK(r_rem_btn.w > 20.0f && r_rem_btn.h >= 20.0f);
                    if (r_rem_btn.w > 20.0f && r_rem_btn.h >= 20.0f) {
                        click_rect_center(&h, r_rem_btn);
                    }
                    step_frames(&h, 2);
                    CHECK(mcode_remote_worker_count(h.mcode.remote) == 0);
                    CHECK(mcode_store_find_project(&h.mcode.store, test_rem_pid) == NULL);
                    h.chrome.settings_open = false;
                    mcode_remote_set_offline_grace_ms(h.mcode.remote, 0, 0);
                }
            }

            /* Disconnect and clean up */
            h.chrome.settings.mcode.remote_enabled = false;
            mcode_remote_configure(h.mcode.remote, false, "", "");
            step_frames(&h, 2);
            CHECK(mcode_remote_get_status(h.mcode.remote, NULL, 0) == MCODE_REMOTE_OFF);
            CHECK(mcode_remote_worker_count(h.mcode.remote) == 0);
            bool any_remote_left = false;
            for (int pi = 0; pi < h.mcode.store.project_count; ++pi) {
                if (mcode_project_is_remote(&h.mcode.store.projects[pi])) any_remote_left = true;
            }
            for (int ti = 0; ti < h.mcode.store.thread_count; ++ti) {
                if (mcode_thread_is_remote(&h.mcode.store.threads[ti])) any_remote_left = true;
            }
            CHECK(!any_remote_left);
            if (srv) mcode_serve_stop(srv);
            if (relay) mcode_relay_stop(relay);
        }
    }

    /* Interactive test: Video/audio/PDF links in chat open directly externally */
    {
        /* 1. Extension matcher checks (video, audio, PDF vs code/images/edge cases) */
        CHECK(mcode_media_has_external_ext("ep03_california_hsr_1080p.mp4"));
        CHECK(mcode_media_has_external_ext("/tmp/clip.MOV"));
        CHECK(mcode_media_has_external_ext("C:\\videos\\demo (1).mkv"));
        CHECK(mcode_media_has_external_ext("clips/demo.webm#t=10"));
        CHECK(mcode_media_has_external_ext("clips/demo.m4v?dl=1 "));
        CHECK(mcode_media_has_external_ext("audio/voice.mp3"));
        CHECK(mcode_media_has_external_ext("audio/take.wav"));
        CHECK(mcode_media_has_external_ext("docs/report.pdf"));
        CHECK(!mcode_media_has_external_ext(NULL));
        CHECK(!mcode_media_has_external_ext(""));
        CHECK(!mcode_media_has_external_ext("mp4"));
        CHECK(!mcode_media_has_external_ext(".mp4"));
        CHECK(!mcode_media_has_external_ext("/tmp/.mp4"));
        CHECK(!mcode_media_has_external_ext("/tmp/dir.mp4/notes.txt"));
        CHECK(!mcode_media_has_external_ext("src/app.ts"));
        CHECK(!mcode_media_has_external_ext("src/module.mts"));
        CHECK(!mcode_media_has_external_ext("src/main.c"));
        CHECK(!mcode_media_has_external_ext("assets/logo.png"));

        /* 2. End-to-end chat markdown link click & context menu on a local .mp4 */
        char media_dir[MCODE_PATH_MAX];
        make_temp_dir(media_dir, sizeof media_dir, "chat-media");
        char mp4_path[MCODE_PATH_MAX + 64];
        snprintf(mp4_path, sizeof mp4_path, "%s/ep03_california_hsr_1080p.mp4", media_dir);
        {
            FILE *vf = fopen(mp4_path, "wb");
            CHECK(vf != NULL);
            if (vf) {
                const uint8_t ftyp[] = { 0x00, 0x00, 0x00, 0x18, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm' };
                (void)fwrite(ftyp, 1, sizeof ftyp, vf);
                fclose(vf);
            }
        }
        char src_path[MCODE_PATH_MAX + 64];
        snprintf(src_path, sizeof src_path, "%s/notes.c", media_dir);
        write_text_file(src_path, "int main(void) { return 0; }\n");

        mcode_project *mp = mcode_store_add_project(&h.mcode.store, media_dir, "chat-media");
        CHECK(mp != NULL);
        char mp_id[MCODE_ID_MAX] = "";
        if (mp) snprintf(mp_id, sizeof mp_id, "%s", mp->id);
        mcode_thread *mt = mp ? mcode_store_add_thread(&h.mcode.store, mp,
                                                       "Rendered video export",
                                                       APP_AGENT_CLAUDE, "", false,
                                                       media_dir, "") : NULL;
        CHECK(mt != NULL);
        char mt_id[MCODE_ID_MAX] = "";
        if (mt) {
            snprintf(mt_id, sizeof mt_id, "%s", mt->id);
            mt->is_draft = false;
            mcode_turn *turn = mcode_thread_add_turn(mt, "render the episode video");
            CHECK(turn != NULL);
            if (turn) {
                turn->running = false;
                mcode_block *tb = mcode_turn_add_block(turn, MCODE_BLOCK_TEXT);
                CHECK(tb != NULL);
                if (tb) {
                    const char *md_link =
                        "[ep03_california_hsr_1080p.mp4](ep03_california_hsr_1080p.mp4)";
                    mcode_str_append(&tb->text, md_link, strlen(md_link));
                }
            }
        }

        h.mcode.active_tab = -1;
        h.mcode.store.show_terminal_panel = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        if (mt_id[0]) mcode_ui_select_thread(&h.mcode, mt_id);
        step_frames(&h, 4);

        cui_rect md_r = { 0 };
        if (mt_id[0]) {
            cui_push_id(h.ui, "thread-transcript");
            cui_push_id(h.ui, mt_id);
            cui_push_id_int(h.ui, 0);
            md_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
        }
        CHECK(md_r.w > 40.0f && md_r.h > 10.0f);

        test_open_url_capture cap;
        memset(&cap, 0, sizeof cap);
        cap.allow = true;
        mcode_ui_set_test_open_url(test_capture_open_url, &cap);

        int tabs_before = h.mcode.tab_count;
        float link_x = md_r.x + 28.0f;
        float link_y = md_r.y + md_r.h * 0.5f;

        /* Left-clicking the video link opens externally directly with no inspector tab. */
        cui_input_mouse_move(h.ui, link_x, link_y);
        step_frame(&h);
        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
        step_frame(&h);
        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
        step_frames(&h, 2);
        CHECK(cap.calls == 1);
        CHECK(strstr(cap.last_url, "ep03_california_hsr_1080p.mp4") != NULL);
        CHECK(h.mcode.active_tab == -1);
        CHECK(h.mcode.tab_count == tabs_before);

        /* Right-clicking the video link shows "Open Externally" at the top (no "Open / Edit"). */
        right_click_point(&h, link_x, link_y);
        step_frames(&h, 3);
        CHECK(h.mcode.file_ctx_open);
        cui_rect menu_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
        cui_rect ext_r = cui_get_rect(h.ui, cui_make_id(h.ui, "chat-ext"));
        CHECK(menu_r.w > 80.0f && ext_r.w > 80.0f && ext_r.h >= 20.0f);
        CHECK(ext_r.y - menu_r.y < 14.0f);

        save_screenshot(&h, "140_chat_video_ctx_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 2);
        save_screenshot(&h, "141_chat_video_ctx_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        click_rect_center(&h, ext_r);
        step_frames(&h, 2);
        CHECK(!h.mcode.file_ctx_open);
        CHECK(cap.calls == 2);
        CHECK(h.mcode.active_tab == -1);

        /* Failure from OS opener reports a warning toast instead of opening a binary tab. */
        cap.allow = false;
        uint64_t nseq = h.chrome.last_notify_seq;
        CHECK(mcode_ui_open_chat_file(&h.mcode, h.ui, mp4_path, media_dir, 0));
        step_frames(&h, 2);
        CHECK(cap.calls == 3);
        CHECK(h.chrome.last_notify_seq > nseq);
        CHECK_STR(h.chrome.last_notify_message, "Could not open file externally.");
        CHECK(h.mcode.active_tab == -1);

        /* Regular source files in chat still open in the in-app editor tab, not externally. */
        cap.allow = true;
        int calls_before_c = cap.calls;
        CHECK(mcode_ui_open_chat_file(&h.mcode, h.ui, src_path, media_dir, 0));
        step_frames(&h, 2);
        CHECK(cap.calls == calls_before_c);
        CHECK(h.mcode.active_tab >= 0 && h.mcode.tab_count == tabs_before + 1);
        mcode_ui_close_inspector_tab(&h.mcode, h.mcode.active_tab);
        step_frames(&h, 2);

        mcode_ui_set_test_open_url(NULL, NULL);
        if (mp_id[0]) {
            CHECK(mcode_store_remove_project(&h.mcode.store, mp_id));
            step_frames(&h, 2);
        }
    }

    /* Interactive test: Changes panel always keeps file names full before shrinking/hiding dir path */
    {
        char deep_dir[MCODE_PATH_MAX];
        make_temp_dir(deep_dir, sizeof deep_dir, "changes-full-names");
        const char *const git_init[] = { "git", "init", "-b", "main", NULL };
        const char *const git_email[] = { "git", "config", "user.email", "test@mcode.dev", NULL };
        const char *const git_name[] = { "git", "config", "user.name", "Mcode Test", NULL };
        const char *const git_add[] = { "git", "add", "-A", NULL };
        const char *const git_commit[] = { "git", "commit", "-m", "initial", NULL };
        CHECK(run_git(deep_dir, git_init));
        CHECK(run_git(deep_dir, git_email));
        CHECK(run_git(deep_dir, git_name));

        static const char *const deep_files[] = {
            "app/src/main/java/descargar/musica/mp3/AppOpenAdManager.kt",
            "app/src/main/java/descargar/musica/mp3/MainActivity.kt",
            "app/src/main/java/descargar/musica/mp3/PlayerActivity.kt",
            "app/src/main/java/descargar/musica/mp3/PlaylistDetailActivity.kt",
            "app/src/main/java/descargar/musica/mp3/AppOpenAdManagerHelper.kt",
            "app/src/main/java/descargar/musica/mp3/PlaylistDetailViewModelFactoryImpl.kt",
        };
        for (int fi = 0; fi < (int)(sizeof deep_files / sizeof deep_files[0]); ++fi) {
            CHECK(mcode_file_write(deep_dir, deep_files[fi], "class Initial {}\n", 17, NULL, 0));
        }
        CHECK(run_git(deep_dir, git_add));
        CHECK(run_git(deep_dir, git_commit));
        for (int fi = 0; fi < (int)(sizeof deep_files / sizeof deep_files[0]); ++fi) {
            CHECK(mcode_file_write(deep_dir, deep_files[fi], "class Updated {}\n", 17, NULL, 0));
        }

        float saved_diff_ratio = h.mcode.store.diff_ratio;
        float saved_right_split = h.mcode.store.right_split_ratio;
        bool saved_show_diff = h.mcode.store.show_diff_panel;
        bool saved_changes_exp = h.mcode.store.changes_expanded;

        mcode_project *dp = mcode_store_add_project(&h.mcode.store, deep_dir, "changes-full-names");
        CHECK(dp != NULL);
        char dp_id[MCODE_ID_MAX] = "";
        if (dp) snprintf(dp_id, sizeof dp_id, "%s", dp->id);
        mcode_thread *dt = dp ? mcode_store_add_thread(&h.mcode.store, dp,
                                                       "Full file names check",
                                                       APP_AGENT_CLAUDE, "", false,
                                                       deep_dir, "") : NULL;
        CHECK(dt != NULL);
        char dt_id[MCODE_ID_MAX] = "";
        if (dt) {
            snprintf(dt_id, sizeof dt_id, "%s", dt->id);
            dt->is_draft = false;
            mcode_ui_select_thread(&h.mcode, dt->id);
        }
        h.mcode.active_tab = -1;
        h.mcode.store.show_diff_panel = true;
        h.mcode.store.changes_expanded = true;
        h.mcode.store.diff_ratio = 0.72f;
        h.mcode.store.right_split_ratio = 0.70f;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        mcode_ui_refresh_workspace_git(&h.mcode);
        step_frames(&h, 6);

        CHECK(h.mcode.git_file_count == 6);
        float fscale = (cui_theme_get(h.ui)->font_scale > 0.0f)
            ? cui_theme_get(h.ui)->font_scale : 1.0f;
        int player_idx = -1;
        int playlist_idx = -1;
        int tight_idx = -1;
        int very_long_idx = -1;
        for (int i = 0; i < h.mcode.git_file_count; ++i) {
            const char *p = h.mcode.git_files[i].path;
            const char *slash = strrchr(p, '/');
            const char *base = slash ? slash + 1 : p;
            if (strcmp(base, "PlayerActivity.kt") == 0) player_idx = i;
            if (strcmp(base, "PlaylistDetailActivity.kt") == 0) playlist_idx = i;
            if (strcmp(base, "AppOpenAdManagerHelper.kt") == 0) tight_idx = i;
            if (strcmp(base, "PlaylistDetailViewModelFactoryImpl.kt") == 0) very_long_idx = i;

            cui_push_id(h.ui, "chg");
            cui_push_id_int(h.ui, i);
            cui_rect row_r = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
            cui_rect fn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fname"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);

            float full_w = ceilf(cui_measure_text(h.ui, CUI_FONT_BODY, 13.0f * fscale,
                                                  base, -1).width * 4.0f) / 4.0f;
            CHECK(row_r.w > 100.0f);
            CHECK(fn_r.x + fn_r.w <= row_r.x + row_r.w - 10.0f);
            if (i != tight_idx && i != very_long_idx) {
                CHECK(fn_r.w >= full_w - 0.5f);
            } else {
                /* Overlong filename: hides dir_part and uses full remaining width. */
                CHECK(fn_r.w > 145.0f);
            }
        }

        save_screenshot(&h, "140_changes_full_filenames_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        save_screenshot(&h, "141_changes_full_filenames_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Hovering a row reveals Discard + Stage buttons and stats while preserving the full filename */
        CHECK(player_idx >= 0);
        if (player_idx >= 0) {
            cui_push_id(h.ui, "chg");
            cui_push_id_int(h.ui, player_idx);
            cui_rect row_r = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            cui_input_mouse_move(h.ui, row_r.x + row_r.w * 0.4f, row_r.y + row_r.h * 0.5f);
            step_frames(&h, 3);

            cui_push_id(h.ui, "chg");
            cui_push_id_int(h.ui, player_idx);
            cui_rect fn_hov = cui_get_rect(h.ui, cui_make_id(h.ui, "fname"));
            cui_rect ds_hov = cui_get_rect(h.ui, cui_make_id(h.ui, "dstats"));
            cui_rect stg_r = cui_get_rect(h.ui, cui_make_id(h.ui, "stgbtn"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            float full_w = ceilf(cui_measure_text(h.ui, CUI_FONT_BODY, 13.0f * fscale,
                                                  "PlayerActivity.kt", -1).width * 4.0f) / 4.0f;
            CHECK(stg_r.w >= 18.0f);
            CHECK(ds_hov.w >= 20.0f && fn_hov.x + fn_hov.w <= ds_hov.x);
            CHECK(fn_hov.w >= full_w - 0.5f);
            cui_input_mouse_leave(h.ui);
            step_frames(&h, 2);
        }

        /* At minimum right-sidebar width (248px), names that fit stay full and overlong names
         * hide dir_part and stay clipped cleanly inside the row card without pushing M out. */
        h.mcode.store.diff_ratio = 0.90f;
        step_frames(&h, 4);
        if (playlist_idx >= 0) {
            cui_push_id(h.ui, "chg");
            cui_push_id_int(h.ui, playlist_idx);
            cui_rect row_r = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
            cui_rect fn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fname"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            float full_w = ceilf(cui_measure_text(h.ui, CUI_FONT_BODY, 13.0f * fscale,
                                                  "PlaylistDetailActivity.kt", -1).width * 4.0f) / 4.0f;
            CHECK(fn_r.w >= full_w - 0.5f);
            CHECK(fn_r.x + fn_r.w <= row_r.x + row_r.w - 10.0f);
        }
        CHECK(tight_idx >= 0);
        if (tight_idx >= 0) {
            cui_push_id(h.ui, "chg");
            cui_push_id_int(h.ui, tight_idx);
            cui_rect row_r = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
            cui_rect fn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fname"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(fn_r.w > 120.0f);
            CHECK(fn_r.x + fn_r.w <= row_r.x + row_r.w - 10.0f);
        }
        if (very_long_idx >= 0) {
            cui_push_id(h.ui, "chg");
            cui_push_id_int(h.ui, very_long_idx);
            cui_rect row_r = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
            cui_id name_id = cui_make_id(h.ui, "fname");
            cui_id stats_id = cui_make_id(h.ui, "dstats");
            cui_rect fn_r = cui_get_rect(h.ui, name_id);
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            /* The clipped name gets all the space up to the status letter at rest. */
            CHECK(row_r.x + row_r.w - (fn_r.x + fn_r.w) < 32.0f);
            CHECK(fn_r.w > 110.0f);
            CHECK(fn_r.x + fn_r.w <= row_r.x + row_r.w - 10.0f);

            /* Changes header total line counts always render regardless of setting or hover. */
            cui_input_mouse_leave(h.ui);
            step_frames(&h, 3);
            cui_rect hdr_r = cui_get_rect(h.ui, cui_make_id(h.ui, "changes-header"));
            cui_rect hdr_stats_off = cui_get_rect(h.ui, cui_make_id(h.ui, "changes-header-stats"));
            CHECK(!h.chrome.settings.mcode.always_show_change_counts);
            CHECK(hdr_stats_off.w >= 24.0f && hdr_stats_off.h >= 10.0f);
            CHECK(hdr_stats_off.x >= hdr_r.x && hdr_stats_off.x + hdr_stats_off.w <= hdr_r.x + hdr_r.w);

            h.chrome.settings.mcode.always_show_change_counts = true;
            step_frames(&h, 3);
            cui_rect hdr_stats_on = cui_get_rect(h.ui, cui_make_id(h.ui, "changes-header-stats"));
            CHECK(fabsf(hdr_stats_on.w - hdr_stats_off.w) < 0.5f);
            cui_rect stats = cui_get_rect(h.ui, stats_id);
            CHECK(stats.w >= 20.0f && stats.x + stats.w <= row_r.x + row_r.w - 10.0f);
            CHECK(cui_get_rect(h.ui, name_id).w <= fn_r.w - stats.w);
            save_screenshot(&h, "142_changes_always_show_counts.png");
            h.chrome.settings.mcode.always_show_change_counts = false;
            step_frames(&h, 3);
            CHECK(fabsf(cui_get_rect(h.ui, name_id).w - fn_r.w) < 0.5f);
            cui_rect hdr_stats_after = cui_get_rect(h.ui, cui_make_id(h.ui, "changes-header-stats"));
            CHECK(hdr_stats_after.w >= 24.0f && fabsf(hdr_stats_after.w - hdr_stats_off.w) < 0.5f);
        }
        save_screenshot(&h, "142_changes_full_filenames_narrow_dark.png");

        h.mcode.store.diff_ratio = saved_diff_ratio;
        h.mcode.store.right_split_ratio = saved_right_split;
        h.mcode.store.show_diff_panel = saved_show_diff;
        h.mcode.store.changes_expanded = saved_changes_exp;
        if (dt_id[0]) CHECK(mcode_store_remove_thread(&h.mcode.store, dt_id));
        if (dp_id[0]) {
            CHECK(mcode_store_remove_project(&h.mcode.store, dp_id));
            step_frames(&h, 2);
        }
    }

    /* Interactive test: Quick Open shows full filename first, then truncated dir path */
    {
        char qo_dir[MCODE_PATH_MAX];
        make_temp_dir(qo_dir, sizeof qo_dir, "qo-full-names");
        const char *const git_init[] = { "git", "init", "-b", "main", NULL };
        const char *const git_email[] = { "git", "config", "user.email", "test@mcode.dev", NULL };
        const char *const git_name[] = { "git", "config", "user.name", "Mcode Test", NULL };
        const char *const git_add[] = { "git", "add", "-A", NULL };
        const char *const git_commit[] = { "git", "commit", "-m", "initial", NULL };
        CHECK(run_git(qo_dir, git_init));
        CHECK(run_git(qo_dir, git_email));
        CHECK(run_git(qo_dir, git_name));

        static const char *const qo_files[] = {
            "ads.md",
            "app/build.gradle.kts",
            "app/src/ExtremelyLongAndroidActivityPresenterFactoryImplementationHelperContractProviderDelegateImpl.kt",
            "app/src/main/java/descargar/musica/mp3/gratis/music/downloader/free/download/allnew/MainActivity.kt",
            "app/src/main/java/descargar/musica/mp3/gratis/music/downloader/free/download/allnew/MusicDownloadService.kt",
            "app/src/main/java/descargar/musica/mp3/gratis/music/downloader/free/download/allnew/PlaylistDetailActivity.kt",
            "build.gradle.kts",
            "gradle/wrapper/gradle-wrapper.properties",
        };
        for (int fi = 0; fi < (int)(sizeof qo_files / sizeof qo_files[0]); ++fi) {
            CHECK(mcode_file_write(qo_dir, qo_files[fi], "// sample\n", 10, NULL, 0));
        }
        CHECK(run_git(qo_dir, git_add));
        CHECK(run_git(qo_dir, git_commit));

        mcode_project *qp = mcode_store_add_project(&h.mcode.store, qo_dir, "qo-full-names");
        CHECK(qp != NULL);
        char qp_id[MCODE_ID_MAX] = "";
        if (qp) snprintf(qp_id, sizeof qp_id, "%s", qp->id);
        mcode_thread *qt = qp ? mcode_store_add_thread(&h.mcode.store, qp,
                                                       "Quick Open layout check",
                                                       APP_AGENT_CLAUDE, "", false,
                                                       qo_dir, "") : NULL;
        CHECK(qt != NULL);
        char qt_id[MCODE_ID_MAX] = "";
        if (qt) {
            snprintf(qt_id, sizeof qt_id, "%s", qt->id);
            qt->is_draft = false;
            mcode_ui_select_thread(&h.mcode, qt->id);
        }
        int saved_tab_count = h.mcode.tab_count;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 4);

        mcode_ui_open_quick_open(&h.mcode, h.ui);
        step_frames(&h, 4);
        CHECK(h.mcode.quick_open_open && h.mcode.cached_project_file_count == 8);

        float fscale = (cui_theme_get(h.ui)->font_scale > 0.0f)
            ? cui_theme_get(h.ui)->font_scale : 1.0f;
        cui_id qo_dlg_id = cui_make_id(h.ui, "Quick Open File");
        cui_rect panel_r = cui_get_rect(h.ui, qo_dlg_id);
        cui_push_id_int(h.ui, (int)qo_dlg_id);
        cui_rect list_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-list"));
        CHECK(panel_r.w > 400.0f && list_r.x - panel_r.x <= 10.0f &&
              (panel_r.x + panel_r.w) - (list_r.x + list_r.w) <= 10.0f);
        int checked_root = 0, checked_deep = 0, checked_overlong = 0;
        for (int i = 0; i < h.mcode.cached_project_file_count; ++i) {
            const char *rel = h.mcode.cached_project_files[i];
            const char *slash = strrchr(rel, '/');
            const char *base = slash ? slash + 1 : rel;
            cui_push_id_int(h.ui, i);
            cui_rect row_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-row"));
            cui_rect name_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-name"));
            cui_rect dir_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-dir"));
            cui_pop_id(h.ui);

            float full_w = ceilf(cui_measure_text(h.ui, CUI_FONT_BODY, 13.0f * fscale,
                                                  base, -1).width * 4.0f) / 4.0f;
            CHECK(row_r.w > 400.0f && name_r.w > 20.0f);
            CHECK(name_r.x + name_r.w <= row_r.x + row_r.w - 7.5f);
            if (!slash) {
                /* Root file: full filename, no directory path */
                CHECK(name_r.w >= full_w - 0.5f);
                CHECK(dir_r.w == 0.0f);
                ++checked_root;
            } else if (full_w > row_r.w - 39.0f) {
                /* Filename wider than row: dir path hidden so filename gets full width */
                CHECK(dir_r.w == 0.0f);
                CHECK(name_r.w >= row_r.w - 42.0f);
                ++checked_overlong;
            } else {
                /* Nested file: full filename never shrunk, dir path sits to its right inside row */
                CHECK(name_r.w >= full_w - 0.5f);
                CHECK(dir_r.w > 20.0f);
                CHECK(dir_r.x >= name_r.x + name_r.w + 6.0f);
                CHECK(dir_r.x + dir_r.w <= row_r.x + row_r.w - 7.5f);
                ++checked_deep;
            }
        }
        cui_pop_id(h.ui);
        CHECK(checked_root == 2 && checked_deep == 5 && checked_overlong == 1);

        save_screenshot(&h, "143_quick_open_full_filenames_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        save_screenshot(&h, "144_quick_open_full_filenames_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Filtering & pressing Enter opens the full nested file path */
        type_text(&h, "PlaylistDetail");
        step_frames(&h, 2);
        press_key(&h, CUI_KEY_ENTER, 0);
        step_frames(&h, 2);
        CHECK(!h.mcode.quick_open_open);
        CHECK(h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count);
        if (h.mcode.active_tab >= 0 && h.mcode.active_tab < h.mcode.tab_count) {
            CHECK_STR(h.mcode.tabs[h.mcode.active_tab].rel_path,
                      "app/src/main/java/descargar/musica/mp3/gratis/music/downloader/free/download/allnew/PlaylistDetailActivity.kt");
        }
        /* Clicking outside on the scrim closes Quick Open (use scrim rect so Linux/Windows menu bar isn't hit) */
        mcode_ui_open_quick_open(&h.mcode, h.ui);
        step_frames(&h, 3);
        CHECK(h.mcode.quick_open_open);
        cui_rect scrim_r = cui_get_rect(h.ui, cui_make_id(h.ui, "qo-scrim"));
        CHECK(scrim_r.w > 200.0f && scrim_r.h > 200.0f);
        click_rect_center(&h, (cui_rect){ scrim_r.x + 12.0f, scrim_r.y + 12.0f, 1.0f, 1.0f });
        step_frames(&h, 3);
        CHECK(!h.mcode.quick_open_open);

        while (h.mcode.tab_count > saved_tab_count) {
            mcode_ui_close_inspector_tab(&h.mcode, h.mcode.tab_count - 1);
        }
        if (qt_id[0]) {
            CHECK(mcode_store_remove_thread(&h.mcode.store, qt_id));
        }
        if (qp_id[0]) {
            CHECK(mcode_store_remove_project(&h.mcode.store, qp_id));
            step_frames(&h, 2);
        }
    }

    /* Interactive test: Hover tooltips on buttons adapt to active theme, while hovering files in
     * Changes and Files panels shows no popover title (and Changes rows show inline +N -M stats). */
    {
        char tt_repo[MCODE_PATH_MAX];
        make_temp_dir(tt_repo, sizeof tt_repo, "tt-repo");
        const char *long_name = "very-long-filename-to-verify-no-files-panel-tooltip.txt";
        {
            const char *init_argv[] = { "git", "init", NULL };
            const char *name_argv[] = { "git", "config", "user.name", "Test User", NULL };
            const char *email_argv[] = { "git", "config", "user.email", "test@example.com", NULL };
            CHECK(run_git(tt_repo, init_argv));
            CHECK(run_git(tt_repo, name_argv));
            CHECK(run_git(tt_repo, email_argv));
            char f1[MCODE_PATH_MAX], f2[MCODE_PATH_MAX], f3[MCODE_PATH_MAX], f4[MCODE_PATH_MAX];
            snprintf(f1, sizeof f1, "%s/install-relay.sh", tt_repo);
            snprintf(f2, sizeof f2, "%s/main.c", tt_repo);
            snprintf(f3, sizeof f3, "%s/%s", tt_repo, long_name);
            snprintf(f4, sizeof f4, "%s/added.txt", tt_repo);
            write_text_file(f1, "#!/bin/sh\necho relay\necho extra\n");
            write_text_file(f2, "int a = 1;\nint b = 2;\nint main(void) { return a + b; }\n");
            write_text_file(f3, "truncated file row check\n");
            const char *add_argv[] = { "git", "add", ".", NULL };
            const char *commit_argv[] = { "git", "commit", "-m", "init", NULL };
            CHECK(run_git(tt_repo, add_argv));
            CHECK(run_git(tt_repo, commit_argv));
            /* main.c: +7 -2; install-relay.sh: -1 only; long_name: +1 -1 (truncated in Changes too); added.txt: +3 only */
            write_text_file(f1, "#!/bin/sh\necho relay\n");
            write_text_file(f2, "int a = 10;\nint b = 20;\nint c = 3;\nint d = 4;\nint e = 5;\nint f = 6;\nint g = 7;\nint main(void) { return a + b; }\n");
            write_text_file(f3, "truncated file row updated\n");
            write_text_file(f4, "one\ntwo\nthree\n");
        }

        h.chrome.settings_open = false;
        h.chrome.palette_open = false;
        h.mcode.store.show_diff_panel = true;
        h.mcode.store.changes_expanded = true;
        h.mcode.store.files_expanded = true;
        h.mcode.sidebar_commit_msg[0] = '\0';

        mcode_project *tp = mcode_store_add_project(&h.mcode.store, tt_repo, "tt-repo");
        CHECK(tp != NULL);
        char tp_id[MCODE_ID_MAX] = "";
        char tt_id[MCODE_ID_MAX] = "";
        if (tp) {
            snprintf(tp_id, sizeof tp_id, "%s", tp->id);
            mcode_thread *tth = mcode_store_add_thread(&h.mcode.store, tp,
                                                       "Tooltip Theme Check", APP_AGENT_CLAUDE,
                                                       "", false, tt_repo, "");
            CHECK(tth != NULL);
            if (tth) {
                snprintf(tt_id, sizeof tt_id, "%s", tth->id);
                tth->is_draft = false;
                mcode_ui_promote_project(&h.mcode, tp->id);
                mcode_ui_select_thread(&h.mcode, tth->id);
            }
        }
        mcode_ui_refresh_workspace_git(&h.mcode);
        step_frames(&h, 6);

        const cui_id k_tooltip_id = 0x7001718u;
        int chg_idx = -1, chg_long_idx = -1, chg_add_idx = -1, chg_rem_idx = -1;
        for (int i = 0; i < h.mcode.git_file_count; ++i) {
            if (h.mcode.git_files[i].staged) continue;
            if (strcmp(h.mcode.git_files[i].path, "main.c") == 0) chg_idx = i;
            if (strcmp(h.mcode.git_files[i].path, long_name) == 0) chg_long_idx = i;
            if (strcmp(h.mcode.git_files[i].path, "added.txt") == 0) chg_add_idx = i;
            if (strcmp(h.mcode.git_files[i].path, "install-relay.sh") == 0) chg_rem_idx = i;
        }
        CHECK(chg_idx >= 0 && chg_long_idx >= 0 && chg_add_idx >= 0 && chg_rem_idx >= 0);
        if (chg_idx >= 0) {
            CHECK(h.mcode.git_files[chg_idx].added == 7 && h.mcode.git_files[chg_idx].removed == 2);
        }
        if (chg_add_idx >= 0) {
            CHECK(h.mcode.git_files[chg_add_idx].added == 3 && h.mcode.git_files[chg_add_idx].removed == 0);
        }
        if (chg_rem_idx >= 0) {
            CHECK(h.mcode.git_files[chg_rem_idx].added == 0 && h.mcode.git_files[chg_rem_idx].removed == 1);
        }

        /* Hover Commit button tooltip across 4 themes and assert SURFACE_RAISED fill + >= 4.5 contrast. */
        app_theme_mode tip_themes[] = {
            APP_THEME_TOKYO_NIGHT,
            APP_THEME_DARK,
            APP_THEME_LIGHT,
            APP_THEME_SOLARIZED_LIGHT,
        };
        const char *tip_shots[] = {
            "145_tooltip_commit_tokyo_night.png",
            "146_tooltip_commit_dark.png",
            "147_tooltip_commit_light.png",
            "148_tooltip_commit_solarized_light.png",
        };
        cui_rect commit_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Commit###sc-primary-action"));
        CHECK(commit_r.w > 60.0f && commit_r.h >= 22.0f);
        if (commit_r.w > 60.0f) {
            for (size_t ti = 0; ti < sizeof tip_themes / sizeof tip_themes[0]; ++ti) {
                h.chrome.settings.appearance.theme_mode = tip_themes[ti];
                cui_input_mouse_move(h.ui, commit_r.x + commit_r.w * 0.5f, commit_r.y + commit_r.h * 0.5f);
                step_frames(&h, 52);
                cui_rect tip_r = cui_get_rect(h.ui, k_tooltip_id);
                CHECK(tip_r.w > 60.0f && tip_r.h >= 18.0f);
                CHECK(tip_r.y + tip_r.h <= commit_r.y + 4.0f);
                const cui_draw_data *dd = cui_get_draw_data(h.ui);
                CHECK(dd != NULL);
                if (dd && tip_r.w > 12.0f && tip_r.h > 10.0f) {
                    cui_sw_render(h.sw, dd, h.pixels, h.width, h.height, h.width * 4, CUI_SW_RGBA);
                    int sx = (int)floorf(tip_r.x + tip_r.w * 0.5f);
                    int sy = (int)floorf(tip_r.y + tip_r.h) - 3;
                    CHECK(sx >= 0 && sx < h.width && sy >= 0 && sy < h.height);
                    if (sx >= 0 && sx < h.width && sy >= 0 && sy < h.height) {
                        const uint8_t *px = h.pixels + ((size_t)sy * (size_t)h.width + (size_t)sx) * 4u;
                        cui_color want = cui_color_of(h.ui, CUI_COLOR_SURFACE_RAISED);
                        CHECK(abs((int)px[0] - (int)want.r) <= 8);
                        CHECK(abs((int)px[1] - (int)want.g) <= 8);
                        CHECK(abs((int)px[2] - (int)want.b) <= 8);
                    }
                    CHECK(rect_max_contrast(&h, tip_r) >= 4.5f);
                }
                save_screenshot(&h, tip_shots[ti]);
            }
        }

        /* Changes rows show +N -M only on hover and NO hover tooltip (even on warm hover or truncated names). */
        if (chg_idx >= 0 && chg_long_idx >= 0) {
            cui_push_id(h.ui, "chg");
            cui_push_id_int(h.ui, chg_idx);
            cui_rect chg_r = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
            cui_id fn_id = cui_make_id(h.ui, "fname");
            cui_id ds_id = cui_make_id(h.ui, "dstats");
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(chg_r.w > 60.0f && chg_r.h >= 16.0f);

            cui_push_id(h.ui, "chg");
            cui_push_id_int(h.ui, chg_long_idx);
            cui_rect chg_long_r = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
            cui_id long_ds_id = cui_make_id(h.ui, "dstats");
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(chg_long_r.w > 60.0f);

            /* Warm-hover directly from Commit button to truncated Changes row: no tooltip appears. */
            h.chrome.settings.appearance.theme_mode = APP_THEME_TOKYO_NIGHT;
            cui_input_mouse_move(h.ui, chg_long_r.x + chg_long_r.w * 0.35f, chg_long_r.y + chg_long_r.h * 0.5f);
            step_frames(&h, 3);
            cui_rect chg_long_ds = cui_get_rect(h.ui, long_ds_id);
            CHECK(chg_long_ds.w >= 20.0f);
            CHECK(chg_long_ds.x + chg_long_ds.w <= chg_long_r.x + chg_long_r.w - 10.0f);
            cui_rect warm_tip = cui_get_rect(h.ui, k_tooltip_id);
            CHECK(warm_tip.w == 0.0f || warm_tip.y + warm_tip.h <= commit_r.y + 8.0f);
            step_frames(&h, 105);
            CHECK(cui_get_rect(h.ui, k_tooltip_id).w == 0.0f);

            /* Hover normal Changes row (main.c, +7 -2): no file tooltip, inline stats appear. */
            cui_input_mouse_move(h.ui, chg_r.x + chg_r.w * 0.35f, chg_r.y + chg_r.h * 0.5f);
            step_frames(&h, 60);
            CHECK(cui_get_rect(h.ui, k_tooltip_id).w == 0.0f);
            cui_rect fn_r = cui_get_rect(h.ui, fn_id);
            cui_rect ds_r = cui_get_rect(h.ui, ds_id);
            CHECK(ds_r.w >= 20.0f && ds_r.h >= 10.0f);
            CHECK(ds_r.x >= fn_r.x + fn_r.w);
            CHECK(ds_r.x + ds_r.w <= chg_r.x + chg_r.w - 10.0f);

            save_screenshot(&h, "149_changes_hover_no_tooltip_dark.png");

            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 60);
            CHECK(cui_get_rect(h.ui, k_tooltip_id).w == 0.0f);
            save_screenshot(&h, "149b_changes_hover_no_tooltip_light.png");

            /* Hovering the Stage icon button on the Changes row STILL shows its button tooltip. */
            cui_push_id(h.ui, "chg");
            cui_push_id_int(h.ui, chg_idx);
            cui_rect stg_r = cui_get_rect(h.ui, cui_make_id(h.ui, "stgbtn"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(stg_r.w >= 16.0f && stg_r.h >= 16.0f);
            if (stg_r.w >= 16.0f) {
                cui_input_mouse_move(h.ui, stg_r.x + stg_r.w * 0.5f, stg_r.y + stg_r.h * 0.5f);
                step_frames(&h, 52);
                cui_rect btn_tip = cui_get_rect(h.ui, k_tooltip_id);
                CHECK(btn_tip.w > 50.0f && btn_tip.h >= 18.0f);
            }
        }

        /* Hovering normal and truncated files in Files panel must NOT show any tooltip (even on warm hover). */
        {
            cui_push_id(h.ui, "install-relay.sh");
            cui_rect file_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-row"));
            cui_pop_id(h.ui);
            cui_push_id(h.ui, long_name);
            cui_rect long_r = cui_get_rect(h.ui, cui_make_id(h.ui, "fs-row"));
            cui_pop_id(h.ui);
            CHECK(file_r.w > 60.0f && file_r.h >= 16.0f);
            CHECK(long_r.w > 60.0f && long_r.h >= 16.0f);
            CHECK(cui_measure_text(h.ui, CUI_FONT_BODY, 13.0f, long_name, -1).width > long_r.w);

            /* Warm-hover directly from Stage button to truncated file row: tooltip fades out and never re-appears. */
            h.chrome.settings.appearance.theme_mode = APP_THEME_TOKYO_NIGHT;
            cui_input_mouse_move(h.ui, long_r.x + long_r.w * 0.5f, long_r.y + long_r.h * 0.5f);
            step_frames(&h, 108);
            CHECK(cui_get_rect(h.ui, k_tooltip_id).w == 0.0f);

            /* Hover normal file row past delay: tooltip stays evicted. */
            cui_input_mouse_move(h.ui, file_r.x + file_r.w * 0.5f, file_r.y + file_r.h * 0.5f);
            step_frames(&h, 60);
            CHECK(cui_get_rect(h.ui, k_tooltip_id).w == 0.0f);
            save_screenshot(&h, "150_files_hover_no_tooltip_dark.png");

            /* Hover truncated file row in Light theme past passive delay: tooltip stays evicted. */
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            cui_input_mouse_move(h.ui, long_r.x + long_r.w * 0.5f, long_r.y + long_r.h * 0.5f);
            step_frames(&h, 60);
            CHECK(cui_get_rect(h.ui, k_tooltip_id).w == 0.0f);
            save_screenshot(&h, "151_files_hover_no_tooltip_light.png");
        }

        /* Hover Refresh Changes & Files button (shortcut keycap tooltip) */
        cui_rect branch_r = cui_get_rect(h.ui, cui_make_id(h.ui, "###sc-branch-btn"));
        if (branch_r.w > 20.0f && branch_r.h >= 20.0f) {
            /* Row layout: [branch btn] gap(2) [history 24px] gap(2) [refresh 24px] */
            float ref_x = branch_r.x + branch_r.w + 2.0f + 24.0f + 2.0f + 12.0f;
            float ref_y = branch_r.y + branch_r.h * 0.5f;
            h.chrome.settings.appearance.theme_mode = APP_THEME_TOKYO_NIGHT;
            cui_input_mouse_move(h.ui, ref_x, ref_y);
            step_frames(&h, 48);
            cui_rect tip_r = cui_get_rect(h.ui, k_tooltip_id);
            CHECK(tip_r.w > 120.0f && tip_r.h >= 18.0f);
            CHECK(rect_max_contrast(&h, tip_r) >= 4.5f);
            save_screenshot(&h, "152_tooltip_shortcut_tokyo_night.png");
        }

        /* Hover a button inside Settings modal to verify tooltip renders above modal dialogs */
        {
            h.chrome.settings.appearance.theme_mode = APP_THEME_TOKYO_NIGHT;
            h.chrome.settings_open = true;
            h.chrome.settings_section = SETTINGS_SECTION_GENERAL;
            step_frames(&h, 3);
            cui_id set_dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
            cui_push_id_int(h.ui, (int)set_dlg_id);
            cui_scroll_to(h.ui, "settings-page", 0.0f);
            cui_pop_id(h.ui);
            step_frames(&h, 5);
            cui_push_id_int(h.ui, (int)set_dlg_id);
            cui_rect page_r = cui_get_rect(h.ui, cui_make_id(h.ui, "settings-page"));
            cui_rect tok_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Create Token"));
            if (page_r.h > 80.0f && tok_r.y + tok_r.h > page_r.y + page_r.h - 8.0f) {
                cui_scroll_to(h.ui, "settings-page",
                              (tok_r.y + tok_r.h) - (page_r.y + page_r.h) + 24.0f);
            }
            cui_pop_id(h.ui);
            step_frames(&h, 5);
            cui_push_id_int(h.ui, (int)set_dlg_id);
            tok_r = cui_get_rect(h.ui, cui_make_id(h.ui, "Create Token"));
            cui_pop_id(h.ui);
            CHECK(tok_r.w > 60.0f && tok_r.h >= 20.0f);
            if (tok_r.w > 60.0f && tok_r.h >= 20.0f) {
                cui_input_mouse_move(h.ui, tok_r.x + tok_r.w * 0.5f, tok_r.y + tok_r.h * 0.5f);
                step_frames(&h, 48);
                cui_rect tip_r = cui_get_rect(h.ui, k_tooltip_id);
                CHECK(tip_r.w > 80.0f && tip_r.h >= 18.0f);
                CHECK(tip_r.y + tip_r.h <= tok_r.y + 4.0f);
                const cui_draw_data *dd = cui_get_draw_data(h.ui);
                if (dd && tip_r.w > 12.0f && tip_r.h > 10.0f) {
                    cui_sw_render(h.sw, dd, h.pixels, h.width, h.height, h.width * 4, CUI_SW_RGBA);
                    int sx = (int)floorf(tip_r.x + tip_r.w * 0.5f);
                    int sy = (int)floorf(tip_r.y + tip_r.h) - 3;
                    const uint8_t *px = h.pixels + ((size_t)sy * (size_t)h.width + (size_t)sx) * 4u;
                    cui_color want = cui_color_of(h.ui, CUI_COLOR_SURFACE_RAISED);
                    CHECK(abs((int)px[0] - (int)want.r) <= 8);
                    CHECK(abs((int)px[1] - (int)want.g) <= 8);
                    CHECK(abs((int)px[2] - (int)want.b) <= 8);
                    CHECK(rect_max_contrast(&h, tip_r) >= 4.5f);
                }
                save_screenshot(&h, "153_tooltip_modal_tokyo_night.png");
            }
            /* Escape still closes Settings cleanly while a tooltip is visible */
            press_key(&h, CUI_KEY_ESCAPE, 0);
            step_frames(&h, 3);
            CHECK(!h.chrome.settings_open);
        }

        /* Cleanup: clear hover so tooltip fades away, restore theme and remove temp project/thread */
        cui_input_mouse_leave(h.ui);
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 16);
        if (tt_id[0]) {
            CHECK(mcode_store_remove_thread(&h.mcode.store, tt_id));
        }
        if (tp_id[0]) {
            CHECK(mcode_store_remove_project(&h.mcode.store, tp_id));
            step_frames(&h, 2);
        }
    }

    /* Interactive test: Files panel project header hover shows search icon for content search across all files */
    {
        char sr_dir[MCODE_PATH_MAX];
        make_temp_dir(sr_dir, sizeof sr_dir, "fs-srch");
        char ferr[256] = "";
        const char *sr_readme = "# Demo\nLine 2 NEEDLE_ALL_FILES_42 in readme\n";
        const char *sr_app = "int run(void) {\n    /* NEEDLE_ALL_FILES_42 */\n    /* also NEEDLE_ALL_FILES_42 */\n    return 0;\n}\n";
        const char *sr_notes = "alpha\nbeta\ngamma NEEDLE_ALL_FILES_42\n";
        const char *sr_other = "nothing here\n";
        CHECK(mcode_file_write(sr_dir, "README.md", sr_readme, strlen(sr_readme), ferr, sizeof ferr));
        CHECK(mcode_file_write(sr_dir, "src/app.c", sr_app, strlen(sr_app), ferr, sizeof ferr));
        CHECK(mcode_file_write(sr_dir, "docs/notes.txt", sr_notes, strlen(sr_notes), ferr, sizeof ferr));
        CHECK(mcode_file_write(sr_dir, "other.txt", sr_other, strlen(sr_other), ferr, sizeof ferr));

        h.chrome.settings_open = false;
        h.chrome.palette_open = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        h.mcode.store.show_diff_panel = true;
        h.mcode.store.changes_expanded = true;
        h.mcode.store.files_expanded = true;
        h.mcode.project_search_open = false;
        h.mcode.project_search_query[0] = '\0';
        h.mcode.project_search_replace[0] = '\0';
        h.mcode.project_search_regex = false;
        h.mcode.project_search_case = false;
        /* Seed stale globs from another root to verify switching projects clears them */
        snprintf(h.mcode.project_search_root, sizeof h.mcode.project_search_root, "/stale/other");
        snprintf(h.mcode.project_search_include, sizeof h.mcode.project_search_include, "src/**");
        snprintf(h.mcode.project_search_exclude, sizeof h.mcode.project_search_exclude, "*.md");

        mcode_project *sp = mcode_store_add_project(&h.mcode.store, sr_dir, "fs-srch-project");
        CHECK(sp != NULL);
        char sp_id[MCODE_ID_MAX] = "";
        char st_id[MCODE_ID_MAX] = "";
        if (sp) {
            snprintf(sp_id, sizeof sp_id, "%s", sp->id);
            mcode_thread *sth = mcode_store_add_thread(&h.mcode.store, sp,
                                                       "Files Header Search", APP_AGENT_CLAUDE,
                                                       "", false, sr_dir, "");
            CHECK(sth != NULL);
            if (sth) {
                snprintf(st_id, sizeof st_id, "%s", sth->id);
                sth->is_draft = false;
                mcode_ui_promote_project(&h.mcode, sp->id);
                mcode_ui_select_thread(&h.mcode, sth->id);
            }
        }
        mcode_ui_refresh_workspace_git(&h.mcode);
        cui_input_mouse_leave(h.ui);
        step_frames(&h, 6);

        cui_rect row_r = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-proj-row"));
        cui_rect hdr_idle = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-proj-hdr"));
        CHECK(row_r.w > 160.0f && row_r.h >= 20.0f);
        CHECK(hdr_idle.w > 120.0f && hdr_idle.h >= 16.0f);

        /* Hover project name -> search icon and sibling actions appear inside the row */
        if (hdr_idle.w > 120.0f) {
            cui_input_mouse_move(h.ui, hdr_idle.x + 24.0f, hdr_idle.y + hdr_idle.h * 0.5f);
            step_frames(&h, 3);
            cui_rect hdr_hov = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-proj-hdr"));
            cui_rect srch_r = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-search"));
            cui_rect ref_r = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-refresh"));
            CHECK(hdr_hov.w < hdr_idle.w - 80.0f);
            CHECK(srch_r.w >= 20.0f && srch_r.h >= 20.0f);
            CHECK(srch_r.x >= hdr_hov.x + hdr_hov.w);
            CHECK(ref_r.x + ref_r.w <= row_r.x + row_r.w + 1.0f);

            /* Moving across the 2px gap between project name and search icon keeps hover active */
            cui_input_mouse_move(h.ui, srch_r.x - 1.0f, srch_r.y + srch_r.h * 0.5f);
            step_frames(&h, 2);
            cui_rect hdr_gap = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-proj-hdr"));
            CHECK(hdr_gap.w < hdr_idle.w - 80.0f);

            /* Hover search icon and verify tooltip + dark/light visuals */
            const cui_id k_tooltip_id = 0x7001718u;
            cui_input_mouse_move(h.ui, srch_r.x + srch_r.w * 0.5f, srch_r.y + srch_r.h * 0.5f);
            step_frames(&h, 48);
            cui_rect tip_r = cui_get_rect(h.ui, k_tooltip_id);
            CHECK(tip_r.w > 100.0f && tip_r.h >= 18.0f);
            CHECK(rect_max_contrast(&h, tip_r) >= 4.5f);
            save_screenshot(&h, "154_files_hdr_search_hover_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 4);
            save_screenshot(&h, "155_files_hdr_search_hover_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Click search icon -> opens Search tab in right sidebar (non-modal), focuses query */
            click_rect_center(&h, srch_r);
            step_frames(&h, 3);
            CHECK(h.mcode.project_search_open);
            CHECK(h.mcode.project_search_active);
            CHECK(!mcode_ui_any_modal_open(&h.mcode));
            CHECK_STR(h.mcode.project_search_include, "");
            CHECK_STR(h.mcode.project_search_exclude, "");

            cui_rect rs_tabs_r = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-bar"));
            cui_rect rs_files_r = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-files"));
            cui_rect rs_srch_r = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-search"));
            cui_rect rs_srch_x = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-search-x"));
            CHECK(rs_tabs_r.w > 160.0f && rs_tabs_r.h >= 28.0f);
            CHECK(rs_files_r.w > 40.0f && rs_srch_r.w > 45.0f && rs_srch_x.w >= 18.0f);

            type_text(&h, "NEEDLE_ALL_FILES_42");
            press_key(&h, CUI_KEY_ENTER, 0);
            step_frames(&h, 3);
            CHECK(h.mcode.project_search_err[0] == '\0');
            CHECK(h.mcode.project_search_hit_count == 4);
            bool saw_readme = false, saw_app = false, saw_notes = false;
            for (int i = 0; i < h.mcode.project_search_hit_count; ++i) {
                const char *rp = h.mcode.project_search_hits[i].rel_path;
                if (strcmp(rp, "README.md") == 0) saw_readme = true;
                else if (strcmp(rp, "src/app.c") == 0) saw_app = true;
                else if (strcmp(rp, "docs/notes.txt") == 0) saw_notes = true;
            }
            CHECK(saw_readme && saw_app && saw_notes);

            /* Click hit 0 -> opens file in center editor, highlights & selects matched word */
            if (h.mcode.project_search_hit_count == 4) {
                char hit_paths[4][512];
                int hit_lines[4];
                for (int i = 0; i < 4; ++i) {
                    snprintf(hit_paths[i], sizeof hit_paths[i], "%s",
                             h.mcode.project_search_hits[i].rel_path);
                    hit_lines[i] = h.mcode.project_search_hits[i].line;
                }
                cui_push_id_int(h.ui, 0);
                cui_rect hit_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ps-hit"));
                cui_pop_id(h.ui);
                CHECK(hit_r.w > 100.0f && hit_r.h >= 18.0f);
                if (hit_r.w > 100.0f) {
                    click_rect_center(&h, hit_r);
                    step_frames(&h, 3);
                    CHECK(h.mcode.project_search_open && h.mcode.project_search_active);
                    CHECK(h.mcode.project_search_selected == 0);
                    CHECK(h.mcode.active_tab >= 0);
                    if (h.mcode.active_tab >= 0) {
                        const mcode_inspector_tab *t = &h.mcode.tabs[h.mcode.active_tab];
                        CHECK_STR(t->rel_path, hit_paths[0]);
                        CHECK(t->editor_line == hit_lines[0]);
                        int a = t->editor_anchor < t->editor_cursor ? t->editor_anchor : t->editor_cursor;
                        int b = t->editor_anchor > t->editor_cursor ? t->editor_anchor : t->editor_cursor;
                        CHECK(t->text != NULL && b - a == (int)strlen("NEEDLE_ALL_FILES_42") &&
                              strncmp(t->text + a, "NEEDLE_ALL_FILES_42", (size_t)(b - a)) == 0);
                    }
                }

                /* Save screenshots with active & secondary match highlights in live editor */
                save_screenshot(&h, "156_files_hdr_search_results_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 3);
                save_screenshot(&h, "157_files_hdr_search_results_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* Navigate between results with Next button, Down arrow, and Prev button */
                cui_rect next_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ps-next"));
                cui_rect prev_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ps-prev"));
                CHECK(next_r.w >= 20.0f && prev_r.w >= 20.0f);
                click_rect_center(&h, next_r);
                step_frames(&h, 3);
                CHECK(h.mcode.project_search_selected == 1);
                if (h.mcode.active_tab >= 0) {
                    const mcode_inspector_tab *t = &h.mcode.tabs[h.mcode.active_tab];
                    CHECK_STR(t->rel_path, hit_paths[1]);
                    CHECK(t->editor_line == hit_lines[1]);
                    int a = t->editor_anchor < t->editor_cursor ? t->editor_anchor : t->editor_cursor;
                    int b = t->editor_anchor > t->editor_cursor ? t->editor_anchor : t->editor_cursor;
                    CHECK(t->text != NULL && b - a == (int)strlen("NEEDLE_ALL_FILES_42") &&
                          strncmp(t->text + a, "NEEDLE_ALL_FILES_42", (size_t)(b - a)) == 0);
                }

                press_key(&h, CUI_KEY_DOWN, 0);
                step_frames(&h, 3);
                CHECK(h.mcode.project_search_selected == 2);
                if (h.mcode.active_tab >= 0) {
                    const mcode_inspector_tab *t = &h.mcode.tabs[h.mcode.active_tab];
                    CHECK_STR(t->rel_path, hit_paths[2]);
                    CHECK(t->editor_line == hit_lines[2]);
                    int a = t->editor_anchor < t->editor_cursor ? t->editor_anchor : t->editor_cursor;
                    int b = t->editor_anchor > t->editor_cursor ? t->editor_anchor : t->editor_cursor;
                    CHECK(t->text != NULL && b - a == (int)strlen("NEEDLE_ALL_FILES_42") &&
                          strncmp(t->text + a, "NEEDLE_ALL_FILES_42", (size_t)(b - a)) == 0);
                }

                click_rect_center(&h, prev_r);
                step_frames(&h, 3);
                CHECK(h.mcode.project_search_selected == 1);
                if (h.mcode.active_tab >= 0) {
                    const mcode_inspector_tab *t = &h.mcode.tabs[h.mcode.active_tab];
                    CHECK_STR(t->rel_path, hit_paths[1]);
                    CHECK(t->editor_line == hit_lines[1]);
                }

                /* Switch between Files and Search tabs without losing search results */
                click_rect_center(&h, rs_files_r);
                step_frames(&h, 2);
                CHECK(h.mcode.project_search_open && !h.mcode.project_search_active);
                click_rect_center(&h, rs_srch_r);
                step_frames(&h, 2);
                CHECK(h.mcode.project_search_open && h.mcode.project_search_active);
                CHECK(h.mcode.project_search_hit_count == 4);

                /* Close Search tab via its close button */
                click_rect_center(&h, rs_srch_x);
                step_frames(&h, 2);
                CHECK(!h.mcode.project_search_open && !h.mcode.project_search_active);

                /* Reopen via shortcut while right sidebar is hidden -> shows sidebar & Search tab */
                h.mcode.store.show_diff_panel = false;
                step_frames(&h, 2);
                press_key(&h, CUI_KEY_G, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
                step_frames(&h, 3);
                CHECK(h.mcode.store.show_diff_panel);
                CHECK(h.mcode.project_search_open && h.mcode.project_search_active);
                press_key(&h, CUI_KEY_ESCAPE, 0);
                step_frames(&h, 2);
                CHECK(!h.mcode.project_search_open && !h.mcode.project_search_active);
            }
        }

        /* Cleanup: close inspector tabs, reset search state, remove temp project/thread */
        mcode_ui_close_inspector(&h.mcode);
        h.mcode.project_search_open = false;
        h.mcode.project_search_active = false;
        h.mcode.project_search_show_replace = false;
        h.mcode.project_search_show_filters = false;
        h.mcode.project_search_selected = -1;
        h.mcode.project_search_query[0] = '\0';
        h.mcode.project_search_last_query[0] = '\0';
        h.mcode.project_search_err[0] = '\0';
        h.mcode.project_search_status[0] = '\0';
        h.mcode.project_search_hit_count = 0;
        cui_input_mouse_leave(h.ui);
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 16);
        if (st_id[0]) {
            CHECK(mcode_store_remove_thread(&h.mcode.store, st_id));
        }
        if (sp_id[0]) {
            CHECK(mcode_store_remove_project(&h.mcode.store, sp_id));
            step_frames(&h, 2);
        }
    }

    /* Interactive test: Android Emulator Preview right sidebar tab (Files / Search / Android) */
    {
        char old_adb[1024] = "", old_emu[1024] = "", old_gdir[1024] = "", old_avd_home[1024] = "";
        const char *ea = getenv("MCODE_ANDROID_ADB");
        const char *ee = getenv("MCODE_ANDROID_EMULATOR");
        const char *eg = getenv("MCODE_ANDROID_GRPC_DIR");
        const char *eah = getenv("MCODE_ANDROID_AVD_HOME");
        if (ea) snprintf(old_adb, sizeof old_adb, "%s", ea);
        if (ee) snprintf(old_emu, sizeof old_emu, "%s", ee);
        if (eg) snprintf(old_gdir, sizeof old_gdir, "%s", eg);
        if (eah) snprintf(old_avd_home, sizeof old_avd_home, "%s", eah);
        char saved_sdk_setting[APP_CLI_PATH_MAX] = "";
        snprintf(saved_sdk_setting, sizeof saved_sdk_setting, "%s",
                 h.chrome.settings.mcode.android_sdk_path);
        h.chrome.settings.mcode.android_sdk_path[0] = '\0';

        float saved_diff_ratio = h.mcode.store.diff_ratio;
        h.chrome.settings_open = false;
        h.chrome.palette_open = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        h.mcode.store.show_diff_panel = true;
        h.mcode.project_search_open = false;
        h.mcode.project_search_active = false;
        h.mcode.emulator_open = false;
        h.mcode.emulator_active = false;

        /* 1. Missing SDK state via Cmd/Ctrl+Shift+M (no topbar phone icon) */
#ifdef _WIN32
        _putenv_s("MCODE_ANDROID_ADB", "__disabled__");
        _putenv_s("MCODE_ANDROID_EMULATOR", "__disabled__");
        _putenv_s("MCODE_ANDROID_GRPC_DIR", "__disabled__");
#else
        setenv("MCODE_ANDROID_ADB", "__disabled__", 1);
        setenv("MCODE_ANDROID_EMULATOR", "__disabled__", 1);
        setenv("MCODE_ANDROID_GRPC_DIR", "__disabled__", 1);
#endif
        step_frames(&h, 2);
        {
            /* Verify topbar Android phone icon is removed: Actions sits directly left of Terminal */
            cui_rect act_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tb-actions"));
            cui_rect term_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tb-terminal"));
            CHECK(act_r.w >= 24.0f && term_r.w >= 24.0f);
            CHECK(term_r.x - (act_r.x + act_r.w) < 12.0f);
        }
        press_key(&h, CUI_KEY_M, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
        for (int i = 0; i < 40; ++i) {
            step_frame(&h);
            cui_rect ns_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-no-sdk"));
            if (ns_r.w > 100.0f && ns_r.h > 40.0f) break;
            ui_sleep_ms(15);
        }
        CHECK(h.mcode.emulator_open && h.mcode.emulator_active);
        CHECK(cui_get_rect(h.ui, cui_make_id(h.ui, "an-no-sdk")).w > 100.0f);
        save_screenshot(&h, "135a_android_no_sdk_dark.png");

        /* Clicking "Configure SDK" jumps straight to Settings -> General -> Android SDK */
        cui_rect cfg_sdk_r = cui_get_rect(h.ui, cui_make_id(h.ui, "###an-btn-sdk-settings"));
        CHECK(cfg_sdk_r.w > 60.0f && cfg_sdk_r.h > 18.0f);
        click_rect_center(&h, cfg_sdk_r);
        step_frames(&h, 8);
        CHECK(h.chrome.settings_open && h.chrome.settings_section == SETTINGS_SECTION_GENERAL);
        {
            cui_id set_dlg_id = cui_make_id(h.ui, "Settings") ^ 0xD1A106u;
            cui_push_id_int(h.ui, (int)set_dlg_id);
            cui_rect sdk_inp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "android-sdk-path"));
            cui_pop_id(h.ui);
            CHECK(sdk_inp_r.w > 120.0f && sdk_inp_r.h >= 24.0f);
        }
        save_screenshot(&h, "135g_android_sdk_settings_dark.png");
        h.chrome.settings_open = false;
        step_frames(&h, 3);

        /* 2. Mock Android SDK (with system-images & skins), AVD list, live preview, APK, Logcat, AVD creation */
        char an_dir[MCODE_PATH_MAX];
        make_temp_dir(an_dir, sizeof an_dir, "anui");
        char raw_path[MCODE_PATH_MAX], log_path[MCODE_PATH_MAX], mode_path[MCODE_PATH_MAX];
        char mock_adb[MCODE_PATH_MAX], mock_emu[MCODE_PATH_MAX];
        char mock_sdk[MCODE_PATH_MAX], mock_avd_home[MCODE_PATH_MAX];
        char mock_apk[MCODE_PATH_MAX], mock_xapk[MCODE_PATH_MAX], mock_txt[MCODE_PATH_MAX];
        char mock_img[MCODE_PATH_MAX], mock_vid[MCODE_PATH_MAX], mock_aud[MCODE_PATH_MAX];
        snprintf(raw_path, sizeof raw_path, "%s/screen.raw", an_dir);
        snprintf(log_path, sizeof log_path, "%s/adb.log", an_dir);
        snprintf(mode_path, sizeof mode_path, "%s/mode.txt", an_dir);
        snprintf(mock_sdk, sizeof mock_sdk, "%s/sdk", an_dir);
        snprintf(mock_avd_home, sizeof mock_avd_home, "%s/avds", an_dir);
        snprintf(mock_apk, sizeof mock_apk, "%s/demo-app.apk", an_dir);
        snprintf(mock_xapk, sizeof mock_xapk, "%s/demo-bundle.xapk", an_dir);
        snprintf(mock_txt, sizeof mock_txt, "%s/drop-note.txt", an_dir);
        snprintf(mock_img, sizeof mock_img, "%s/sample.png", an_dir);
        snprintf(mock_vid, sizeof mock_vid, "%s/clip.mp4", an_dir);
        snprintf(mock_aud, sizeof mock_aud, "%s/sound.mp3", an_dir);
        {
            char d1[MCODE_PATH_MAX], d2[MCODE_PATH_MAX], dsk[MCODE_PATH_MAX];
            char s1[MCODE_PATH_MAX], s2[MCODE_PATH_MAX], sk[MCODE_PATH_MAX];
            snprintf(d1, sizeof d1, "%s/system-images/android-35/google_apis_playstore/arm64-v8a", mock_sdk);
            snprintf(d2, sizeof d2, "%s/system-images/android-34/google_apis/x86_64", mock_sdk);
            snprintf(dsk, sizeof dsk, "%s/skins/pixel_9", mock_sdk);
            CHECK(mcode_mkdir_p(d1));
            CHECK(mcode_mkdir_p(d2));
            CHECK(mcode_mkdir_p(dsk));
            snprintf(s1, sizeof s1, "%s/system.img", d1);
            snprintf(s2, sizeof s2, "%s/source.properties", d2);
            snprintf(sk, sizeof sk, "%s/layout", dsk);
            write_text_file(s1, "img");
            write_text_file(s2, "Pkg.Revision=1\n");
            write_text_file(sk, "corner_radius 132\n");
            write_text_file(mock_apk, "PK\x03\x04");
            CHECK(write_ui_test_xapk(mock_xapk));
            write_text_file(mock_txt, "hello drop\n");
            unsigned char px2[2 * 2 * 4] = {
                255, 0, 0, 255,   0, 255, 0, 255,
                0, 0, 255, 255,   255, 255, 255, 255,
            };
            CHECK(cui_write_png(mock_img, px2, 2, 2, 8));
            write_text_file(mock_vid, "MP4DATA");
            write_text_file(mock_aud, "MP3DATA");
        }
        snprintf(h.chrome.settings.mcode.android_sdk_path,
                 sizeof h.chrome.settings.mcode.android_sdk_path, "%s", mock_sdk);
#ifdef _WIN32
        _putenv_s("MCODE_ANDROID_AVD_HOME", mock_avd_home);
        snprintf(mock_adb, sizeof mock_adb, "%s/adb.cmd", an_dir);
        snprintf(mock_emu, sizeof mock_emu, "%s/emu.cmd", an_dir);
#else
        setenv("MCODE_ANDROID_AVD_HOME", mock_avd_home, 1);
        snprintf(mock_adb, sizeof mock_adb, "%s/adb.sh", an_dir);
        snprintf(mock_emu, sizeof mock_emu, "%s/emu.sh", an_dir);
#endif

        /* Synthesize a crisp 360x640 Android app screen raw screencap (16-byte header + RGBA8888) */
        {
            enum { SW = 360, SH = 640 };
            size_t rsz = 16 + (size_t)SW * (size_t)SH * 4u;
            unsigned char *raw = (unsigned char *)calloc(1, rsz);
            CHECK(raw != NULL);
            if (raw) {
                raw[0] = (unsigned char)(SW & 0xFF); raw[1] = (unsigned char)((SW >> 8) & 0xFF);
                raw[4] = (unsigned char)(SH & 0xFF); raw[5] = (unsigned char)((SH >> 8) & 0xFF);
                raw[8] = 1; /* PIXEL_FORMAT_RGBA_8888 */
                unsigned char *px = raw + 16;
                for (int y = 0; y < SH; ++y) {
                    for (int x = 0; x < SW; ++x) {
                        unsigned char r = 18, g = 21, b = 28;
                        if (y < 36) { r = 13; g = 16; b = 22; } /* status bar */
                        else if (y < 92) { r = 24; g = 30; b = 42; } /* app bar */
                        else if (y >= 112 && y < 232 && x >= 20 && x < SW - 20) {
                            /* hero card gradient */
                            r = (unsigned char)(38 + (x * 42) / SW);
                            g = (unsigned char)(92 + (y - 112) / 2);
                            b = (unsigned char)(215 - (x * 35) / SW);
                        } else if (y >= 252 && y < 332 && x >= 20 && x < SW - 20) {
                            r = 28; g = 33; b = 44;
                        } else if (y >= 348 && y < 428 && x >= 20 && x < SW - 20) {
                            r = 28; g = 33; b = 44;
                        } else if (y >= 444 && y < 524 && x >= 20 && x < SW - 20) {
                            r = 28; g = 33; b = 44;
                        } else if (y >= 544 && y < 596 && x >= SW - 76 && x < SW - 24) {
                            r = 52; g = 184; b = 132; /* FAB */
                        } else if (y >= 618 && y < 624 && x >= 120 && x < 240) {
                            r = 165; g = 175; b = 192; /* gesture pill */
                        }
                        size_t off = ((size_t)y * (size_t)SW + (size_t)x) * 4u;
                        px[off + 0] = r; px[off + 1] = g; px[off + 2] = b; px[off + 3] = 255;
                    }
                }
                FILE *rf = fopen(raw_path, "wb");
                CHECK(rf != NULL);
                if (rf) {
                    CHECK(fwrite(raw, 1, rsz, rf) == rsz);
                    fclose(rf);
                }
                free(raw);
            }
        }

        /* Start in "avds" mode (0 running devices, 2 AVDs); creating mode_path switches to live */
        (void)remove(mode_path);
        {
            FILE *af = fopen(mock_adb, "wb");
            CHECK(af != NULL);
            if (af) {
#ifdef _WIN32
                char mode_win[MCODE_PATH_MAX], raw_win[MCODE_PATH_MAX], log_win[MCODE_PATH_MAX];
                snprintf(mode_win, sizeof mode_win, "%s", mode_path);
                snprintf(raw_win, sizeof raw_win, "%s", raw_path);
                snprintf(log_win, sizeof log_win, "%s", log_path);
                for (char *p = mode_win; *p; ++p) if (*p == '/') *p = '\\';
                for (char *p = raw_win; *p; ++p) if (*p == '/') *p = '\\';
                for (char *p = log_win; *p; ++p) if (*p == '/') *p = '\\';
                fprintf(af,
                        "@echo off\r\n"
                        "if \"%%~1\"==\"devices\" goto :do_devices\r\n"
                        "if \"%%~3\"==\"emu\" if \"%%~4\"==\"avd\" goto :do_emu_avd\r\n"
                        "if \"%%~3\"==\"shell\" if \"%%~4\"==\"dumpsys\" goto :do_dumpsys\r\n"
                        "if \"%%~3\"==\"exec-out\" goto :do_screencap\r\n"
                        "if \"%%~3\"==\"install\" goto :do_install\r\n"
                        "if \"%%~3\"==\"install-multiple\" goto :do_install\r\n"
                        "if \"%%~3\"==\"logcat\" goto :do_logcat\r\n"
                        ">> \"%s\" echo %%~1 %%~2 %%~3 %%~4 %%~5 %%~6 %%~7 %%~8 %%~9\r\n"
                        "exit /b 0\r\n"
                        ":do_devices\r\n"
                        "echo List of devices attached\r\n"
                        "if exist \"%s\" echo emulator-5554\tdevice model:sdk_gphone64_arm64\r\n"
                        "exit /b 0\r\n"
                        ":do_emu_avd\r\n"
                        "echo Pixel_10a\r\n"
                        "echo OK\r\n"
                        "exit /b 0\r\n"
                        ":do_dumpsys\r\n"
                        "echo DisplayDeviceInfo{roundedCorners RoundedCorners{[RoundedCorner{position=TopLeft, radius=36}, RoundedCorner{position=TopRight, radius=36}, RoundedCorner{position=BottomRight, radius=36}, RoundedCorner{position=BottomLeft, radius=36}]}}\r\n"
                        "exit /b 0\r\n"
                        ":do_screencap\r\n"
                        "type \"%s\"\r\n"
                        "exit /b 0\r\n"
                        ":do_install\r\n"
                        ">> \"%s\" echo %%*\r\n"
                        "echo Performing Streamed Install\r\n"
                        "echo Success\r\n"
                        "exit /b 0\r\n"
                        ":do_logcat\r\n"
                        "echo 12-22 17:15:01.012 I/ActivityTaskManager( 1042): Displayed com.demo/.MainActivity +142ms\r\n"
                        "echo 12-22 17:15:01.184 D/OkHttp( 2201): GET https://api.example.dev/v1/feed 200 OK\r\n"
                        "echo 12-22 17:15:01.310 W/ComposeUI( 2201): Skipped 3 frames on main thread\r\n"
                        "echo 12-22 17:15:01.490 E/AuthRepo( 2201): Token refresh failed: HTTP 401\r\n"
                        "echo 12-22 17:15:01.550 E/AndroidRuntime( 2201): at com.google.android.gms.internal.measurement.zzkx.run(com.google.android.gms:play-services-measurement-impl@@21.5.0:142)\r\n"
                        "echo 12-22 17:15:01.602 I/McodeApp( 2201): Ready for interaction\r\n"
                        "exit /b 0\r\n",
                        log_win, mode_win, raw_win, log_win);
#else
                fprintf(af,
                        "#!/bin/sh\n"
                        "if [ \"$1\" = \"devices\" ]; then\n"
                        "  printf 'List of devices attached\\n'\n"
                        "  if [ -f '%s' ]; then\n"
                        "    printf 'emulator-5554\\tdevice model:sdk_gphone64_arm64\\n'\n"
                        "  fi\n"
                        "  exit 0\n"
                        "fi\n"
                        "if [ \"$3\" = \"emu\" ] && [ \"$4\" = \"avd\" ]; then\n"
                        "  printf 'Pixel_10a\\nOK\\n'\n"
                        "  exit 0\n"
                        "fi\n"
                        "if [ \"$3\" = \"shell\" ] && [ \"$4\" = \"dumpsys\" ]; then\n"
                        "  printf 'DisplayDeviceInfo{roundedCorners RoundedCorners{[RoundedCorner{position=TopLeft, radius=36}, RoundedCorner{position=TopRight, radius=36}, RoundedCorner{position=BottomRight, radius=36}, RoundedCorner{position=BottomLeft, radius=36}]}}\\n'\n"
                        "  exit 0\n"
                        "fi\n"
                        "if [ \"$3\" = \"exec-out\" ] && [ \"$4\" = \"screencap\" ]; then\n"
                        "  cat '%s'\n"
                        "  exit 0\n"
                        "fi\n"
                        "if [ \"$3\" = \"install\" ] || [ \"$3\" = \"install-multiple\" ]; then\n"
                        "  echo \"$@\" >> '%s'\n"
                        "  printf 'Performing Streamed Install\\nSuccess\\n'\n"
                        "  exit 0\n"
                        "fi\n"
                        "if [ \"$3\" = \"logcat\" ]; then\n"
                        "  printf '12-22 17:15:01.012 I/ActivityTaskManager( 1042): Displayed com.demo/.MainActivity +142ms\\n'\n"
                        "  printf '12-22 17:15:01.184 D/OkHttp( 2201): GET https://api.example.dev/v1/feed 200 OK\\n'\n"
                        "  printf '12-22 17:15:01.310 W/ComposeUI( 2201): Skipped 3 frames on main thread\\n'\n"
                        "  printf '12-22 17:15:01.490 E/AuthRepo( 2201): Token refresh failed: HTTP 401\\n'\n"
                        "  printf '12-22 17:15:01.550 E/AndroidRuntime( 2201): at com.google.android.gms.internal.measurement.zzkx.run(com.google.android.gms:play-services-measurement-impl@@21.5.0:142)\\n'\n"
                        "  printf '12-22 17:15:01.602 I/McodeApp( 2201): Ready for interaction\\n'\n"
                        "  exit 0\n"
                        "fi\n"
                        "echo \"$@\" >> '%s'\n"
                        "exit 0\n",
                        mode_path, raw_path, log_path, log_path);
#endif
                fclose(af);
#ifndef _WIN32
                chmod(mock_adb, 0755);
#endif
            }
            FILE *ef = fopen(mock_emu, "wb");
            CHECK(ef != NULL);
            if (ef) {
#ifdef _WIN32
                fprintf(ef,
                        "@echo off\r\n"
                        "if \"%%~1\"==\"-list-avds\" (\r\n"
                        "  echo Pixel_10a\r\n"
                        "  echo Medium_Phone_API_35\r\n"
                        "  exit /b 0\r\n"
                        ")\r\n"
                        "exit /b 0\r\n");
#else
                fprintf(ef,
                        "#!/bin/sh\n"
                        "if [ \"$1\" = \"-list-avds\" ]; then\n"
                        "  printf 'Pixel_10a\\nMedium_Phone_API_35\\n'\n"
                        "fi\n"
                        "exit 0\n");
#endif
                fclose(ef);
#ifndef _WIN32
                chmod(mock_emu, 0755);
#endif
            }
        }

#ifdef _WIN32
        _putenv_s("MCODE_ANDROID_ADB", mock_adb);
        _putenv_s("MCODE_ANDROID_EMULATOR", mock_emu);
#else
        setenv("MCODE_ANDROID_ADB", mock_adb, 1);
        setenv("MCODE_ANDROID_EMULATOR", mock_emu, 1);
#endif
        /* Toolbar refresh icon is removed; trigger refresh via device picker popover ("Rescan Devices & AVDs") */
        CHECK(cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-refresh")).w == 0.0f);
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-dev-picker")));
        step_frames(&h, 2);
        CHECK(cui_popover_is_open(h.ui, "an-dev-pop"));
        /* Async discovery can insert AVD/device rows above an-pop-refresh mid-click; re-read if still open. */
        for (int tries = 0; tries < 3 && cui_popover_is_open(h.ui, "an-dev-pop"); ++tries) {
            cui_id pop_id = cui_make_id(h.ui, "an-dev-pop");
            cui_push_id_int(h.ui, (int)pop_id);
            cui_rect pop_ref_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-pop-refresh"));
            cui_pop_id(h.ui);
            CHECK(pop_ref_r.w > 100.0f && pop_ref_r.h > 18.0f);
            click_rect_center(&h, pop_ref_r);
            step_frames(&h, 2);
        }
        CHECK(!cui_popover_is_open(h.ui, "an-dev-pop"));

        cui_rect avd0_r = { 0 };
        for (int i = 0; i < 100; ++i) {
            step_frame(&h);
            get_indexed_id(h.ui, 0, "an-avd-card", &avd0_r);
            if (avd0_r.w > 100.0f && avd0_r.h > 28.0f) break;
            ui_sleep_ms(20);
        }
        CHECK(avd0_r.w > 100.0f && avd0_r.h > 28.0f);
        save_screenshot(&h, "135b_android_avd_list_dark.png");

        /* Switch mock adb to live connected emulator + stream frame */
        {
            FILE *mf = fopen(mode_path, "wb");
            CHECK(mf != NULL);
            if (mf) { fputs("live\n", mf); fclose(mf); }
        }
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-dev-picker")));
        step_frames(&h, 2);
        CHECK(cui_popover_is_open(h.ui, "an-dev-pop"));
        for (int tries = 0; tries < 3 && cui_popover_is_open(h.ui, "an-dev-pop"); ++tries) {
            cui_id pop_id = cui_make_id(h.ui, "an-dev-pop");
            cui_push_id_int(h.ui, (int)pop_id);
            cui_rect pop_ref_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-pop-refresh"));
            cui_pop_id(h.ui);
            CHECK(pop_ref_r.w > 100.0f && pop_ref_r.h > 18.0f);
            click_rect_center(&h, pop_ref_r);
            step_frames(&h, 2);
        }
        CHECK(!cui_popover_is_open(h.ui, "an-dev-pop"));
        cui_rect vp_r = { 0 };
        for (int i = 0; i < 240; ++i) {
            step_frame(&h);
            vp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-viewport"));
            if (mcode_ui_android_is_connected(&h.mcode) && vp_r.w > 120.0f && vp_r.h > 200.0f) break;
            ui_sleep_ms(25);
        }
        CHECK(mcode_ui_android_is_connected(&h.mcode));
        CHECK(vp_r.w > 120.0f && vp_r.h > 200.0f);

        /* Open Search tab too so Files + Search + Android tabs all render in rs-tab-bar */
        press_key(&h, CUI_KEY_G, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
        step_frames(&h, 2);
        CHECK(h.mcode.project_search_open && h.mcode.project_search_active && !h.mcode.emulator_active);

        cui_rect tab_bar_r = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-bar"));
        cui_rect tab_files_r = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-files"));
        cui_rect tab_srch_r = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-search"));
        cui_rect tab_srch_x = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-search-x"));
        cui_rect tab_an_r = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-android"));
        cui_rect tab_an_x = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-android-x"));
        CHECK(tab_bar_r.w >= 240.0f);
        CHECK(tab_files_r.w > 35.0f && tab_srch_r.w > 45.0f && tab_an_r.w > 45.0f);
        CHECK(tab_files_r.x + tab_files_r.w <= tab_srch_r.x + 1.0f);
        CHECK(tab_srch_x.x + tab_srch_x.w <= tab_an_r.x + 1.0f);
        CHECK(tab_an_x.x + tab_an_x.w <= tab_bar_r.x + tab_bar_r.w + 1.0f);

        click_rect_center(&h, tab_an_r);
        step_frames(&h, 3);
        CHECK(h.mcode.emulator_open && h.mcode.emulator_active && !h.mcode.project_search_active);
        save_screenshot(&h, "135c_android_live_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 2);
        save_screenshot(&h, "135d_android_live_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Verify narrow right sidebar (~250px) keeps all 3 tabs and bottom controls inside bounds */
        h.mcode.store.diff_ratio = 0.80f;
        step_frames(&h, 3);
        cui_rect narrow_bar_r = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-bar"));
        cui_rect narrow_an_x = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-android-x"));
        cui_rect narrow_ctrl_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-controls"));
        cui_rect narrow_lc_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-logcat"));
        CHECK(narrow_an_x.x + narrow_an_x.w <= narrow_bar_r.x + narrow_bar_r.w + 2.0f);
        CHECK(narrow_lc_r.x + narrow_lc_r.w <= narrow_ctrl_r.x + narrow_ctrl_r.w + 2.0f);
        CHECK(narrow_lc_r.y >= narrow_ctrl_r.y - 1.0f);
        CHECK(cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-pause")).w == 0.0f);
        h.mcode.store.diff_ratio = saved_diff_ratio;
        step_frames(&h, 3);

        /* Interactive touch tap, drag swipe, keyboard input, and bottom hardware controls */
        vp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-viewport"));
        click_rect_center(&h, vp_r);
        step_frames(&h, 2);

        /* Swipe upward inside phone viewport */
        float sx = vp_r.x + vp_r.w * 0.5f;
        float sy1 = vp_r.y + vp_r.h * 0.65f;
        float sy2 = vp_r.y + vp_r.h * 0.35f;
        cui_input_mouse_move(h.ui, sx, sy1);
        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
        step_frames(&h, 2);
        cui_input_mouse_move(h.ui, sx, sy2);
        step_frames(&h, 2);
        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
        step_frames(&h, 2);

        /* Keyboard typing & Enter while viewport is focused.
         * On Windows, .cmd mocks reject '%' in win32_append_cmd_arg (real adb.exe is not a batch file);
         * space->%s escaping is covered directly on all platforms by mcode_tests. */
#ifdef _WIN32
        const char *an_typed_txt = "Hi1";
        const char *an_want_txt = "input text Hi1";
#else
        const char *an_typed_txt = "Hi 1";
        const char *an_want_txt = "input text Hi%s1";
#endif
        type_text(&h, an_typed_txt);
        press_key(&h, CUI_KEY_ENTER, 0);

        /* Bottom control bar buttons: Back, Home, Recents, Rotate */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-back")));
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-home")));
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-recents")));
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-rotate")));
        step_frames(&h, 3);

        bool saw_cmds = false;
        for (int i = 0; i < 320; ++i) {
            FILE *lf = fopen(log_path, "rb");
            if (lf) {
                char lbuf[4096] = "";
                size_t n = fread(lbuf, 1, sizeof(lbuf) - 1, lf);
                lbuf[n] = '\0';
                fclose(lf);
                if (strstr(lbuf, "input tap ") &&
                    strstr(lbuf, "input swipe ") &&
                    strstr(lbuf, an_want_txt) &&
                    strstr(lbuf, "input keyevent 66") &&
                    strstr(lbuf, "input keyevent 4") &&
                    strstr(lbuf, "input keyevent 3") &&
                    strstr(lbuf, "input keyevent 187") &&
                    strstr(lbuf, "user_rotation 1")) {
                    saw_cmds = true;
                    break;
                }
            }
            ui_sleep_ms(25);
        }
        CHECK(saw_cmds);

        /* Attach emulator screenshot to active chat thread */
        mcode_thread *an_t = mcode_store_selected_thread(&h.mcode.store);
        int att_before = an_t ? an_t->composer_images.count : 0;
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-shot")));
        step_frames(&h, 2);
        if (an_t) {
            CHECK(an_t->composer_images.count == att_before + 1);
            if (an_t->composer_images.count > att_before) {
                (void)mcode_image_list_remove(&an_t->composer_images, an_t->composer_images.count - 1);
            }
        }

        /* Device picker popover opens -> launch Create AVD modal & create a new AVD */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-dev-picker")));
        step_frames(&h, 2);
        CHECK(cui_popover_is_open(h.ui, "an-dev-pop"));
        save_screenshot(&h, "135f_android_picker_dark.png");

        cui_id an_pop_id = cui_make_id(h.ui, "an-dev-pop");
        cui_push_id_int(h.ui, (int)an_pop_id);
        cui_rect pop_create_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-pop-create-avd"));
        cui_pop_id(h.ui);
        CHECK(pop_create_r.w > 100.0f && pop_create_r.h > 18.0f);
        click_rect_center(&h, pop_create_r);
        step_frames(&h, 4);
        CHECK(mcode_ui_android_has_modal_open(&h.mcode));
        CHECK(mcode_ui_any_modal_open(&h.mcode));

        type_text(&h, "Pixel Test 35");
        step_frames(&h, 2);
        save_screenshot(&h, "135j_android_create_avd_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 2);
        save_screenshot(&h, "135k_android_create_avd_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        press_key(&h, CUI_KEY_ENTER, 0);
        step_frames(&h, 3);
        CHECK(!mcode_ui_android_has_modal_open(&h.mcode));
        {
            char created_ini[MCODE_PATH_MAX], created_cfg[MCODE_PATH_MAX];
            snprintf(created_ini, sizeof created_ini, "%s/Pixel_Test_35.ini", mock_avd_home);
            snprintf(created_cfg, sizeof created_cfg, "%s/Pixel_Test_35.avd/config.ini", mock_avd_home);
            FILE *fi = fopen(created_ini, "rb");
            FILE *fc = fopen(created_cfg, "rb");
            CHECK(fi != NULL && fc != NULL);
            if (fi) fclose(fi);
            if (fc) fclose(fc);
        }
        CHECK(strstr(h.chrome.last_notify_message, "Pixel_Test_35") != NULL);

        /* Install APK button & popover row are removed in favor of drag-and-drop install */
        CHECK(cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-apk")).w == 0.0f);
        {
            cui_push_id_int(h.ui, (int)an_pop_id);
            CHECK(cui_get_rect(h.ui, cui_make_id(h.ui, "an-pop-apk")).w == 0.0f);
            cui_pop_id(h.ui);
        }

        /* Drag-hover visual overlay over emulator viewport (dark + light screenshots) */
        cui_rect drop_vp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-viewport"));
        CHECK(drop_vp_r.w > 120.0f && drop_vp_r.h > 200.0f);
        float drop_x = drop_vp_r.x + drop_vp_r.w * 0.5f;
        float drop_y = drop_vp_r.y + drop_vp_r.h * 0.5f;
        cui_input_file_hover(h.ui, true, drop_x, drop_y);
        step_frames(&h, 2);
        save_screenshot(&h, "135l_android_drop_hover_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 2);
        save_screenshot(&h, "135m_android_drop_hover_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);
        cui_input_file_hover(h.ui, false, 0.0f, 0.0f);
        step_frame(&h);

        /* Drag-and-drop .apk onto emulator auto-installs without attaching to chat */
        size_t draft_len_before = an_t ? an_t->composer_draft.len : 0;
        {
            const char *paths[1] = { mock_apk };
            cui_input_file_drop(h.ui, paths, 1, drop_x, drop_y);
            step_frame(&h);
        }
        bool apk_done = false;
        for (int i = 0; i < 160; ++i) {
            step_frame(&h);
            if (strstr(h.chrome.last_notify_message, "Installed demo-app.apk") != NULL) {
                apk_done = true;
                break;
            }
            ui_sleep_ms(20);
        }
        CHECK(apk_done);
        if (an_t) CHECK(an_t->composer_draft.len == draft_len_before);

        /* Drag-and-drop .xapk onto emulator extracts & auto-installs split APKs without attaching to chat */
        {
            const char *paths[1] = { mock_xapk };
            cui_input_file_drop(h.ui, paths, 1, drop_x, drop_y);
            step_frame(&h);
        }
        bool xapk_done = false;
        for (int i = 0; i < 200; ++i) {
            step_frame(&h);
            if (strstr(h.chrome.last_notify_message, "Installed demo-bundle.xapk") != NULL) {
                xapk_done = true;
                break;
            }
            ui_sleep_ms(20);
        }
        CHECK(xapk_done);
        if (an_t) CHECK(an_t->composer_draft.len == draft_len_before);
        {
            FILE *lf = fopen(log_path, "rb");
            CHECK(lf != NULL);
            if (lf) {
                char lbuf[8192] = "";
                size_t n = fread(lbuf, 1, sizeof(lbuf) - 1, lf);
                lbuf[n] = '\0';
                fclose(lf);
                CHECK(strstr(lbuf, "install-multiple") != NULL);
                CHECK(strstr(lbuf, "base.apk") != NULL);
                CHECK(strstr(lbuf, "config.arm64_v8a.apk") != NULL);
            }
        }

        /* Drag-and-drop image onto emulator copies to /sdcard/Pictures without attaching to chat */
        int imgs_before_drop = an_t ? an_t->composer_images.count : 0;
        {
            const char *paths[1] = { mock_img };
            cui_input_file_drop(h.ui, paths, 1, drop_x, drop_y);
            step_frame(&h);
        }
        bool img_drop_done = false;
        for (int i = 0; i < 160; ++i) {
            step_frame(&h);
            if (strstr(h.chrome.last_notify_message, "Copied sample.png to Pictures") != NULL) {
                img_drop_done = true;
                break;
            }
            ui_sleep_ms(20);
        }
        CHECK(img_drop_done);
        if (an_t) {
            CHECK(an_t->composer_images.count == imgs_before_drop);
            CHECK(an_t->composer_draft.len == draft_len_before);
        }

        /* Drag-and-drop video + audio together copies to /sdcard/Movies & /sdcard/Music */
        {
            const char *paths[2] = { mock_vid, mock_aud };
            cui_input_file_drop(h.ui, paths, 2, drop_x, drop_y);
            step_frame(&h);
        }
        bool media_batch_done = false;
        for (int i = 0; i < 200; ++i) {
            step_frame(&h);
            if (strstr(h.chrome.last_notify_message, "Copied 2 files to Android storage") != NULL) {
                media_batch_done = true;
                break;
            }
            ui_sleep_ms(20);
        }
        CHECK(media_batch_done);
        if (an_t) {
            CHECK(an_t->composer_images.count == imgs_before_drop);
            CHECK(an_t->composer_draft.len == draft_len_before);
        }
        {
            FILE *lf = fopen(log_path, "rb");
            CHECK(lf != NULL);
            if (lf) {
                char lbuf[16384] = "";
                size_t n = fread(lbuf, 1, sizeof(lbuf) - 1, lf);
                lbuf[n] = '\0';
                fclose(lf);
                CHECK(strstr(lbuf, "/sdcard/Pictures/sample.png") != NULL);
                CHECK(strstr(lbuf, "/sdcard/Movies/clip.mp4") != NULL);
                CHECK(strstr(lbuf, "/sdcard/Music/sound.mp3") != NULL);
                CHECK(strstr(lbuf, "scan_volume") != NULL);
            }
        }

        /* Dropping a non-APK/non-media file onto emulator warns and does not leak into chat */
        {
            const char *paths[1] = { mock_txt };
            cui_input_file_drop(h.ui, paths, 1, drop_x, drop_y);
            step_frames(&h, 2);
        }
        CHECK(strstr(h.chrome.last_notify_message, "image, video, or audio") != NULL);
        if (an_t) CHECK(an_t->composer_draft.len == draft_len_before);

        /* Dropping files (text & image) onto chat (outside emulator) still attaches to chat composer */
        if (an_t) {
            char saved_draft[256] = "";
            snprintf(saved_draft, sizeof saved_draft, "%s", mcode_str_cstr(&an_t->composer_draft));
            cui_rect an_panel_r = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-android-panel"));
            float chat_drop_x = an_panel_r.x - 120.0f;
            float chat_drop_y = an_panel_r.y + 120.0f;
            const char *paths[1] = { mock_txt };
            cui_input_file_drop(h.ui, paths, 1, chat_drop_x, chat_drop_y);
            step_frames(&h, 2);
            CHECK(strstr(mcode_str_cstr(&an_t->composer_draft), "drop-note.txt") != NULL);
            mcode_thread_set_composer_draft(an_t, saved_draft);

            const char *img_paths[1] = { mock_img };
            cui_input_file_drop(h.ui, img_paths, 1, chat_drop_x, chat_drop_y);
            step_frames(&h, 2);
            CHECK(an_t->composer_images.count == imgs_before_drop + 1);
            if (an_t->composer_images.count > imgs_before_drop) {
                (void)mcode_image_list_remove(&an_t->composer_images, an_t->composer_images.count - 1);
            }
        }

        /* Let prior drop toast expire so bottom controls bar is unobstructed */
        step_frames(&h, 270);

        /* Open live Logcat viewer (in bottom controls bar), wait for streamed entries, filter, copy, clear & close */
        cui_rect panel_before_lc = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-android-panel"));
        cui_rect vp_before_lc = cui_get_rect(h.ui, cui_make_id(h.ui, "an-viewport"));
        cui_rect lc_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-logcat"));
        CHECK(lc_btn_r.w >= 24.0f && lc_btn_r.h >= 24.0f);
        CHECK(lc_btn_r.y > vp_before_lc.y + vp_before_lc.h);
        click_rect_center(&h, lc_btn_r);
        cui_rect lc_pane_r = { 0 };
        for (int i = 0; i < 120; ++i) {
            step_frame(&h);
            lc_pane_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-logcat-pane"));
            if (lc_pane_r.w > 120.0f && lc_pane_r.h > 100.0f && i >= 12) break;
            ui_sleep_ms(20);
        }
        CHECK(lc_pane_r.w > 120.0f && lc_pane_r.h > 100.0f);
        cui_rect panel_with_lc = cui_get_rect(h.ui, cui_make_id(h.ui, "rs-android-panel"));
        cui_rect vp_with_lc = cui_get_rect(h.ui, cui_make_id(h.ui, "an-viewport"));
        CHECK(vp_with_lc.h < vp_before_lc.h - 60.0f);
        /* Long unbroken logcat lines must never widen or shift the emulator panel horizontally */
        CHECK(fabsf(panel_with_lc.x - panel_before_lc.x) < 1.0f);
        CHECK(fabsf(panel_with_lc.w - panel_before_lc.w) < 1.0f);
        CHECK(fabsf(vp_with_lc.x - vp_before_lc.x) < 1.0f);
        CHECK(fabsf(vp_with_lc.w - vp_before_lc.w) < 1.0f);
        save_screenshot(&h, "135h_android_logcat_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 2);
        save_screenshot(&h, "135i_android_logcat_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Exercise Logcat text selection (drag across lines, Cmd+C, copy button, Cmd+A, Escape, double-click) */
        cui_rect lc_cv_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
        CHECK(lc_cv_r.w > 120.0f && lc_cv_r.h > 80.0f);
        {
            /* Drag from row 0 ("I ActivityTaskManager: ...") down into row 2 ("W ComposeUI: ...") */
            float x0 = lc_cv_r.x + 14.0f;
            float y0 = lc_cv_r.y + 5.0f + 8.0f;
            float x1 = lc_cv_r.x + 110.0f;
            float y1 = lc_cv_r.y + 5.0f + 2.0f * 17.0f + 8.0f;
            cui_input_mouse_move(h.ui, x0, y0);
            step_frame(&h);
            cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
            step_frame(&h);
            cui_input_mouse_move(h.ui, x1, y1);
            step_frames(&h, 2);
            cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
            step_frames(&h, 2);

            save_screenshot(&h, "135n_android_logcat_sel_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            save_screenshot(&h, "135o_android_logcat_sel_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Cmd/Ctrl+C copies the selected multi-line substring */
            s_fake_clip_set_buf[0] = '\0';
            press_key(&h, CUI_KEY_C, CUI_MOD_PRIMARY);
            step_frames(&h, 2);
            CHECK(strstr(s_fake_clip_set_buf, "ActivityTaskManager") != NULL);
            CHECK(strstr(s_fake_clip_set_buf, "OkHttp") != NULL);
            CHECK(strstr(s_fake_clip_set_buf, "ComposeUI") != NULL);
            CHECK(strstr(s_fake_clip_set_buf, "McodeApp") == NULL);

            /* Toolbar Copy button copies active selection silently */
            s_fake_clip_set_buf[0] = '\0';
            h.chrome.last_notify_message[0] = '\0';
            click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-copy")));
            step_frames(&h, 2);
            CHECK(h.chrome.last_notify_message[0] == '\0');
            CHECK(strstr(s_fake_clip_set_buf, "OkHttp") != NULL);
            CHECK(strstr(s_fake_clip_set_buf, "McodeApp") == NULL);

            /* Double-click on "OkHttp" (row 1) selects that single word and Cmd/Ctrl+C copies it */
            float wx = lc_cv_r.x + 36.0f;
            float wy = lc_cv_r.y + 5.0f + 17.0f + 8.0f;
            cui_input_mouse_move(h.ui, wx, wy);
            step_frame(&h);
            cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
            step_frame(&h);
            cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
            step_frame(&h);
            cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
            step_frame(&h);
            cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
            step_frames(&h, 2);
            s_fake_clip_set_buf[0] = '\0';
            press_key(&h, CUI_KEY_C, CUI_MOD_PRIMARY);
            step_frames(&h, 2);
            CHECK_STR(s_fake_clip_set_buf, "OkHttp");

            /* Cmd/Ctrl+A selects all visible rows -> Cmd/Ctrl+C copies all */
            press_key(&h, CUI_KEY_A, CUI_MOD_PRIMARY);
            step_frames(&h, 2);
            s_fake_clip_set_buf[0] = '\0';
            press_key(&h, CUI_KEY_C, CUI_MOD_PRIMARY);
            step_frames(&h, 2);
            CHECK(strstr(s_fake_clip_set_buf, "ActivityTaskManager") != NULL);
            CHECK(strstr(s_fake_clip_set_buf, "McodeApp: Ready for interaction") != NULL);

            /* Escape clears selection so toolbar Copy copies full logcat output */
            press_key(&h, CUI_KEY_ESCAPE, 0);
            step_frames(&h, 2);
            s_fake_clip_set_buf[0] = '\0';
            click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-copy")));
            step_frames(&h, 2);
            CHECK(strstr(h.chrome.last_notify_message, "Copied logcat output") != NULL);
            CHECK(strstr(s_fake_clip_set_buf, "McodeApp: Ready for interaction") != NULL);
        }

        /* Exercise Logcat controls: W+ level filter, pause, copy, clear, close */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-lvl-3")));
        step_frames(&h, 2);
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-pause")));
        step_frames(&h, 2);
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-copy")));
        step_frames(&h, 2);
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-clear")));
        step_frames(&h, 2);
        {
            cui_rect vp_after_clear = cui_get_rect(h.ui, cui_make_id(h.ui, "an-viewport"));
            CHECK(fabsf(vp_after_clear.x - vp_before_lc.x) < 1.0f);
            CHECK(fabsf(vp_after_clear.w - vp_before_lc.w) < 1.0f);
            CHECK(fabsf(vp_after_clear.h - vp_with_lc.h) < 1.0f);
        }
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-close")));
        step_frames(&h, 3);
        cui_rect vp_after_lc = cui_get_rect(h.ui, cui_make_id(h.ui, "an-viewport"));
        CHECK(vp_after_lc.h > vp_with_lc.h + 60.0f);

        /* Clicking Stop Emulator shows a loading spinner on the button until the emulator exits */
        {
            CHECK(mcode_ui_android_is_connected(&h.mcode));
            CHECK(!mcode_ui_android_is_stopping(&h.mcode));
            h.chrome.last_notify_message[0] = '\0';
            remove(log_path);
            cui_rect stop_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-stop"));
            CHECK(stop_r.w >= 20.0f && stop_r.h >= 20.0f);
            click_rect_center(&h, stop_r);
            step_frames(&h, 2);
            CHECK(mcode_ui_android_is_stopping(&h.mcode));
            CHECK(cui_needs_redraw(h.ui));
            /* Second click while stopping is ignored (no duplicate emu kill) */
            click_rect_center(&h, stop_r);
            step_frames(&h, 2);
            CHECK(mcode_ui_android_is_stopping(&h.mcode));
            save_screenshot(&h, "135j_android_stopping_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            save_screenshot(&h, "135k_android_stopping_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            bool saw_emu_kill = false;
            int kill_count = 0;
            for (int i = 0; i < 120; ++i) {
                step_frame(&h);
                FILE *lf = fopen(log_path, "rb");
                if (lf) {
                    char lbuf[4096] = "";
                    size_t ln = fread(lbuf, 1, sizeof lbuf - 1, lf);
                    lbuf[ln] = '\0';
                    fclose(lf);
                    const char *p = lbuf;
                    kill_count = 0;
                    while ((p = strstr(p, "emu kill")) != NULL) {
                        kill_count++;
                        p += 8;
                    }
                    if (kill_count > 0) {
                        saw_emu_kill = true;
                        break;
                    }
                }
                ui_sleep_ms(20);
            }
            CHECK(saw_emu_kill);
            CHECK(kill_count == 1);
            CHECK(mcode_ui_android_is_stopping(&h.mcode));

            /* Once the emulator disconnects from adb devices, stopping clears cleanly */
            remove(mode_path);
            bool stop_cleared = false;
            for (int i = 0; i < 200; ++i) {
                step_frame(&h);
                if (!mcode_ui_android_is_stopping(&h.mcode) &&
                    !mcode_ui_android_is_connected(&h.mcode)) {
                    stop_cleared = true;
                    break;
                }
                ui_sleep_ms(20);
            }
            CHECK(stop_cleared);
            CHECK_STR(h.chrome.last_notify_message, "");
        }

        /* Close Android tab via its tab X button, then verify Cmd+Shift+M re-opens & toggles closed */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-android-x")));
        step_frames(&h, 2);
        CHECK(!h.mcode.emulator_open && !h.mcode.emulator_active);
        press_key(&h, CUI_KEY_M, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
        step_frames(&h, 2);
        CHECK(h.mcode.emulator_open && h.mcode.emulator_active);
        press_key(&h, CUI_KEY_M, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
        step_frames(&h, 2);
        CHECK(!h.mcode.emulator_open && !h.mcode.emulator_active);

        /* Clean up test isolation completely */
        h.mcode.project_search_open = false;
        h.mcode.project_search_active = false;
        h.mcode.store.diff_ratio = saved_diff_ratio;
        snprintf(h.chrome.settings.mcode.android_sdk_path,
                 sizeof h.chrome.settings.mcode.android_sdk_path, "%s", saved_sdk_setting);
        mcode_ui_android_shutdown(&h.mcode);
#ifdef _WIN32
        _putenv_s("MCODE_ANDROID_ADB", old_adb);
        _putenv_s("MCODE_ANDROID_EMULATOR", old_emu);
        _putenv_s("MCODE_ANDROID_GRPC_DIR", old_gdir);
        _putenv_s("MCODE_ANDROID_AVD_HOME", old_avd_home);
#else
        if (old_adb[0]) setenv("MCODE_ANDROID_ADB", old_adb, 1);
        else unsetenv("MCODE_ANDROID_ADB");
        if (old_emu[0]) setenv("MCODE_ANDROID_EMULATOR", old_emu, 1);
        else unsetenv("MCODE_ANDROID_EMULATOR");
        if (old_gdir[0]) setenv("MCODE_ANDROID_GRPC_DIR", old_gdir, 1);
        else unsetenv("MCODE_ANDROID_GRPC_DIR");
        if (old_avd_home[0]) setenv("MCODE_ANDROID_AVD_HOME", old_avd_home, 1);
        else unsetenv("MCODE_ANDROID_AVD_HOME");
#endif
        cui_input_mouse_leave(h.ui);
        step_frames(&h, 16);
    }

    /* Interactive test: Command Palette "Collapse All Projects" */
    {
        h.mcode.store.show_sidebar = true;
        h.mcode.thread_search[0] = '\0';
        h.chrome.settings_open = false;
        h.chrome.palette_open = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;

        CHECK(h.mcode.store.project_count >= 2);
        for (int i = 0; i < h.mcode.store.project_count; ++i) {
            h.mcode.store.projects[i].collapsed = false;
        }
        char active_tid[MCODE_ID_MAX] = "";
        char active_pid[MCODE_ID_MAX] = "";
        for (int i = h.mcode.store.thread_count - 1; i >= 0; --i) {
            const mcode_thread *t = &h.mcode.store.threads[i];
            if (!t->is_draft && !mcode_thread_is_comparison_child(t) &&
                t->state != MCODE_THREAD_SETTLED &&
                mcode_store_find_project(&h.mcode.store, t->project_id) != NULL) {
                snprintf(active_tid, sizeof active_tid, "%s", t->id);
                snprintf(active_pid, sizeof active_pid, "%s", t->project_id);
                break;
            }
        }
        CHECK(active_tid[0] != '\0');
        if (active_tid[0]) {
            mcode_ui_promote_project(&h.mcode, active_pid);
            mcode_ui_select_thread(&h.mcode, active_tid);
        }
        step_frames(&h, 3);

        /* Scroll sidebar to top so expanded project + thread row are visible */
        cui_rect sb_r = cui_get_rect(h.ui, cui_make_id(h.ui, "sidebar-threads"));
        if (sb_r.w > 100.0f && sb_r.h > 200.0f) {
            cui_input_mouse_move(h.ui, sb_r.x + sb_r.w * 0.5f, sb_r.y + sb_r.h * 0.5f);
            for (int sc = 0; sc < 25; ++sc) {
                cui_input_scroll(h.ui, 0.0f, 240.0f);
                step_frame(&h);
            }
            step_frames(&h, 2);
        }

        cui_rect p1_before = {0};
        if (h.mcode.store.project_count >= 2) {
            cui_push_id(h.ui, h.mcode.store.projects[1].id);
            p1_before = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);
            CHECK(p1_before.w > 80.0f && p1_before.h >= 20.0f);
        }

        h.mcode.state_dirty = false;
        press_key(&h, CUI_KEY_K, CUI_MOD_PRIMARY);
        CHECK(h.chrome.palette_open);
        type_text(&h, "Collapse All Projects");
        save_screenshot(&h, "136_palette_collapse_all_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        save_screenshot(&h, "137_palette_collapse_all_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        press_key(&h, CUI_KEY_ENTER, 0);
        CHECK(!h.chrome.palette_open);
        CHECK(h.mcode.state_dirty);
        for (int i = 0; i < h.mcode.store.project_count; ++i) {
            CHECK(h.mcode.store.projects[i].collapsed);
        }
        if (active_tid[0]) CHECK_STR(h.mcode.store.selected_thread_id, active_tid);

        step_frames(&h, 3);
        if (h.mcode.store.project_count >= 2) {
            cui_push_id(h.ui, h.mcode.store.projects[1].id);
            cui_rect p1_after = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);
            CHECK(p1_after.w > 80.0f && p1_after.y < p1_before.y - 40.0f);
        }
        save_screenshot(&h, "138_sidebar_collapsed_all_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        save_screenshot(&h, "139_sidebar_collapsed_all_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Running again when all projects are already collapsed is a clean no-op */
        h.mcode.state_dirty = false;
        press_key(&h, CUI_KEY_K, CUI_MOD_PRIMARY);
        type_text(&h, "Collapse All Projects");
        press_key(&h, CUI_KEY_ENTER, 0);
        CHECK(!h.chrome.palette_open);
        CHECK(!h.mcode.state_dirty);
        for (int i = 0; i < h.mcode.store.project_count; ++i) {
            CHECK(h.mcode.store.projects[i].collapsed);
        }
    }

    /* TEST 56: Workspace save failure surfaces warning toast, retries with backoff, and recovers */
    {
        char saved_state_path[MCODE_PATH_MAX];
        snprintf(saved_state_path, sizeof saved_state_path, "%s", h.mcode.state_path);
        app_theme_mode saved_theme = h.chrome.settings.appearance.theme_mode;

        /* Expire any earlier toasts so the save-failure toast stands alone in screenshots */
        if (h.screenshot_dir) step_frames(&h, 270);

        /* Point state_path at an existing directory so mcode_store_save fails reliably on all OSes */
        snprintf(h.mcode.state_path, sizeof h.mcode.state_path, "%s", settings_dir);
        h.mcode.state_dirty = true;
        h.mcode.state_dirty_since = mcode_now_mono() - 2.0;
        h.mcode.state_save_fail_count = 0;
        h.mcode.state_save_retry_after = 0.0;
        uint64_t seq_before = h.chrome.last_notify_seq;

        step_frames(&h, 2);
        CHECK(h.mcode.state_dirty);
        CHECK(h.mcode.state_save_fail_count == 1);
        CHECK(h.mcode.state_save_retry_after > mcode_now_mono());
        CHECK(h.chrome.last_notify_seq == seq_before + 1);
        CHECK(h.chrome.last_notify_tone == CUI_TONE_DANGER);
        CHECK(strstr(h.chrome.last_notify_message, "Could not save workspace state") != NULL);

        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);
        save_screenshot(&h, "140_save_error_toast_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 2);
        save_screenshot(&h, "141_save_error_toast_light.png");
        h.chrome.settings.appearance.theme_mode = saved_theme;
        step_frames(&h, 2);

        /* Retry failure increments backoff without spamming duplicate danger toasts */
        uint64_t seq_after_first = h.chrome.last_notify_seq;
        h.mcode.state_save_retry_after = 0.0;
        step_frames(&h, 2);
        CHECK(h.mcode.state_dirty);
        CHECK(h.mcode.state_save_fail_count == 2);
        CHECK(h.chrome.last_notify_seq == seq_after_first);

        /* Restore real DB path -> retry succeeds and clears dirty/failure state */
        snprintf(h.mcode.state_path, sizeof h.mcode.state_path, "%s", saved_state_path);
        h.mcode.state_save_retry_after = 0.0;
        step_frames(&h, 2);
        CHECK(!h.mcode.state_dirty);
        CHECK(!h.mcode.stream_dirty);
        CHECK(h.mcode.state_save_fail_count == 0);
        CHECK(h.mcode.state_save_retry_after == 0.0);

        /* Streaming checkpoint save flushes stream_dirty periodically without state_dirty */
        h.mcode.stream_dirty = true;
        h.mcode.last_state_save_mono = mcode_now_mono() - 5.0;
        step_frames(&h, 2);
        CHECK(!h.mcode.stream_dirty);
        CHECK(!h.mcode.state_dirty);
    }

    /* TEST: 128 KiB composer paste limit & 20 prompt images (composer strip + user bubble) */
    {
        app_theme_mode saved_theme = h.chrome.settings.appearance.theme_mode;
        bool saved_diff = h.mcode.store.show_diff_panel;
        bool saved_term = h.mcode.store.show_terminal_panel;
        char saved_sel_tid[MCODE_ID_MAX];
        snprintf(saved_sel_tid, sizeof saved_sel_tid, "%s", h.mcode.store.selected_thread_id);
        const char *saved_clip = s_fake_clip_text;

        mcode_project *p0 = h.mcode.store.project_count > 0 ? &h.mcode.store.projects[0] : NULL;
        mcode_thread *lt = p0 ? mcode_store_add_thread(&h.mcode.store, p0, "Large Paste & 20 Images",
                                                       APP_AGENT_CLAUDE, "", false, p0->path, "main") : NULL;
        CHECK(lt != NULL);
        if (lt) {
            char lt_id[MCODE_ID_MAX];
            snprintf(lt_id, sizeof lt_id, "%s", lt->id);
            mcode_ui_select_thread(&h.mcode, lt_id);
            h.mcode.active_tab = -1;
            h.mcode.store.show_diff_panel = false;
            h.mcode.store.show_terminal_panel = false;
            step_frames(&h, 3);

            /* 1. Paste 100 KiB text (>12x old 8 KiB cap): must land completely without truncation */
            const char *no_files[] = { NULL };
            mcode_ui_set_test_clipboard_files(no_files, 0);
            size_t len_100k = 100u * 1024u;
            char *txt_100k = malloc(len_100k + 1);
            CHECK(txt_100k != NULL);
            if (txt_100k) {
                for (size_t i = 0; i < len_100k; ++i) {
                    txt_100k[i] = ((i % 72) == 71) ? '\n' : (char)('a' + (i % 26));
                }
                memcpy(txt_100k, "START_100K_PASTE ", 17);
                memcpy(txt_100k + len_100k - 14, " END_100K_OK!\n", 14);
                txt_100k[len_100k] = '\0';

                s_fake_clip_text = txt_100k;
                focus_composer_and_type(&h, lt, NULL);
                press_key(&h, CUI_KEY_V, CUI_MOD_PRIMARY);
                step_frames(&h, 2);
                lt = mcode_store_find_thread(&h.mcode.store, lt_id);
                CHECK(lt != NULL && lt->composer_draft.len == len_100k);
                CHECK(lt && strncmp(mcode_str_cstr(&lt->composer_draft), "START_100K_PASTE ", 17) == 0);
                CHECK(lt && strcmp(mcode_str_cstr(&lt->composer_draft) + len_100k - 14, " END_100K_OK!\n") == 0);
                free(txt_100k);
            }

            /* 2. Paste 140 KiB text (>128 KiB cap): cleanly clamped at MCODE_COMPOSER_MAX - 1 on UTF-8 boundary */
            size_t len_140k = 140u * 1024u;
            char *txt_140k = malloc(len_140k + 1);
            CHECK(txt_140k != NULL);
            if (txt_140k) {
                memset(txt_140k, 'x', len_140k);
                size_t boundary = (size_t)MCODE_COMPOSER_MAX - 2;
                txt_140k[boundary]     = (char)0xE2;
                txt_140k[boundary + 1] = (char)0x82;
                txt_140k[boundary + 2] = (char)0xAC;
                txt_140k[len_140k] = '\0';

                s_fake_clip_text = txt_140k;
                focus_composer_and_type(&h, lt, NULL);
                press_key(&h, CUI_KEY_V, CUI_MOD_PRIMARY);
                step_frames(&h, 2);
                lt = mcode_store_find_thread(&h.mcode.store, lt_id);
                CHECK(lt != NULL && lt->composer_draft.len == boundary);
                CHECK(lt && mcode_utf8_is_valid(mcode_str_cstr(&lt->composer_draft), lt->composer_draft.len));
                free(txt_140k);
            }
            s_fake_clip_text = saved_clip;
            mcode_ui_set_test_clipboard_files(NULL, -1);

            /* 3. Attach 20 prompt images: all 20 succeed, 21st warns "Up to 20 images...", strip stays scrollable */
            char img20_dir[MCODE_PATH_MAX];
            snprintf(img20_dir, sizeof img20_dir, "%s/img20", tmp_base);
            make_dir_p(img20_dir);
            mcode_thread_set_composer_draft(lt, "Inspect all 20 attached screenshots and summarize differences.");
            for (int ii = 0; ii < MCODE_MAX_PROMPT_IMAGES; ++ii) {
                char ip[MCODE_PATH_MAX];
                snprintf(ip, sizeof ip, "%s/shot_%02d.png", img20_dir, ii + 1);
                write_test_png(ip, (uint8_t)(40 + ii * 9), (uint8_t)(210 - ii * 7),
                               (uint8_t)(90 + (ii % 5) * 30), 235, 240, 250);
                bool was_img = false;
                CHECK(mcode_ui_attach_composer_path(&h.mcode, h.ui, lt, ip, &was_img));
                CHECK(was_img);
            }
            CHECK(lt->composer_images.count == 20);
            char img21[MCODE_PATH_MAX];
            snprintf(img21, sizeof img21, "%s/shot_21.png", img20_dir);
            write_test_png(img21, 200, 60, 60, 240, 220, 220);
            bool was_img21 = false;
            CHECK(!mcode_ui_attach_composer_path(&h.mcode, h.ui, lt, img21, &was_img21));
            CHECK(lt->composer_images.count == 20);
            CHECK(strstr(h.chrome.last_notify_message, "Up to 20 images") != NULL);

            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 4);
            char scroll_id[MCODE_ID_MAX + 24];
            snprintf(scroll_id, sizeof scroll_id, "composer-imgs-%s", lt->id);
            cui_rect strip_r = cui_get_rect(h.ui, cui_make_id(h.ui, scroll_id));
            cui_push_id(h.ui, lt->id);
            cui_rect comp_r = cui_get_rect(h.ui, cui_make_id(h.ui, "thread-composer"));
            cui_pop_id(h.ui);
            CHECK(strip_r.w > 200.0f && strip_r.h > 80.0f && strip_r.h <= 152.0f);
            CHECK(comp_r.w > 200.0f && comp_r.h >= 60.0f && comp_r.y >= strip_r.y + strip_r.h - 1.0f);
            save_screenshot(&h, "170_composer_20_images_dark.png");

            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 4);
            save_screenshot(&h, "171_composer_20_images_light.png");

            /* 4. User message bubble renders all 20 prompt images (uimg-0 .. uimg-19) */
            mcode_turn *ut = mcode_thread_add_turn(lt, "Review all 20 attached screenshots.");
            CHECK(ut != NULL);
            if (ut) {
                CHECK(mcode_image_list_copy(&ut->prompt_images, &lt->composer_images));
                CHECK(ut->prompt_images.count == 20);
                mcode_str_clear(&lt->composer_draft);
                mcode_image_list_clear(&lt->composer_images);

                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 5);
                cui_push_id(h.ui, "thread-transcript");
                cui_push_id(h.ui, lt->id);
                cui_push_id_int(h.ui, 0);
                cui_push_id(h.ui, lt->id);
                cui_push_id(h.ui, "user-msg");
                cui_rect first_uimg = cui_get_rect(h.ui, cui_make_id(h.ui, "uimg-0"));
                cui_rect last_uimg = cui_get_rect(h.ui, cui_make_id(h.ui, "uimg-19"));
                cui_pop_id(h.ui); cui_pop_id(h.ui);
                cui_pop_id(h.ui); cui_pop_id(h.ui); cui_pop_id(h.ui);
                CHECK(first_uimg.w > 40.0f && first_uimg.h > 40.0f);
                CHECK(last_uimg.w > 40.0f && last_uimg.h > 40.0f);
                save_screenshot(&h, "172_user_msg_20_images_dark.png");

                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 4);
                save_screenshot(&h, "173_user_msg_20_images_light.png");
            }

            mcode_store_remove_thread(&h.mcode.store, lt_id);
        }

        snprintf(h.mcode.store.selected_thread_id, sizeof h.mcode.store.selected_thread_id, "%s", saved_sel_tid);
        h.mcode.store.show_diff_panel = saved_diff;
        h.mcode.store.show_terminal_panel = saved_term;
        h.chrome.settings.appearance.theme_mode = saved_theme;
        s_fake_clip_text = saved_clip;
        step_frames(&h, 2);
    }

    /* Interactive test: Android projects show topbar Run button (no auto-open) that opens/switches emulator tab and runs debug app */
    {
        char old_adb[512] = "", old_emu[512] = "", old_gdir[512] = "", old_kt[512] = "";
        const char *ea = getenv("MCODE_ANDROID_ADB");
        const char *ee = getenv("MCODE_ANDROID_EMULATOR");
        const char *eg = getenv("MCODE_ANDROID_GRPC_DIR");
        const char *ek = getenv("MCODE_ANDROID_KEYTOOL");
        if (ea) snprintf(old_adb, sizeof old_adb, "%s", ea);
        if (ee) snprintf(old_emu, sizeof old_emu, "%s", ee);
        if (eg) snprintf(old_gdir, sizeof old_gdir, "%s", eg);
        if (ek) snprintf(old_kt, sizeof old_kt, "%s", ek);
#ifdef _WIN32
        _putenv_s("MCODE_ANDROID_ADB", "__disabled__");
        _putenv_s("MCODE_ANDROID_EMULATOR", "__disabled__");
        _putenv_s("MCODE_ANDROID_GRPC_DIR", "__disabled__");
        _putenv_s("MCODE_ANDROID_KEYTOOL", "__disabled__");
#else
        setenv("MCODE_ANDROID_ADB", "__disabled__", 1);
        setenv("MCODE_ANDROID_EMULATOR", "__disabled__", 1);
        setenv("MCODE_ANDROID_GRPC_DIR", "__disabled__", 1);
        setenv("MCODE_ANDROID_KEYTOOL", "__disabled__", 1);
#endif
        char saved_sdk_setting[APP_CLI_PATH_MAX] = "";
        snprintf(saved_sdk_setting, sizeof saved_sdk_setting, "%s",
                 h.chrome.settings.mcode.android_sdk_path);
        h.chrome.settings.mcode.android_sdk_path[0] = '\0';

        char saved_sel_tid[MCODE_ID_MAX] = "";
        char saved_sel_pid[MCODE_ID_MAX] = "";
        snprintf(saved_sel_tid, sizeof saved_sel_tid, "%s", h.mcode.store.selected_thread_id);
        snprintf(saved_sel_pid, sizeof saved_sel_pid, "%s", h.mcode.store.selected_project_id);
        bool saved_sidebar = h.mcode.store.show_sidebar;
        bool saved_diff = h.mcode.store.show_diff_panel;
        bool saved_term = h.mcode.store.show_terminal_panel;
        float saved_diff_ratio = h.mcode.store.diff_ratio;
        app_theme_mode saved_theme = h.chrome.settings.appearance.theme_mode;

        h.chrome.settings_open = false;
        h.chrome.palette_open = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        h.mcode.store.show_sidebar = true;
        h.mcode.store.show_diff_panel = true;
        h.mcode.store.show_terminal_panel = false;
        h.mcode.thread_search[0] = '\0';
        h.mcode.project_search_open = false;
        h.mcode.project_search_active = false;
        h.mcode.emulator_open = false;
        h.mcode.emulator_active = false;
        h.mcode.emulator_auto_opened = false;
        h.mcode.android_tab_synced_path[0] = '\0';

        char plain_dir[MCODE_PATH_MAX];
        char android_dir[MCODE_PATH_MAX];
        char sdk_dir[MCODE_PATH_MAX];
        make_temp_dir(plain_dir, sizeof plain_dir, "plain-proj");
        make_temp_dir(android_dir, sizeof android_dir, "an-run");
        make_temp_dir(sdk_dir, sizeof sdk_dir, "an-run-sdk");
        CHECK(mcode_file_write(plain_dir, "README.md", "# Plain\n", 8, NULL, 0));
        CHECK(mcode_file_write(android_dir, "app/src/main/AndroidManifest.xml",
                               "<manifest/>\n", 12, NULL, 0));
        CHECK(mcode_file_write(android_dir, "app/build.gradle.kts",
                               "android { defaultConfig { applicationId = \"com.example.demo\" } }\n",
                               65, NULL, 0));

        char run_log[MCODE_PATH_MAX];
        snprintf(run_log, sizeof run_log, "%s/run.log", android_dir);
        /* Mock gradlew creates app/build/outputs/apk/debug/{app-debug.apk,output-metadata.json} on assembleDebug */
        {
#ifdef _WIN32
            char gw_path[MCODE_PATH_MAX];
            snprintf(gw_path, sizeof gw_path, "%s/gradlew.bat", android_dir);
            char rl_win[MCODE_PATH_MAX];
            snprintf(rl_win, sizeof rl_win, "%s", run_log);
            for (char *p = rl_win; *p; ++p) if (*p == '/') *p = '\\';
            FILE *gf = fopen(gw_path, "wb");
            CHECK(gf != NULL);
            if (gf) {
                fprintf(gf,
                        "@echo off\r\n"
                        ">> \"%s\" echo %%*\r\n"
                        "echo %%* | findstr /i \"bundleRelease\" >nul\r\n"
                        "if not errorlevel 1 (\r\n"
                        "  if not exist \"app\\build\\outputs\\bundle\\release\" mkdir \"app\\build\\outputs\\bundle\\release\"\r\n"
                        "  > \"app\\build\\outputs\\bundle\\release\\app-release.aab\" echo mockaab\r\n"
                        "  exit /b 0\r\n"
                        ")\r\n"
                        "if not exist \"app\\build\\outputs\\apk\\debug\" mkdir \"app\\build\\outputs\\apk\\debug\"\r\n"
                        "> \"app\\build\\outputs\\apk\\debug\\app-debug.apk\" echo mockapk\r\n"
                        "> \"app\\build\\outputs\\apk\\debug\\output-metadata.json\" echo {\"variantName\":\"debug\",\"applicationId\":\"com.example.demo\",\"elements\":[{\"outputFile\":\"app-debug.apk\"}]}\r\n"
                        "exit /b 0\r\n",
                        rl_win);
                fclose(gf);
            }
#else
            char gw_path[MCODE_PATH_MAX];
            snprintf(gw_path, sizeof gw_path, "%s/gradlew", android_dir);
            FILE *gf = fopen(gw_path, "wb");
            CHECK(gf != NULL);
            if (gf) {
                /* Intentionally leave gradlew non-executable (0644) to verify /bin/sh wrapper invocation */
                fprintf(gf,
                        "#!/bin/sh\n"
                        "echo \"$@\" >> '%s'\n"
                        "case \"$*\" in\n"
                        "  *bundleRelease*)\n"
                        "    mkdir -p app/build/outputs/bundle/release\n"
                        "    printf 'mockaab' > app/build/outputs/bundle/release/app-release.aab\n"
                        "    exit 0\n"
                        "    ;;\n"
                        "esac\n"
                        "mkdir -p app/build/outputs/apk/debug\n"
                        "printf 'mockapk' > app/build/outputs/apk/debug/app-debug.apk\n"
                        "printf '{\"variantName\":\"debug\",\"applicationId\":\"com.example.demo\",\"elements\":[{\"outputFile\":\"app-debug.apk\"}]}' > app/build/outputs/apk/debug/output-metadata.json\n"
                        "exit 0\n",
                        run_log);
                fclose(gf);
                chmod(gw_path, 0644);
            }
#endif
        }

        /* 1. Opening a non-Android project: no emulator tab, no Run button */
        mcode_project *pp = mcode_ui_add_project_and_open(&h.mcode, h.ui, plain_dir, "PlainApp");
        CHECK(pp != NULL);
        char plain_pid[MCODE_ID_MAX] = "";
        if (pp) snprintf(plain_pid, sizeof plain_pid, "%s", pp->id);
        step_frames(&h, 3);
        CHECK(!h.mcode.emulator_open && !h.mcode.emulator_active);
        CHECK(mcode_ui_active_android_project_kind(&h.mcode) == 0);

        /* 2. Opening an Android project shows the Android tab WITHOUT activating it, keeping Files active */
        mcode_project *ap = mcode_ui_add_project_and_open(&h.mcode, h.ui, android_dir, "DroidApp");
        CHECK(ap != NULL);
        char android_pid[MCODE_ID_MAX] = "";
        if (ap) snprintf(android_pid, sizeof android_pid, "%s", ap->id);
        step_frames(&h, 3);
        CHECK(h.mcode.emulator_open && !h.mcode.emulator_active);
        CHECK(!h.mcode.project_search_active);
        CHECK(mcode_ui_active_android_project_kind(&h.mcode) != 0);
        CHECK(cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-android")).w > 50.0f);
        cui_rect run_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tb-android-run"));
        cui_rect act_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tb-actions"));
        cui_rect term_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tb-terminal"));
        CHECK(run_btn_r.w > 40.0f && run_btn_r.h >= 22.0f);
        CHECK(run_btn_r.x + run_btn_r.w <= act_btn_r.x + 1.0f);
        CHECK(term_btn_r.x - (act_btn_r.x + act_btn_r.w) < 12.0f);
        save_screenshot(&h, "174_android_run_btn_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "175_android_run_btn_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Selecting an Android project while Search tab is active keeps Search active (does not switch to Android) */
        char droid_tid[MCODE_ID_MAX] = "";
        {
            mcode_thread *dt = mcode_store_selected_thread(&h.mcode.store);
            if (dt) {
                dt->is_draft = false;
                snprintf(droid_tid, sizeof droid_tid, "%s", dt->id);
            }
        }
        pp = mcode_store_find_project(&h.mcode.store, plain_pid);
        mcode_thread *pt0 = pp ? mcode_store_add_thread(&h.mcode.store, pp, "Plain Search Thread",
                                                        APP_AGENT_CLAUDE, "", false, plain_dir, "") : NULL;
        CHECK(pt0 != NULL);
        char pt0_id[MCODE_ID_MAX] = "";
        if (pt0) { pt0->is_draft = false; snprintf(pt0_id, sizeof pt0_id, "%s", pt0->id); }
        mcode_ui_select_thread(&h.mcode, pt0_id);
        step_frames(&h, 3);
        /* Switching away from an unused auto-opened Android tab hides it on non-Android projects */
        CHECK(!h.mcode.emulator_open && !h.mcode.emulator_active);
        mcode_ui_open_project_search(&h.mcode, h.ui);
        step_frames(&h, 3);
        CHECK(h.mcode.project_search_open && h.mcode.project_search_active);
        mcode_ui_select_thread(&h.mcode, droid_tid);
        step_frames(&h, 3);
        CHECK(h.mcode.emulator_open && !h.mcode.emulator_active);
        CHECK(h.mcode.project_search_open && h.mcode.project_search_active);
        /* Closing the Android tab manually keeps it closed on the same project */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-android-x")));
        step_frames(&h, 3);
        CHECK(!h.mcode.emulator_open && !h.mcode.emulator_active);
        CHECK(h.mcode.project_search_open && h.mcode.project_search_active);
        h.mcode.project_search_open = false;
        h.mcode.project_search_active = false;
        if (pt0_id[0]) mcode_store_remove_thread(&h.mcode.store, pt0_id);
        step_frames(&h, 2);

        /* Narrow right sidebar (~250px) keeps Run button + topbar controls inside bounds without overlap */
        h.mcode.store.diff_ratio = 0.80f;
        step_frames(&h, 3);
        cui_rect nr_run = cui_get_rect(h.ui, cui_make_id(h.ui, "tb-android-run"));
        cui_rect nr_act = cui_get_rect(h.ui, cui_make_id(h.ui, "tb-actions"));
        cui_rect nr_diff = cui_get_rect(h.ui, cui_make_id(h.ui, "tb-diff"));
        CHECK(nr_run.w > 40.0f && nr_run.x + nr_run.w <= nr_act.x + 1.0f);
        CHECK(nr_diff.x + nr_diff.w <= 1280.0f + 1.0f);
        h.mcode.store.diff_ratio = saved_diff_ratio;
        step_frames(&h, 2);

        /* 3. Clicking Run without SDK opens emulator tab and notifies cleanly */
        h.chrome.last_notify_message[0] = '\0';
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "tb-android-run")));
        for (int i = 0; i < 60; ++i) {
            step_frame(&h);
            if (!mcode_ui_android_is_starting_run(&h.mcode) &&
                cui_get_rect(h.ui, cui_make_id(h.ui, "an-no-sdk")).w > 100.0f) break;
            ui_sleep_ms(15);
        }
        CHECK(h.mcode.emulator_open && h.mcode.emulator_active);
        CHECK(!mcode_ui_android_is_starting_run(&h.mcode));
        CHECK(strstr(h.chrome.last_notify_message, "Android SDK not found") != NULL);
        CHECK(!h.mcode.store.show_terminal_panel);

        /* 4. Configure mock SDK (1 AVD, initially offline -> mock emulator boots -> connects -> runs debug app!) */
        char mock_adb[MCODE_PATH_MAX], mock_emu[MCODE_PATH_MAX], mock_kt[MCODE_PATH_MAX];
        char mode_file[MCODE_PATH_MAX], adb_log[MCODE_PATH_MAX], raw_frame[MCODE_PATH_MAX];
        snprintf(mode_file, sizeof mode_file, "%s/online", sdk_dir);
        snprintf(adb_log, sizeof adb_log, "%s/adb.log", sdk_dir);
        snprintf(raw_frame, sizeof raw_frame, "%s/frame.raw", sdk_dir);
        {
            unsigned char frame[16 + 4 * 8 * 4];
            memset(frame, 0, sizeof frame);
            frame[0] = 4; frame[4] = 8; frame[8] = 1; /* 4x8 RGBA8888 */
            for (int i = 0; i < 32; ++i) {
                frame[16 + i * 4 + 0] = 48;
                frame[16 + i * 4 + 1] = 128;
                frame[16 + i * 4 + 2] = 220;
                frame[16 + i * 4 + 3] = 255;
            }
            FILE *ff = fopen(raw_frame, "wb");
            CHECK(ff != NULL);
            if (ff) { (void)fwrite(frame, 1, sizeof frame, ff); fclose(ff); }
        }
#ifdef _WIN32
        snprintf(mock_adb, sizeof mock_adb, "%s/adb.cmd", sdk_dir);
        snprintf(mock_emu, sizeof mock_emu, "%s/emulator.cmd", sdk_dir);
        {
            char mode_win[MCODE_PATH_MAX], raw_win[MCODE_PATH_MAX], log_win[MCODE_PATH_MAX];
            snprintf(mode_win, sizeof mode_win, "%s", mode_file);
            snprintf(raw_win, sizeof raw_win, "%s", raw_frame);
            snprintf(log_win, sizeof log_win, "%s", adb_log);
            for (char *p = mode_win; *p; ++p) if (*p == '/') *p = '\\';
            for (char *p = raw_win; *p; ++p) if (*p == '/') *p = '\\';
            for (char *p = log_win; *p; ++p) if (*p == '/') *p = '\\';
            FILE *af = fopen(mock_adb, "wb");
            CHECK(af != NULL);
            if (af) {
                fprintf(af,
                        "@echo off\r\n"
                        "if \"%%~1\"==\"devices\" goto :dev\r\n"
                        "if \"%%~3\"==\"emu\" goto :avd\r\n"
                        "if \"%%~3\"==\"exec-out\" goto :cap\r\n"
                        "if \"%%~3\"==\"install\" goto :inst\r\n"
                        "if \"%%~3\"==\"uninstall\" goto :inst\r\n"
                        "if \"%%~4\"==\"getprop\" if \"%%~5\"==\"sys.boot_completed\" ( echo 1 & exit /b 0 )\r\n"
                        "if \"%%~4\"==\"getprop\" if \"%%~5\"==\"ro.product.cpu.abi\" ( echo arm64-v8a & exit /b 0 )\r\n"
                        "if \"%%~4\"==\"pm\" if \"%%~5\"==\"path\" ( echo package:/system/framework/framework-res.apk & exit /b 0 )\r\n"
                        "if \"%%~4\"==\"pm\" if \"%%~5\"==\"clear\" goto :inst\r\n"
                        "if \"%%~4\"==\"cmd\" if \"%%~5\"==\"package\" ( echo priority=0 & echo com.example.demo/.MainActivity & exit /b 0 )\r\n"
                        "if \"%%~4\"==\"cmd\" if \"%%~5\"==\"uimode\" goto :uimode\r\n"
                        "if \"%%~4\"==\"am\" if \"%%~5\"==\"start\" goto :start\r\n"
                        ">> \"%s\" echo %%~1 %%~2 %%~3 %%~4 %%~5 %%~6 %%~7 %%~8 %%~9\r\n"
                        "exit /b 0\r\n"
                        ":dev\r\n"
                        "echo List of devices attached\r\n"
                        "if exist \"%s\" echo emulator-5554\tdevice model:sdk_gphone64_arm64\r\n"
                        "exit /b 0\r\n"
                        ":avd\r\n"
                        "echo Pixel_10a\r\n"
                        "echo OK\r\n"
                        "exit /b 0\r\n"
                        ":cap\r\n"
                        "type \"%s\"\r\n"
                        "exit /b 0\r\n"
                        ":inst\r\n"
                        ">> \"%s\" echo %%~1 %%~2 %%~3 %%~4 %%~5 %%~6 %%~7 %%~8 %%~9\r\n"
                        "echo Performing Streamed Install\r\n"
                        "echo Success\r\n"
                        "exit /b 0\r\n"
                        ":uimode\r\n"
                        "if \"%%~7\"==\"\" ( echo Night mode: no & exit /b 0 )\r\n"
                        ">> \"%s\" echo %%~1 %%~2 %%~3 %%~4 %%~5 %%~6 %%~7 %%~8 %%~9\r\n"
                        "echo Night mode: %%~7\r\n"
                        "exit /b 0\r\n"
                        ":start\r\n"
                        ">> \"%s\" echo %%~1 %%~2 %%~3 %%~4 %%~5 %%~6 %%~7 %%~8 %%~9\r\n"
                        "echo Starting: Intent { cmp=com.example.demo/.MainActivity }\r\n"
                        "echo Status: ok\r\n"
                        "exit /b 0\r\n",
                        log_win, mode_win, raw_win, log_win, log_win, log_win);
                fclose(af);
            }
            FILE *ef = fopen(mock_emu, "wb");
            CHECK(ef != NULL);
            if (ef) {
                fprintf(ef,
                        "@echo off\r\n"
                        "if \"%%~1\"==\"-list-avds\" (\r\n"
                        "  echo Pixel_10a\r\n"
                        "  exit /b 0\r\n"
                        ")\r\n"
                        "> \"%s\" echo online\r\n"
                        "exit /b 0\r\n",
                        mode_win);
                fclose(ef);
            }
        }
        _putenv_s("MCODE_ANDROID_ADB", mock_adb);
        _putenv_s("MCODE_ANDROID_EMULATOR", mock_emu);
        snprintf(mock_kt, sizeof mock_kt, "%s/keytool.cmd", sdk_dir);
        {
            FILE *kf = fopen(mock_kt, "wb");
            CHECK(kf != NULL);
            if (kf) {
                fprintf(kf,
                        "@echo off\r\n"
                        "setlocal enabledelayedexpansion\r\n"
                        "set \"MODE=\"\r\n"
                        "set \"KS=\"\r\n"
                        "set \"AL=\"\r\n"
                        ":argloop\r\n"
                        "if \"%%~1\"==\"\" goto run\r\n"
                        "if \"%%~1\"==\"-genkeypair\" set \"MODE=gen\"\r\n"
                        "if \"%%~1\"==\"-list\" set \"MODE=list\"\r\n"
                        "if \"%%~1\"==\"-certreq\" set \"MODE=certreq\"\r\n"
                        "if \"%%~1\"==\"-keystore\" ( set \"KS=%%~2\" & shift & shift & goto argloop )\r\n"
                        "if \"%%~1\"==\"-alias\" ( set \"AL=%%~2\" & shift & shift & goto argloop )\r\n"
                        "shift\r\n"
                        "goto argloop\r\n"
                        ":run\r\n"
                        "if \"%%MODE%%\"==\"gen\" (\r\n"
                        "  > \"%%KS%%\" echo %%MCODE_KS_STOREPASS%%:%%AL%%:%%MCODE_KS_KEYPASS%%\r\n"
                        "  exit /b 0\r\n"
                        ")\r\n"
                        "if \"%%MODE%%\"==\"list\" goto :check_ks\r\n"
                        "if \"%%MODE%%\"==\"certreq\" goto :check_ks\r\n"
                        "exit /b 1\r\n"
                        ":check_ks\r\n"
                        "if not exist \"%%KS%%\" ( echo Keystore file does not exist & exit /b 1 )\r\n"
                        "set /p LINE=<\"%%KS%%\"\r\n"
                        "for /f \"tokens=1,2,3 delims=:\" %%%%a in (\"!LINE!\") do ( set \"SPW=%%%%a\" & set \"SAL=%%%%b\" & set \"KPW=%%%%c\" )\r\n"
                        "if not \"%%MCODE_KS_STOREPASS%%\"==\"!SPW!\" (\r\n"
                        "  echo keytool error: java.io.IOException: Keystore password was incorrect\r\n"
                        "  exit /b 1\r\n"
                        ")\r\n"
                        "if \"%%MODE%%\"==\"list\" if \"%%AL%%\"==\"\" (\r\n"
                        "  echo Alias name: !SAL!\r\n"
                        "  echo Entry type: PrivateKeyEntry\r\n"
                        "  echo Alias name: release-key\r\n"
                        "  echo Entry type: PrivateKeyEntry\r\n"
                        "  exit /b 0\r\n"
                        ")\r\n"
                        "if not \"%%AL%%\"==\"!SAL!\" if not \"%%AL%%\"==\"release-key\" (\r\n"
                        "  echo keytool error: java.lang.Exception: Alias ^<%%AL%%^> does not exist\r\n"
                        "  exit /b 1\r\n"
                        ")\r\n"
                        "if \"%%MODE%%\"==\"certreq\" if not \"%%MCODE_KS_KEYPASS%%\"==\"!KPW!\" (\r\n"
                        "  echo keytool error: java.security.UnrecoverableKeyException: Cannot recover key\r\n"
                        "  exit /b 1\r\n"
                        ")\r\n"
                        "echo Alias name: %%AL%%\r\n"
                        "exit /b 0\r\n");
                fclose(kf);
            }
        }
        _putenv_s("MCODE_ANDROID_KEYTOOL", mock_kt);
#else
        snprintf(mock_adb, sizeof mock_adb, "%s/adb", sdk_dir);
        snprintf(mock_emu, sizeof mock_emu, "%s/emulator", sdk_dir);
        snprintf(mock_kt, sizeof mock_kt, "%s/keytool", sdk_dir);
        {
            FILE *af = fopen(mock_adb, "wb");
            CHECK(af != NULL);
            if (af) {
                fprintf(af,
                        "#!/bin/sh\n"
                        "if [ \"$1\" = \"devices\" ]; then\n"
                        "  printf 'List of devices attached\\n'\n"
                        "  if [ -f '%s' ]; then printf 'emulator-5554\\tdevice model:sdk_gphone64_arm64\\n'; fi\n"
                        "  exit 0\n"
                        "fi\n"
                        "if [ \"$3\" = \"emu\" ] && [ \"$4\" = \"avd\" ]; then printf 'Pixel_10a\\nOK\\n'; exit 0; fi\n"
                        "if [ \"$3\" = \"exec-out\" ] && [ \"$4\" = \"screencap\" ]; then cat '%s'; exit 0; fi\n"
                        "if [ \"$3\" = \"install\" ]; then echo \"$@\" >> '%s'; printf 'Performing Streamed Install\\nSuccess\\n'; exit 0; fi\n"
                        "if [ \"$3\" = \"uninstall\" ]; then echo \"$@\" >> '%s'; printf 'Success\\n'; exit 0; fi\n"
                        "if [ \"$4\" = \"getprop\" ] && [ \"$5\" = \"sys.boot_completed\" ]; then printf '1\\n'; exit 0; fi\n"
                        "if [ \"$4\" = \"getprop\" ] && [ \"$5\" = \"ro.product.cpu.abi\" ]; then printf 'arm64-v8a\\n'; exit 0; fi\n"
                        "if [ \"$4\" = \"pm\" ] && [ \"$5\" = \"path\" ]; then printf 'package:/system/framework/framework-res.apk\\n'; exit 0; fi\n"
                        "if [ \"$4\" = \"pm\" ] && [ \"$5\" = \"clear\" ]; then echo \"$@\" >> '%s'; printf 'Success\\n'; exit 0; fi\n"
                        "if [ \"$4\" = \"cmd\" ] && [ \"$5\" = \"package\" ]; then printf 'priority=0\\ncom.example.demo/.MainActivity\\n'; exit 0; fi\n"
                        "if [ \"$4\" = \"cmd\" ] && [ \"$5\" = \"uimode\" ]; then\n"
                        "  if [ -z \"$7\" ]; then printf 'Night mode: no\\n'; else echo \"$@\" >> '%s'; printf 'Night mode: %%s\\n' \"$7\"; fi\n"
                        "  exit 0\n"
                        "fi\n"
                        "if [ \"$4\" = \"am\" ] && [ \"$5\" = \"start\" ]; then echo \"$@\" >> '%s'; printf 'Starting: Intent\\nStatus: ok\\n'; exit 0; fi\n"
                        "echo \"$@\" >> '%s'\n"
                        "exit 0\n",
                        mode_file, raw_frame, adb_log, adb_log, adb_log, adb_log, adb_log, adb_log);
                fclose(af);
                chmod(mock_adb, 0755);
            }
            FILE *ef = fopen(mock_emu, "wb");
            CHECK(ef != NULL);
            if (ef) {
                fprintf(ef,
                        "#!/bin/sh\n"
                        "if [ \"$1\" = \"-list-avds\" ]; then printf 'Pixel_10a\\n'; exit 0; fi\n"
                        "touch '%s'\n"
                        "exit 0\n",
                        mode_file);
                fclose(ef);
                chmod(mock_emu, 0755);
            }
        }
        setenv("MCODE_ANDROID_ADB", mock_adb, 1);
        setenv("MCODE_ANDROID_EMULATOR", mock_emu, 1);
        {
            FILE *kf = fopen(mock_kt, "wb");
            CHECK(kf != NULL);
            if (kf) {
                fprintf(kf,
                        "#!/bin/sh\n"
                        "mode=\"\"\n"
                        "ks=\"\"\n"
                        "alias=\"\"\n"
                        "while [ $# -gt 0 ]; do\n"
                        "  case \"$1\" in\n"
                        "    -genkeypair) mode=\"gen\" ;;\n"
                        "    -list) mode=\"list\" ;;\n"
                        "    -certreq) mode=\"certreq\" ;;\n"
                        "    -keystore) ks=\"$2\"; shift ;;\n"
                        "    -alias) alias=\"$2\"; shift ;;\n"
                        "  esac\n"
                        "  shift\n"
                        "done\n"
                        "if [ \"$mode\" = \"gen\" ]; then\n"
                        "  printf '%%s:%%s:%%s\\n' \"$MCODE_KS_STOREPASS\" \"$alias\" \"$MCODE_KS_KEYPASS\" > \"$ks\"\n"
                        "  exit 0\n"
                        "fi\n"
                        "if [ \"$mode\" = \"list\" ] || [ \"$mode\" = \"certreq\" ]; then\n"
                        "  if [ ! -f \"$ks\" ]; then echo 'Keystore file does not exist'; exit 1; fi\n"
                        "  IFS=: read -r saved_pw saved_al saved_kp < \"$ks\"\n"
                        "  if [ \"$MCODE_KS_STOREPASS\" != \"$saved_pw\" ]; then\n"
                        "    echo 'keytool error: java.io.IOException: Keystore password was incorrect'\n"
                        "    exit 1\n"
                        "  fi\n"
                        "  if [ \"$mode\" = \"list\" ] && [ -z \"$alias\" ]; then\n"
                        "    printf 'Alias name: %%s\\nEntry type: PrivateKeyEntry\\nAlias name: release-key\\nEntry type: PrivateKeyEntry\\n' \"$saved_al\"\n"
                        "    exit 0\n"
                        "  fi\n"
                        "  if [ \"$alias\" != \"$saved_al\" ] && [ \"$alias\" != \"release-key\" ]; then\n"
                        "    echo \"keytool error: java.lang.Exception: Alias <$alias> does not exist\"\n"
                        "    exit 1\n"
                        "  fi\n"
                        "  if [ \"$mode\" = \"certreq\" ] && [ \"$MCODE_KS_KEYPASS\" != \"$saved_kp\" ]; then\n"
                        "    echo 'keytool error: java.security.UnrecoverableKeyException: Cannot recover key'\n"
                        "    exit 1\n"
                        "  fi\n"
                        "  echo \"Alias name: $alias\"\n"
                        "  exit 0\n"
                        "fi\n"
                        "exit 1\n");
                fclose(kf);
                chmod(mock_kt, 0755);
            }
        }
        setenv("MCODE_ANDROID_KEYTOOL", mock_kt, 1);
#endif
        /* Reset android_ui so it picks up the mock SDK fresh, and close emulator tab first */
        mcode_ui_android_shutdown(&h.mcode);
        h.mcode.emulator_open = false;
        h.mcode.emulator_active = false;
        step_frames(&h, 2);

        /* Click Run while emulator tab is closed -> opens tab, boots AVD, builds :app:assembleDebug, installs -r -t, force-stops & launches am start -W */
        h.chrome.last_notify_message[0] = '\0';
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "tb-android-run")));
        bool saw_first_run = false;
        for (int i = 0; i < 300; ++i) {
            step_frame(&h);
            if (!mcode_ui_android_is_starting_run(&h.mcode) &&
                strstr(h.chrome.last_notify_message, "Launched com.example.demo on emulator-5554") != NULL) {
                saw_first_run = true;
                break;
            }
            ui_sleep_ms(20);
        }
        CHECK(h.mcode.emulator_open && h.mcode.emulator_active);
        CHECK(!h.mcode.store.show_terminal_panel);
        CHECK(saw_first_run);
        {
            FILE *rf = fopen(run_log, "rb");
            CHECK(rf != NULL);
            if (rf) {
                char buf[512] = "";
                size_t n = fread(buf, 1, sizeof buf - 1, rf);
                buf[n] = '\0';
                fclose(rf);
                CHECK(strstr(buf, ":app:assembleDebug") != NULL);
                CHECK(strstr(buf, "--console=plain") != NULL);
            }
            FILE *lf = fopen(adb_log, "rb");
            CHECK(lf != NULL);
            if (lf) {
                char buf[2048] = "";
                size_t n = fread(buf, 1, sizeof buf - 1, lf);
                buf[n] = '\0';
                fclose(lf);
                CHECK(strstr(buf, "install -r -t") != NULL);
                CHECK(strstr(buf, "app-debug.apk") != NULL);
                CHECK(strstr(buf, "am force-stop com.example.demo") != NULL);
                CHECK(strstr(buf, "am start -W -n com.example.demo/.MainActivity") != NULL);
            }
        }
        save_screenshot(&h, "176_android_run_active_dark.png");

        /* 5. Switch to Files tab (emulator tab still exists in background), clear logs, click Run -> switches back & runs again */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-files")));
        step_frames(&h, 3);
        CHECK(h.mcode.emulator_open && !h.mcode.emulator_active);
        remove(run_log);
        remove(adb_log);
        h.chrome.last_notify_message[0] = '\0';

        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "tb-android-run")));
        step_frames(&h, 2);
        CHECK(h.mcode.emulator_open && h.mcode.emulator_active);
        bool saw_second_run = false;
        for (int i = 0; i < 240; ++i) {
            step_frame(&h);
            if (!mcode_ui_android_is_starting_run(&h.mcode) &&
                strstr(h.chrome.last_notify_message, "Launched com.example.demo on emulator-5554") != NULL) {
                saw_second_run = true;
                break;
            }
            ui_sleep_ms(20);
        }
        CHECK(saw_second_run);

        /* 5b. Emulator toolbar vertical 3-dot menu next to Stop Emulator:
         *     Release AAB signing dialog -> Create New Key Store -> wrong-password rejection ->
         *     signed release build -> per-project signing saved -> 2nd click builds directly without dialog. */
        remove(run_log);
        cui_rect stop_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-stop"));
        cui_rect more_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-more"));
        CHECK(stop_r.w >= 20.0f && more_r.w >= 20.0f);
        CHECK(stop_r.x + stop_r.w <= more_r.x + 1.0f);
        CHECK(more_r.x + more_r.w <= 1280.0f + 1.0f);

        click_rect_center(&h, more_r);
        step_frames(&h, 4);
        CHECK(cui_popover_is_open(h.ui, "an-more-pop"));
        CHECK(h.mcode.android_release_aab_path[0] == '\0');
        cui_rect aab_item_r = get_popover_rect(h.ui, "an-more-pop", "an-more-aab");
        CHECK(aab_item_r.w > 120.0f && aab_item_r.h >= 24.0f);

        /* First click on Build Release AAB opens the signing dialog (no build.gradle changes needed) */
        click_rect_center(&h, aab_item_r);
        step_frames(&h, 4);
        CHECK(!cui_popover_is_open(h.ui, "an-more-pop"));
        CHECK(mcode_ui_android_has_modal_open(&h.mcode));
        CHECK(get_dialog_rect(h.ui, "Build Release AAB", "an-aab-store-path").w > 180.0f);
        CHECK(get_dialog_rect(h.ui, "Build Release AAB", "###an-aab-browse").w > 60.0f);
        CHECK(get_dialog_rect(h.ui, "Build Release AAB", "###an-aab-create-new").w > 80.0f);
        CHECK(get_dialog_rect(h.ui, "Build Release AAB", "an-aab-store-pass").w > 180.0f);
        CHECK(get_dialog_rect(h.ui, "Build Release AAB", "an-aab-key-alias").w > 120.0f);
        CHECK(get_dialog_rect(h.ui, "Build Release AAB", "an-aab-key-pass").w > 120.0f);
        save_screenshot(&h, "182_android_aab_dialog_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "183_android_aab_dialog_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Browse… defaults to the project root folder */
        test_file_dialog_capture fd_cap;
        memset(&fd_cap, 0, sizeof fd_cap);
        mcode_ui_set_test_file_dialog(test_capture_file_dialog, &fd_cap);
        click_rect_center(&h, get_dialog_rect(h.ui, "Build Release AAB", "###an-aab-browse"));
        step_frames(&h, 2);
        CHECK(fd_cap.calls == 1 && !fd_cap.last_save);
        CHECK_STR(fd_cap.last_dir, android_dir);
        CHECK_STR(fd_cap.last_filter, "");

        /* Switch to Create New Key Store inline view, verify Save As… defaults to project root, create keystore */
        click_rect_center(&h, get_dialog_rect(h.ui, "Build Release AAB", "###an-aab-create-new"));
        step_frames(&h, 4);
        cui_rect ks_path_r = get_dialog_rect(h.ui, "Build Release AAB", "an-ks-path");
        cui_rect ks_pass_r = get_dialog_rect(h.ui, "Build Release AAB", "an-ks-pass");
        cui_rect ks_conf_r = get_dialog_rect(h.ui, "Build Release AAB", "an-ks-confirm");
        cui_rect ks_sub_r = get_dialog_rect(h.ui, "Build Release AAB", "###an-ks-submit");
        CHECK(ks_path_r.w > 180.0f && ks_pass_r.w > 120.0f && ks_conf_r.w > 120.0f && ks_sub_r.w > 100.0f);
        save_screenshot(&h, "184_android_create_keystore_dark.png");

        char created_ks[MCODE_PATH_MAX];
        snprintf(created_ks, sizeof created_ks, "%s/upload-test.jks", sdk_dir);
        snprintf(fd_cap.return_path, sizeof fd_cap.return_path, "%s", created_ks);
        click_rect_center(&h, get_dialog_rect(h.ui, "Build Release AAB", "###an-ks-browse"));
        step_frames(&h, 2);
        CHECK(fd_cap.calls == 2 && fd_cap.last_save);
        CHECK_STR(fd_cap.last_dir, android_dir);
        CHECK_STR(fd_cap.last_default_name, "upload-keystore.jks");
        CHECK_STR(fd_cap.last_filter, "");
        mcode_ui_set_test_file_dialog(NULL, NULL);

        click_rect_center(&h, ks_pass_r);
        step_frames(&h, 2);
        type_text(&h, "releasepass1");
        click_rect_center(&h, ks_conf_r);
        step_frames(&h, 2);
        type_text(&h, "releasepass1");
        step_frames(&h, 2);
        h.chrome.last_notify_message[0] = '\0';
        click_rect_center(&h, get_dialog_rect(h.ui, "Build Release AAB", "###an-ks-submit"));
        step_frames(&h, 4);
        CHECK(strstr(h.chrome.last_notify_message, "Keystore created") != NULL);
        {
            FILE *ksf = fopen(created_ks, "rb");
            CHECK(ksf != NULL);
            if (ksf) fclose(ksf);
        }
        /* Back on Sign view with path/alias/passwords pre-filled */
        CHECK(mcode_ui_android_has_modal_open(&h.mcode));
        cui_rect spw_r = get_dialog_rect(h.ui, "Build Release AAB", "an-aab-store-pass");
        CHECK(spw_r.w > 180.0f);

        /* Wrong keystore password must fail verification immediately, keep dialog open, and NOT save signing */
        click_rect_center(&h, spw_r);
        step_frames(&h, 2);
        press_key(&h, CUI_KEY_A, CUI_MOD_PRIMARY);
        press_key(&h, CUI_KEY_BACKSPACE, 0);
        type_text(&h, "wrongpass");
        step_frames(&h, 2);
        click_rect_center(&h, get_dialog_rect(h.ui, "Build Release AAB", "###an-aab-submit"));
        step_frames(&h, 3);
        CHECK(mcode_ui_android_has_modal_open(&h.mcode));
        ap = mcode_store_find_project(&h.mcode.store, android_pid);
        CHECK(ap != NULL && ap->android_sign_store_path[0] == '\0');

        /* Fix keystore password, but enter WRONG key password -> must reject key password and NOT save */
        spw_r = get_dialog_rect(h.ui, "Build Release AAB", "an-aab-store-pass");
        click_rect_center(&h, spw_r);
        step_frames(&h, 2);
        press_key(&h, CUI_KEY_A, CUI_MOD_PRIMARY);
        press_key(&h, CUI_KEY_BACKSPACE, 0);
        type_text(&h, "releasepass1");
        cui_rect kpw_in_r = get_dialog_rect(h.ui, "Build Release AAB", "an-aab-key-pass");
        click_rect_center(&h, kpw_in_r);
        step_frames(&h, 2);
        press_key(&h, CUI_KEY_A, CUI_MOD_PRIMARY);
        press_key(&h, CUI_KEY_BACKSPACE, 0);
        type_text(&h, "badkeypass");
        step_frames(&h, 2);
        click_rect_center(&h, get_dialog_rect(h.ui, "Build Release AAB", "###an-aab-submit"));
        step_frames(&h, 3);
        CHECK(mcode_ui_android_has_modal_open(&h.mcode));
        ap = mcode_store_find_project(&h.mcode.store, android_pid);
        CHECK(ap != NULL && ap->android_sign_store_path[0] == '\0');

        /* Click the alias picker icon right next to Key Alias -> lists keystore aliases */
        cui_rect alias_in_r = get_dialog_rect(h.ui, "Build Release AAB", "an-aab-key-alias");
        cui_rect alias_btn_r = get_dialog_rect(h.ui, "Build Release AAB", CUI_ICON_KEY_ROUND);
        kpw_in_r = get_dialog_rect(h.ui, "Build Release AAB", "an-aab-key-pass");
        CHECK(alias_btn_r.w >= 30.0f && alias_btn_r.h >= 30.0f);
        CHECK(alias_in_r.x + alias_in_r.w <= alias_btn_r.x + 1.0f);
        CHECK(fabsf(alias_in_r.y - kpw_in_r.y) <= 1.5f);
        click_rect_center(&h, alias_btn_r);
        step_frames(&h, 4);
        cui_push_id_int(h.ui, (int)(cui_make_id(h.ui, "Build Release AAB") ^ 0xD1A106u));
        bool alias_pop_open = cui_popover_is_open(h.ui, "an-aab-alias-pop");
        cui_rect al_row0 = get_popover_indexed_rect(h.ui, "an-aab-alias-pop", 0, "an-aab-alias-row");
        cui_rect al_row1 = get_popover_indexed_rect(h.ui, "an-aab-alias-pop", 1, "an-aab-alias-row");
        cui_pop_id(h.ui);
        CHECK(alias_pop_open && al_row0.w > 120.0f && al_row1.w > 120.0f);
        save_screenshot(&h, "185_android_alias_picker_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "186_android_alias_picker_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);
        /* Pick the second alias ("release-key") then switch back to "upload" */
        click_rect_center(&h, al_row1);
        step_frames(&h, 3);
        cui_push_id_int(h.ui, (int)(cui_make_id(h.ui, "Build Release AAB") ^ 0xD1A106u));
        CHECK(!cui_popover_is_open(h.ui, "an-aab-alias-pop"));
        cui_pop_id(h.ui);
        alias_btn_r = get_dialog_rect(h.ui, "Build Release AAB", CUI_ICON_KEY_ROUND);
        click_rect_center(&h, alias_btn_r);
        step_frames(&h, 4);
        cui_push_id_int(h.ui, (int)(cui_make_id(h.ui, "Build Release AAB") ^ 0xD1A106u));
        al_row0 = get_popover_indexed_rect(h.ui, "an-aab-alias-pop", 0, "an-aab-alias-row");
        cui_pop_id(h.ui);
        click_rect_center(&h, al_row0);
        step_frames(&h, 3);

        /* Fix key password -> verification succeeds, signing info is SAVED immediately, then build runs */
        kpw_in_r = get_dialog_rect(h.ui, "Build Release AAB", "an-aab-key-pass");
        click_rect_center(&h, kpw_in_r);
        step_frames(&h, 2);
        press_key(&h, CUI_KEY_A, CUI_MOD_PRIMARY);
        press_key(&h, CUI_KEY_BACKSPACE, 0);
        type_text(&h, "releasepass1");
        step_frames(&h, 2);

        h.chrome.last_notify_message[0] = '\0';
        click_rect_center(&h, get_dialog_rect(h.ui, "Build Release AAB", "###an-aab-submit"));
        step_frames(&h, 2);
        CHECK(!mcode_ui_android_has_modal_open(&h.mcode));
        /* Saved immediately upon key-password verification, before waiting for Gradle to finish */
        ap = mcode_store_find_project(&h.mcode.store, android_pid);
        CHECK(ap != NULL);
        if (ap) {
            CHECK(strstr(ap->android_sign_store_path, "upload-test.jks") != NULL);
            CHECK_STR(ap->android_sign_store_pass, "releasepass1");
            CHECK_STR(ap->android_sign_key_alias, "upload");
            CHECK_STR(ap->android_sign_key_pass, "releasepass1");
        }
        char built_aab[MCODE_PATH_MAX];
        snprintf(built_aab, sizeof built_aab,
                 "%s/app/build/outputs/bundle/release/app-release.aab", android_dir);
        bool saw_aab_build = false;
        for (int i = 0; i < 300; ++i) {
            step_frame(&h);
            if (strstr(h.chrome.last_notify_message, "Built signed app-release.aab") != NULL) {
                saw_aab_build = true;
                break;
            }
            ui_sleep_ms(20);
        }
        step_frames(&h, 3);
        CHECK(saw_aab_build);
        CHECK(!mcode_ui_android_has_modal_open(&h.mcode));
        CHECK(!h.mcode.store.show_terminal_panel);
        {
            FILE *af = fopen(built_aab, "rb");
            CHECK(af != NULL);
            if (af) fclose(af);
            FILE *rf = fopen(run_log, "rb");
            CHECK(rf != NULL);
            if (rf) {
                char rbuf[1024] = "";
                size_t rn = fread(rbuf, 1, sizeof rbuf - 1, rf);
                rbuf[rn] = '\0';
                fclose(rf);
                CHECK(strstr(rbuf, ":app:bundleRelease") != NULL);
                CHECK(strstr(rbuf, "-Pandroid.injected.signing.store.file=") != NULL);
                CHECK(strstr(rbuf, "-Pandroid.injected.signing.store.password=releasepass1") != NULL);
                CHECK(strstr(rbuf, "-Pandroid.injected.signing.key.alias=upload") != NULL);
                CHECK(strstr(rbuf, "-Pandroid.injected.signing.key.password=releasepass1") != NULL);
            }
        }
        ap = mcode_store_find_project(&h.mcode.store, android_pid);
        CHECK(ap != NULL);
        if (ap) {
            CHECK(strstr(ap->android_sign_store_path, "upload-test.jks") != NULL);
            CHECK_STR(ap->android_sign_store_pass, "releasepass1");
            CHECK_STR(ap->android_sign_key_alias, "upload");
            CHECK_STR(ap->android_sign_key_pass, "releasepass1");
        }

        /* Re-opening 3-dot menu now surfaces Release Signing… and Reveal Release AAB alongside ADB tools */
        step_frames(&h, 3);
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-more")));
        step_frames(&h, 4);
        CHECK(cui_popover_is_open(h.ui, "an-more-pop"));
        CHECK(strstr(h.mcode.android_release_aab_path, "app-release.aab") != NULL);
        CHECK(get_popover_rect(h.ui, "an-more-pop", "an-more-run").w > 120.0f);
        CHECK(get_popover_rect(h.ui, "an-more-pop", "an-more-aab").w > 120.0f);
        CHECK(get_popover_rect(h.ui, "an-more-pop", "an-more-signing").w > 120.0f);
        CHECK(get_popover_rect(h.ui, "an-more-pop", "an-more-reveal-aab").w > 120.0f);
        CHECK(get_popover_rect(h.ui, "an-more-pop", "an-more-force-stop").w > 120.0f);
        CHECK(get_popover_rect(h.ui, "an-more-pop", "an-more-clear-data").w > 120.0f);
        CHECK(get_popover_rect(h.ui, "an-more-pop", "an-more-app-info").w > 120.0f);
        CHECK(get_popover_rect(h.ui, "an-more-pop", "an-more-uninstall").w > 120.0f);
        CHECK(get_popover_rect(h.ui, "an-more-pop", "an-more-install-apk").w > 120.0f);
        CHECK(get_popover_rect(h.ui, "an-more-pop", "an-more-dark-mode").w > 120.0f);
        CHECK(get_popover_rect(h.ui, "an-more-pop", "an-more-restart-adb").w > 120.0f);
        save_screenshot(&h, "180_android_more_menu_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "181_android_more_menu_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Second Build Release AAB click reuses saved project signing directly without opening dialog */
        remove(run_log);
        remove(built_aab);
        h.chrome.last_notify_message[0] = '\0';
        click_rect_center(&h, get_popover_rect(h.ui, "an-more-pop", "an-more-aab"));
        step_frames(&h, 2);
        CHECK(!mcode_ui_android_has_modal_open(&h.mcode));
        bool saw_second_aab = false;
        for (int i = 0; i < 300; ++i) {
            step_frame(&h);
            if (strstr(h.chrome.last_notify_message, "Built signed app-release.aab") != NULL) {
                saw_second_aab = true;
                break;
            }
            ui_sleep_ms(20);
        }
        CHECK(saw_second_aab);
        CHECK(!mcode_ui_android_has_modal_open(&h.mcode));
        /* Success toast includes clickable Show in Finder/Explorer action that reveals the built .aab */
        {
            test_reveal_file_capture rev_cap;
            memset(&rev_cap, 0, sizeof rev_cap);
            mcode_ui_set_test_reveal_file(test_capture_reveal_file, &rev_cap);
            step_frames(&h, 6);
            int th = h.chrome.last_notify_handle;
            CHECK(th > 0);
            cui_push_id_int(h.ui, th);
            cui_rect reveal_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, app_reveal_in_file_manager_label()));
            cui_pop_id(h.ui);
            CHECK(reveal_btn_r.w > 70.0f && reveal_btn_r.h >= 22.0f);
            click_rect_center(&h, reveal_btn_r);
            step_frames(&h, 3);
            mcode_ui_set_test_reveal_file(NULL, NULL);
            CHECK(rev_cap.calls == 1);
            CHECK(strstr(rev_cap.last_path, "app-release.aab") != NULL);
        }

        /* Release Signing… opens pre-filled dialog with Clear Saved button */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-more")));
        step_frames(&h, 4);
        click_rect_center(&h, get_popover_rect(h.ui, "an-more-pop", "an-more-signing"));
        step_frames(&h, 4);
        CHECK(mcode_ui_android_has_modal_open(&h.mcode));
        cui_rect clear_r = get_dialog_rect(h.ui, "Build Release AAB", "###an-aab-clear-saved");
        CHECK(clear_r.w > 70.0f);
        click_rect_center(&h, clear_r);
        step_frames(&h, 3);
        ap = mcode_store_find_project(&h.mcode.store, android_pid);
        CHECK(ap != NULL && ap->android_sign_store_path[0] == '\0');
        press_key(&h, CUI_KEY_ESCAPE, 0);
        step_frames(&h, 3);
        CHECK(!mcode_ui_android_has_modal_open(&h.mcode));

        /* Re-open 3-dot menu for ADB tools checks */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-more")));
        step_frames(&h, 4);
        CHECK(cui_popover_is_open(h.ui, "an-more-pop"));

        /* Trigger Clear App Data -> verify pm clear + success toast */
        remove(adb_log);
        h.chrome.last_notify_message[0] = '\0';
        click_rect_center(&h, get_popover_rect(h.ui, "an-more-pop", "an-more-clear-data"));
        bool saw_clear_data = false;
        for (int i = 0; i < 120; ++i) {
            step_frame(&h);
            if (strstr(h.chrome.last_notify_message, "Cleared app data for com.example.demo") != NULL) {
                saw_clear_data = true;
                break;
            }
            ui_sleep_ms(15);
        }
        CHECK(!cui_popover_is_open(h.ui, "an-more-pop"));
        CHECK(saw_clear_data);

        /* Trigger Uninstall App -> verify adb uninstall + success toast */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-more")));
        step_frames(&h, 4);
        CHECK(cui_popover_is_open(h.ui, "an-more-pop"));
        h.chrome.last_notify_message[0] = '\0';
        click_rect_center(&h, get_popover_rect(h.ui, "an-more-pop", "an-more-uninstall"));
        bool saw_uninstall = false;
        for (int i = 0; i < 120; ++i) {
            step_frame(&h);
            if (strstr(h.chrome.last_notify_message, "Uninstalled com.example.demo") != NULL) {
                saw_uninstall = true;
                break;
            }
            ui_sleep_ms(15);
        }
        CHECK(saw_uninstall);

        /* Trigger Toggle Dark Mode -> verify cmd uimode night yes + success toast */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-more")));
        step_frames(&h, 4);
        h.chrome.last_notify_message[0] = '\0';
        click_rect_center(&h, get_popover_rect(h.ui, "an-more-pop", "an-more-dark-mode"));
        bool saw_dark = false;
        for (int i = 0; i < 120; ++i) {
            step_frame(&h);
            if (strstr(h.chrome.last_notify_message, "Switched Android to Dark mode") != NULL) {
                saw_dark = true;
                break;
            }
            ui_sleep_ms(15);
        }
        CHECK(saw_dark);

        /* Trigger Restart ADB Server -> verify kill-server + start-server + toast */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-btn-more")));
        step_frames(&h, 4);
        h.chrome.last_notify_message[0] = '\0';
        click_rect_center(&h, get_popover_rect(h.ui, "an-more-pop", "an-more-restart-adb"));
        bool saw_restart_adb = false;
        for (int i = 0; i < 120; ++i) {
            step_frame(&h);
            if (strstr(h.chrome.last_notify_message, "Restarted ADB server") != NULL) {
                saw_restart_adb = true;
                break;
            }
            ui_sleep_ms(15);
        }
        CHECK(saw_restart_adb);

        {
            FILE *lf = fopen(adb_log, "rb");
            CHECK(lf != NULL);
            if (lf) {
                char lbuf[2048] = "";
                size_t ln = fread(lbuf, 1, sizeof lbuf - 1, lf);
                lbuf[ln] = '\0';
                fclose(lf);
                CHECK(strstr(lbuf, "pm clear com.example.demo") != NULL);
                CHECK(strstr(lbuf, "uninstall com.example.demo") != NULL);
                CHECK(strstr(lbuf, "cmd uimode night yes") != NULL);
                CHECK(strstr(lbuf, "kill-server") != NULL);
                CHECK(strstr(lbuf, "start-server") != NULL);
            }
        }

        /* 6. Switching to PlainApp hides Run button; remote Android project also hides Run button */
        click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "rs-tab-android-x")));
        step_frames(&h, 2);
        pp = mcode_store_find_project(&h.mcode.store, plain_pid);
        mcode_thread *pt1 = pp ? mcode_store_add_thread(&h.mcode.store, pp, "Plain Thread 1",
                                                        APP_AGENT_CLAUDE, "", false, plain_dir, "") : NULL;
        CHECK(pt1 != NULL);
        char pt1_id[MCODE_ID_MAX] = "";
        if (pt1) { pt1->is_draft = false; snprintf(pt1_id, sizeof pt1_id, "%s", pt1->id); }
        mcode_ui_select_thread(&h.mcode, pt1_id);
        step_frames(&h, 3);
        CHECK(mcode_ui_active_android_project_kind(&h.mcode) == 0);
        /* Clicking stale cached Run rect must have no effect on a non-Android project */
        click_rect_center(&h, run_btn_r);
        step_frames(&h, 2);
        CHECK(!h.mcode.emulator_open && !h.mcode.emulator_active);

        char fake_rem_path[MCODE_PATH_MAX];
        snprintf(fake_rem_path, sizeof fake_rem_path, "%s/rem-slot", plain_dir);
        mcode_project *rp = mcode_store_add_project(&h.mcode.store, fake_rem_path, "RemoteDroid");
        CHECK(rp != NULL);
        char remote_pid[MCODE_ID_MAX] = "";
        char rt_id[MCODE_ID_MAX] = "";
        if (rp) {
            snprintf(remote_pid, sizeof remote_pid, "%s", rp->id);
            snprintf(rp->path, sizeof rp->path, "%s", android_dir);
            snprintf(rp->remote_worker_id, sizeof rp->remote_worker_id, "wrk-test-android");
            snprintf(rp->remote_project_id, sizeof rp->remote_project_id, "rproj-android");
            mcode_thread *rt = mcode_store_add_thread(&h.mcode.store, rp, "Remote Droid Thread",
                                                      APP_AGENT_CLAUDE, "", false, android_dir, "");
            CHECK(rt != NULL);
            if (rt) {
                rt->is_draft = false;
                snprintf(rt->remote_worker_id, sizeof rt->remote_worker_id, "wrk-test-android");
                snprintf(rt->remote_thread_id, sizeof rt->remote_thread_id, "rthr-android");
                snprintf(rt_id, sizeof rt_id, "%s", rt->id);
                mcode_ui_select_thread(&h.mcode, rt_id);
            }
        }
        step_frames(&h, 3);
        CHECK(mcode_ui_active_android_project_kind(&h.mcode) == 0);

        /* Clean up all temporary projects, threads, terminals, emulator state, and env vars */
        if (rt_id[0]) mcode_store_remove_thread(&h.mcode.store, rt_id);
        if (remote_pid[0]) mcode_store_remove_project(&h.mcode.store, remote_pid);
        if (android_pid[0]) mcode_ui_remove_project(&h.mcode, h.ui, android_pid);
        if (plain_pid[0]) mcode_ui_remove_project(&h.mcode, h.ui, plain_pid);
        h.mcode.emulator_open = false;
        h.mcode.emulator_active = false;
        h.mcode.emulator_auto_opened = false;
        h.mcode.android_project_checked_path[0] = '\0';
        h.mcode.android_tab_synced_path[0] = '\0';
        h.mcode.android_project_kind = 0;
        h.mcode.android_release_aab_path[0] = '\0';
        cui_popover_close(h.ui, "an-more-pop");
        mcode_ui_android_shutdown(&h.mcode);
        snprintf(h.mcode.store.selected_project_id, sizeof h.mcode.store.selected_project_id,
                 "%s", saved_sel_pid);
        if (saved_sel_tid[0] && mcode_store_find_thread(&h.mcode.store, saved_sel_tid)) {
            mcode_ui_select_thread(&h.mcode, saved_sel_tid);
        } else {
            snprintf(h.mcode.store.selected_thread_id, sizeof h.mcode.store.selected_thread_id,
                     "%s", saved_sel_tid);
        }
        h.mcode.store.show_sidebar = saved_sidebar;
        h.mcode.store.show_diff_panel = saved_diff;
        h.mcode.store.show_terminal_panel = saved_term;
        h.mcode.store.diff_ratio = saved_diff_ratio;
        h.chrome.settings.appearance.theme_mode = saved_theme;
        snprintf(h.chrome.settings.mcode.android_sdk_path,
                 sizeof h.chrome.settings.mcode.android_sdk_path, "%s", saved_sdk_setting);
#ifdef _WIN32
        _putenv_s("MCODE_ANDROID_ADB", old_adb);
        _putenv_s("MCODE_ANDROID_EMULATOR", old_emu);
        _putenv_s("MCODE_ANDROID_GRPC_DIR", old_gdir);
        _putenv_s("MCODE_ANDROID_KEYTOOL", old_kt);
#else
        if (old_adb[0]) setenv("MCODE_ANDROID_ADB", old_adb, 1);
        else unsetenv("MCODE_ANDROID_ADB");
        if (old_emu[0]) setenv("MCODE_ANDROID_EMULATOR", old_emu, 1);
        else unsetenv("MCODE_ANDROID_EMULATOR");
        if (old_gdir[0]) setenv("MCODE_ANDROID_GRPC_DIR", old_gdir, 1);
        else unsetenv("MCODE_ANDROID_GRPC_DIR");
        if (old_kt[0]) setenv("MCODE_ANDROID_KEYTOOL", old_kt, 1);
        else unsetenv("MCODE_ANDROID_KEYTOOL");
#endif
        cui_input_mouse_leave(h.ui);
        step_frames(&h, 4);
    }

    /* Per-project workspace state preservation: open files, active tab, dirty buffers,
     * editor/diff/file-tree scrolls (>300 frames CUI GC), expanded folders, commit draft,
     * project search state, thread switching, and background-dirty Quit guard. */
    {
        char saved_sel_pid[MCODE_ID_MAX], saved_sel_tid[MCODE_ID_MAX];
        snprintf(saved_sel_pid, sizeof saved_sel_pid, "%s", h.mcode.store.selected_project_id);
        snprintf(saved_sel_tid, sizeof saved_sel_tid, "%s", h.mcode.store.selected_thread_id);
        bool saved_sidebar = h.mcode.store.show_sidebar;
        bool saved_diff = h.mcode.store.show_diff_panel;
        bool saved_term = h.mcode.store.show_terminal_panel;
        bool saved_files_exp = h.mcode.store.files_expanded;
        bool saved_chg_exp = h.mcode.store.changes_expanded;
        app_theme_mode saved_theme = h.chrome.settings.appearance.theme_mode;

        char dir_a[MCODE_PATH_MAX], dir_b[MCODE_PATH_MAX], err[256] = "";
        make_temp_dir(dir_a, sizeof dir_a, "ws-alpha");
        make_temp_dir(dir_b, sizeof dir_b, "ws-beta");
        CHECK(mcode_git_init_repo(dir_a, err, sizeof err));
        CHECK(mcode_git_init_repo(dir_b, err, sizeof err));
        const char *gname[] = { "git", "config", "user.name", "Test", NULL };
        const char *gemail[] = { "git", "config", "user.email", "t@t", NULL };
        run_git(dir_a, gname); run_git(dir_a, gemail);
        run_git(dir_b, gname); run_git(dir_b, gemail);

        /* Build a 220-line file + nested folder + 30 files for real editor & file-tree scroll */
        mcode_str long_a, long_b;
        mcode_str_init(&long_a);
        mcode_str_init(&long_b);
        for (int li = 1; li <= 220; ++li) {
            char line[96];
            snprintf(line, sizeof line, "int alpha_line_%03d = %d; // ALPHA_MARK\n", li, li);
            mcode_str_append_cstr(&long_a, line);
            snprintf(line, sizeof line, "int beta_line_%03d = %d; // BETA_MARK\n", li, li);
            mcode_str_append_cstr(&long_b, line);
        }
        CHECK(mcode_file_write(dir_a, "long_a.c", long_a.data, long_a.len, err, sizeof err));
        CHECK(mcode_file_write(dir_a, "sub/nested_a.c", "int nested_a = 1;\n", 18, err, sizeof err));
        CHECK(mcode_file_write(dir_b, "long_b.c", long_b.data, long_b.len, err, sizeof err));
        CHECK(mcode_file_write(dir_b, "sub/nested_b.c", "int nested_b = 2;\n", 18, err, sizeof err));
        for (int fi = 0; fi < 30; ++fi) {
            char rel[32];
            snprintf(rel, sizeof rel, "z_item_%02d.txt", fi);
            CHECK(mcode_file_write(dir_a, rel, "x\n", 2, err, sizeof err));
            CHECK(mcode_file_write(dir_b, rel, "y\n", 2, err, sizeof err));
        }
        CHECK(mcode_git_commit_all(dir_a, "init alpha", err, sizeof err));
        CHECK(mcode_git_commit_all(dir_b, "init beta", err, sizeof err));

        /* Make a modified file in Project A so we also test diff tab preservation */
        mcode_str_append_cstr(&long_a, "// appended change in alpha\n");
        CHECK(mcode_file_write(dir_a, "long_a.c", long_a.data, long_a.len, err, sizeof err));
        mcode_str_free(&long_a);
        mcode_str_free(&long_b);

        char pa_id[MCODE_ID_MAX] = "", pb_id[MCODE_ID_MAX] = "";
        char tid_a1[MCODE_ID_MAX] = "", tid_a2[MCODE_ID_MAX] = "", tid_b1[MCODE_ID_MAX] = "";
        mcode_project *pa = mcode_store_add_project(&h.mcode.store, dir_a, "WS Alpha");
        if (pa) snprintf(pa_id, sizeof pa_id, "%s", pa->id);
        mcode_project *pb = mcode_store_add_project(&h.mcode.store, dir_b, "WS Beta");
        if (pb) snprintf(pb_id, sizeof pb_id, "%s", pb->id);
        /* Re-fetch after second add_project in case projects[] reallocated. */
        pa = pa_id[0] ? mcode_store_find_project(&h.mcode.store, pa_id) : NULL;
        pb = pb_id[0] ? mcode_store_find_project(&h.mcode.store, pb_id) : NULL;
        CHECK(pa != NULL && pb != NULL);
        if (pa && pb) {
            mcode_thread *ta1 = mcode_store_add_thread(&h.mcode.store, pa, "Alpha Thread 1",
                                                       APP_AGENT_CLAUDE, "", false, pa->path, "main");
            if (ta1) snprintf(tid_a1, sizeof tid_a1, "%s", ta1->id);
            mcode_thread *ta2 = mcode_store_add_thread(&h.mcode.store, pa, "Alpha Thread 2",
                                                       APP_AGENT_CLAUDE, "", false, pa->path, "main");
            if (ta2) snprintf(tid_a2, sizeof tid_a2, "%s", ta2->id);
            mcode_thread *tb1 = mcode_store_add_thread(&h.mcode.store, pb, "Beta Thread 1",
                                                       APP_AGENT_CLAUDE, "", false, pb->path, "main");
            if (tb1) snprintf(tid_b1, sizeof tid_b1, "%s", tb1->id);

            /* Put Alpha and Beta at top of sidebar so both headers are visible */
            mcode_ui_promote_project(&h.mcode, pa_id);
            mcode_ui_promote_project(&h.mcode, pb_id);
            h.mcode.store.show_sidebar = true;
            h.mcode.store.show_diff_panel = true;
            h.mcode.store.show_terminal_panel = false;
            h.mcode.store.files_expanded = true;
            h.mcode.store.changes_expanded = false;
            h.mcode.project_search_open = false;
            h.mcode.project_search_active = false;
            cui_scroll_to(h.ui, "sidebar-threads", 0.0f);
            mcode_ui_select_thread(&h.mcode, tid_a1);
            step_frames(&h, 4);

            /* 1. Open file + diff tab in Project A, edit file (dirty), scroll editor, expand sub/, scroll file tree */
            mcode_ui_open_file_preview(&h.mcode, h.ui, dir_a, "long_a.c");
            if (h.mcode.git_file_count > 0) mcode_ui_open_diff_file(&h.mcode, 0);
            step_frames(&h, 3);
            CHECK(h.mcode.tab_count == 2);
            h.mcode.active_tab = 0;
            step_frames(&h, 3);
            CHECK(h.mcode.tabs[0].kind == MCODE_TAB_FILE && !h.mcode.tabs[0].dirty);

            /* Make unsaved edit in long_a.c */
            cui_push_id_int(h.ui, h.mcode.tabs[0].id);
            cui_push_id_int(h.ui, h.mcode.tabs[0].reload_gen);
            cui_rect ed_a = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-editor"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(ed_a.w > 120.0f && ed_a.h > 120.0f);
            if (ed_a.w > 120.0f && ed_a.h > 120.0f) {
                click_rect_center(&h, (cui_rect){ ed_a.x + 80.0f, ed_a.y + 18.0f, 2.0f, 2.0f });
                type_text(&h, "/* ALPHA_UNSAVED */ ");
                step_frames(&h, 2);
                CHECK(h.mcode.tabs[0].dirty);
                /* Scroll long_a.c well down via mouse wheel */
                cui_input_mouse_move(h.ui, ed_a.x + ed_a.w * 0.5f, ed_a.y + ed_a.h * 0.5f);
                for (int si = 0; si < 25; ++si) {
                    cui_input_scroll(h.ui, 0.0f, -3.0f);
                    step_frame(&h);
                }
                step_frames(&h, 2);
            }

            /* Expand sub/ in Project A file tree and scroll file tree down */
            int sub_idx_a = mcode_file_tree_find_node(&h.mcode.file_tree, "sub");
            CHECK(sub_idx_a >= 0);
            if (sub_idx_a >= 0) mcode_ui_toggle_file_tree_node(&h.mcode, sub_idx_a);
            step_frames(&h, 3);
            char exp_sc_a[48];
            mcode_ui_ws_scroll_id(&h.mcode, "exp-files-scroll", exp_sc_a, sizeof exp_sc_a);
            cui_scroll_to(h.ui, exp_sc_a, 160.0f);
            step_frames(&h, 10);
            cui_rect fv_a_before = cui_get_rect(h.ui, cui_make_id(h.ui, exp_sc_a));
            cui_rect fl_a_before = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-files-list"));
            float tree_scroll_a_before = fv_a_before.y - fl_a_before.y;
            CHECK(tree_scroll_a_before > 40.0f);

            /* Set sidebar commit message & search query in Project A */
            snprintf(h.mcode.sidebar_commit_msg, sizeof h.mcode.sidebar_commit_msg, "wip: alpha commit");
            snprintf(h.mcode.project_search_query, sizeof h.mcode.project_search_query, "ALPHA_MARK");
            snprintf(h.mcode.project_search_root, sizeof h.mcode.project_search_root, "%s", dir_a);

            /* 2. Click Project B header in sidebar -> clean switch, no blocking unsaved modal */
            cui_push_id(h.ui, pb_id);
            cui_rect pb_hdr = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);
            CHECK(pb_hdr.w > 40.0f && pb_hdr.h >= 20.0f);
            click_rect_center(&h, pb_hdr);
            step_frames(&h, 4);
            CHECK(!h.mcode.unsaved_dialog_open);
            CHECK_STR(h.mcode.store.selected_project_id, pb_id);
            CHECK(h.mcode.tab_count == 0 && h.mcode.active_tab == -1);
            CHECK_STR(h.mcode.sidebar_commit_msg, "");
            CHECK_STR(h.mcode.project_search_query, "");
            int sub_idx_b = mcode_file_tree_find_node(&h.mcode.file_tree, "sub");
            CHECK(sub_idx_b >= 0 && !h.mcode.file_tree.nodes[sub_idx_b].expanded);

            /* Open long_b.c in Project B, scroll it, and set B's commit message */
            mcode_ui_open_file_preview(&h.mcode, h.ui, dir_b, "long_b.c");
            snprintf(h.mcode.sidebar_commit_msg, sizeof h.mcode.sidebar_commit_msg, "wip: beta commit");
            step_frames(&h, 3);
            CHECK(h.mcode.tab_count == 1 && h.mcode.active_tab == 0);
            cui_push_id_int(h.ui, h.mcode.tabs[0].id);
            cui_push_id_int(h.ui, h.mcode.tabs[0].reload_gen);
            cui_rect ed_b = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-editor"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            if (ed_b.w > 120.0f && ed_b.h > 120.0f) {
                cui_input_mouse_move(h.ui, ed_b.x + ed_b.w * 0.5f, ed_b.y + ed_b.h * 0.5f);
                for (int si = 0; si < 10; ++si) {
                    cui_input_scroll(h.ui, 0.0f, -3.0f);
                    step_frame(&h);
                }
            }

            /* Step >300 frames in Project B so CUI's state GC runs and verify Alpha's states stay alive */
            step_frames(&h, 365);

            /* 3. Quit request while viewing clean Project B STILL warns about Alpha's dirty file! */
            h.chrome.quit_confirmed = false;
            CHECK(!app_chrome_request_quit(&h.chrome));
            CHECK(h.mcode.unsaved_dialog_open && h.mcode.unsaved_action == MCODE_UNSAVED_QUIT);
            press_key(&h, CUI_KEY_ESCAPE, 0);
            step_frames(&h, 2);
            CHECK(!h.mcode.unsaved_dialog_open && !h.chrome.quit_confirmed);

            /* 4. Click Project A header in sidebar -> restores Alpha's open files, active tab, dirty edits, scrolls, tree, commit msg, search */
            cui_push_id(h.ui, pa_id);
            cui_rect pa_hdr = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);
            CHECK(pa_hdr.w > 40.0f && pa_hdr.h >= 20.0f);
            click_rect_center(&h, pa_hdr);
            step_frames(&h, 5);
            CHECK_STR(h.mcode.store.selected_project_id, pa_id);
            CHECK(h.mcode.tab_count == 2 && h.mcode.active_tab == 0);
            if (h.mcode.tab_count >= 2) {
                CHECK(h.mcode.tabs[0].kind == MCODE_TAB_FILE && h.mcode.tabs[0].dirty);
                CHECK_STR(h.mcode.tabs[0].rel_path, "long_a.c");
                CHECK(h.mcode.tabs[0].text && strstr(h.mcode.tabs[0].text, "ALPHA_UNSAVED") != NULL);
                CHECK(h.mcode.tabs[1].kind == MCODE_TAB_DIFF);
                /* Clicking near the top of the restored editor must land well past line 10 (proving scroll survived >300 frames) */
                cui_push_id_int(h.ui, h.mcode.tabs[0].id);
                cui_push_id_int(h.ui, h.mcode.tabs[0].reload_gen);
                cui_rect ed_a2 = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-editor"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(ed_a2.w > 120.0f && ed_a2.h > 120.0f);
                click_rect_center(&h, (cui_rect){ ed_a2.x + 80.0f, ed_a2.y + 18.0f, 2.0f, 2.0f });
                step_frames(&h, 2);
                CHECK(h.mcode.tabs[0].editor_line > 15);
            }
            /* File tree expanded folder, file tree scroll, commit msg & search query all restored */
            sub_idx_a = mcode_file_tree_find_node(&h.mcode.file_tree, "sub");
            CHECK(sub_idx_a >= 0 && h.mcode.file_tree.nodes[sub_idx_a].expanded);
            mcode_ui_ws_scroll_id(&h.mcode, "exp-files-scroll", exp_sc_a, sizeof exp_sc_a);
            cui_rect fv_a_after = cui_get_rect(h.ui, cui_make_id(h.ui, exp_sc_a));
            cui_rect fl_a_after = cui_get_rect(h.ui, cui_make_id(h.ui, "exp-files-list"));
            CHECK(fabsf((fv_a_after.y - fl_a_after.y) - tree_scroll_a_before) < 2.0f);
            CHECK_STR(h.mcode.sidebar_commit_msg, "wip: alpha commit");
            CHECK_STR(h.mcode.project_search_query, "ALPHA_MARK");

            /* Render visual check screenshots of restored Project A state in Dark and Light themes */
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);
            save_screenshot(&h, "ws_state_restored_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "ws_state_restored_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* 5. Switching to another thread in the SAME project keeps tabs in the tab bar and shows Chat */
            mcode_ui_select_thread(&h.mcode, tid_a2);
            step_frames(&h, 3);
            CHECK(h.mcode.tab_count == 2 && h.mcode.active_tab == -1);
            CHECK(h.mcode.tabs[0].dirty);

            /* 6. Switch back to Project B (click header) -> Beta's file & scroll & commit msg preserved */
            cui_push_id(h.ui, pb_id);
            pb_hdr = cui_get_rect(h.ui, cui_make_id(h.ui, "phdr"));
            cui_pop_id(h.ui);
            click_rect_center(&h, pb_hdr);
            step_frames(&h, 4);
            CHECK(h.mcode.tab_count == 1 && h.mcode.active_tab == 0);
            if (h.mcode.tab_count == 1) {
                CHECK_STR(h.mcode.tabs[0].rel_path, "long_b.c");
                cui_push_id_int(h.ui, h.mcode.tabs[0].id);
                cui_push_id_int(h.ui, h.mcode.tabs[0].reload_gen);
                cui_rect ed_b2 = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-editor"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                click_rect_center(&h, (cui_rect){ ed_b2.x + 80.0f, ed_b2.y + 18.0f, 2.0f, 2.0f });
                step_frames(&h, 2);
                CHECK(h.mcode.tabs[0].editor_line > 5);
            }
            CHECK_STR(h.mcode.sidebar_commit_msg, "wip: beta commit");

            /* 7. Save & Quit while in clean Project B saves Alpha's background dirty file to disk */
            CHECK(!app_chrome_request_quit(&h.chrome));
            CHECK(h.mcode.unsaved_dialog_open && h.mcode.unsaved_action == MCODE_UNSAVED_QUIT);
            mcode_ui_finish_unsaved_action(&h.mcode, h.ui, true);
            step_frames(&h, 2);
            CHECK(!h.mcode.unsaved_dialog_open && h.chrome.quit_confirmed);
            check_file_contains(dir_a, "long_a.c", "ALPHA_UNSAVED");
            h.chrome.quit_confirmed = false;

            /* 8. Removing background Project A does NOT close active Project B's open file */
            mcode_ui_remove_project(&h.mcode, h.ui, pa_id);
            step_frames(&h, 3);
            CHECK(h.mcode.tab_count == 1 && h.mcode.active_tab == 0);
            CHECK_STR(h.mcode.tabs[0].rel_path, "long_b.c");

            /* Clean up Project B and restore prior UI state */
            mcode_ui_remove_project(&h.mcode, h.ui, pb_id);
            step_frames(&h, 3);
        }

        snprintf(h.mcode.store.selected_project_id, sizeof h.mcode.store.selected_project_id,
                 "%s", saved_sel_pid);
        if (saved_sel_tid[0] && mcode_store_find_thread(&h.mcode.store, saved_sel_tid)) {
            mcode_ui_select_thread(&h.mcode, saved_sel_tid);
        }
        h.mcode.store.show_sidebar = saved_sidebar;
        h.mcode.store.show_diff_panel = saved_diff;
        h.mcode.store.show_terminal_panel = saved_term;
        h.mcode.store.files_expanded = saved_files_exp;
        h.mcode.store.changes_expanded = saved_chg_exp;
        h.chrome.settings.appearance.theme_mode = saved_theme;
        cui_input_mouse_leave(h.ui);
        step_frames(&h, 4);
    }

    /* Changes diff view shows full unfolded file content (no_fold = true) in Split & Inline modes */
    {
        char saved_sel_pid[MCODE_ID_MAX], saved_sel_tid[MCODE_ID_MAX];
        snprintf(saved_sel_pid, sizeof saved_sel_pid, "%s", h.mcode.store.selected_project_id);
        snprintf(saved_sel_tid, sizeof saved_sel_tid, "%s", h.mcode.store.selected_thread_id);
        bool saved_sidebar = h.mcode.store.show_sidebar;
        bool saved_diff = h.mcode.store.show_diff_panel;
        bool saved_term = h.mcode.store.show_terminal_panel;
        bool saved_chg_exp = h.mcode.store.changes_expanded;
        bool saved_inline = h.mcode.store.diff_inline_mode;
        app_theme_mode saved_theme = h.chrome.settings.appearance.theme_mode;

        char dir_nf[MCODE_PATH_MAX], err[256] = "";
        make_temp_dir(dir_nf, sizeof dir_nf, "diff-nf");
        CHECK(mcode_git_init_repo(dir_nf, err, sizeof err));
        const char *gname[] = { "git", "config", "user.name", "Test", NULL };
        const char *gemail[] = { "git", "config", "user.email", "t@t", NULL };
        run_git(dir_nf, gname);
        run_git(dir_nf, gemail);

        mcode_str v1, v2;
        mcode_str_init(&v1);
        mcode_str_init(&v2);
        for (int li = 1; li <= 40; ++li) {
            char b1[96], b2[96];
            snprintf(b1, sizeof b1, "int item_%02d = %d;\n", li, li);
            if (li == 5 || li == 35) {
                snprintf(b2, sizeof b2, "int item_%02d = %d; /* updated */\n", li, li * 10);
            } else {
                snprintf(b2, sizeof b2, "int item_%02d = %d;\n", li, li);
            }
            mcode_str_append_cstr(&v1, b1);
            mcode_str_append_cstr(&v2, b2);
        }
        CHECK(mcode_file_write(dir_nf, "sample.c", v1.data, v1.len, err, sizeof err));
        const char *ga[] = { "git", "add", ".", NULL };
        const char *gc[] = { "git", "commit", "-m", "init", NULL };
        CHECK(run_git(dir_nf, ga) && run_git(dir_nf, gc));
        CHECK(mcode_file_write(dir_nf, "sample.c", v2.data, v2.len, err, sizeof err));
        mcode_str_free(&v1);
        mcode_str_free(&v2);

        mcode_project *p_nf = mcode_store_add_project(&h.mcode.store, dir_nf, "DiffNoFold");
        CHECK(p_nf != NULL);
        if (p_nf) {
            char p_nf_id[MCODE_ID_MAX];
            snprintf(p_nf_id, sizeof p_nf_id, "%s", p_nf->id);
            h.mcode.store.show_diff_panel = true;
            h.mcode.store.changes_expanded = true;
            h.mcode.store.diff_inline_mode = false;
            h.mcode.project_search_active = false;
            h.mcode.emulator_active = false;
            mcode_ui_select_project(&h.mcode, h.ui, p_nf);
            mcode_ui_refresh_workspace_git(&h.mcode);
            step_frames(&h, 4);

            int sample_idx = -1;
            for (int i = 0; i < h.mcode.git_file_count; ++i) {
                if (strcmp(h.mcode.git_files[i].path, "sample.c") == 0) {
                    sample_idx = i;
                    break;
                }
            }
            CHECK(sample_idx >= 0);
            if (sample_idx >= 0) {
                cui_push_id(h.ui, "chg");
                cui_push_id_int(h.ui, sample_idx);
                cui_rect row_r = cui_get_rect(h.ui, cui_make_id(h.ui, "row"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(row_r.w > 40.0f && row_r.h >= 18.0f);
                click_rect_center(&h, row_r);
                step_frames(&h, 5);

                CHECK(h.mcode.active_tab >= 0 &&
                      h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_DIFF);
                if (h.mcode.active_tab >= 0 &&
                    h.mcode.tabs[h.mcode.active_tab].kind == MCODE_TAB_DIFF) {
                    mcode_inspector_tab *dt = &h.mcode.tabs[h.mcode.active_tab];
                    int tab_id = dt->id ? dt->id : 1;
                    CHECK(dt->diff_change_count == 2);

                    /* Split mode: all 40 lines shown with zero folded rows */
                    cui_diff_row rows[64];
                    cui_push_id_int(h.ui, tab_id);
                    int nrows = cui_diff_view_rows(h.ui, "mcode-diff-view", rows, 0, 64);
                    cui_pop_id(h.ui);
                    CHECK(nrows == 40);
                    int fold_rows = 0;
                    for (int r = 0; r < nrows && r < 64; ++r) {
                        if (rows[r].kind == CUI_DIFF_ROW_FOLD) fold_rows++;
                    }
                    CHECK(fold_rows == 0);
                    if (nrows == 40) {
                        CHECK(rows[0].kind == CUI_DIFF_ROW_SAME && rows[0].old_line == 0 && rows[0].new_line == 0);
                        CHECK(rows[4].kind == CUI_DIFF_ROW_CHANGED && rows[4].change == 0);
                        CHECK(rows[19].kind == CUI_DIFF_ROW_SAME && rows[19].old_line == 19 && rows[19].new_line == 19);
                        CHECK(rows[34].kind == CUI_DIFF_ROW_CHANGED && rows[34].change == 1);
                        CHECK(rows[39].kind == CUI_DIFF_ROW_SAME && rows[39].old_line == 39 && rows[39].new_line == 39);
                    }

                    /* Visual screenshots across both Dark and Light themes */
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 3);
                    save_screenshot(&h, "diff_nofold_dark.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                    step_frames(&h, 3);
                    save_screenshot(&h, "diff_nofold_light.png");
                    h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                    step_frames(&h, 2);

                    /* Inline mode: all 42 rows (38 unchanged + 2 removed + 2 added), zero folds */
                    h.mcode.store.diff_inline_mode = true;
                    step_frames(&h, 4);
                    cui_push_id_int(h.ui, tab_id);
                    int in_rows = cui_diff_view_rows(h.ui, "mcode-diff-view", rows, 0, 64);
                    cui_pop_id(h.ui);
                    CHECK(in_rows == 42);
                    int in_folds = 0;
                    for (int r = 0; r < in_rows && r < 64; ++r) {
                        if (rows[r].kind == CUI_DIFF_ROW_FOLD) in_folds++;
                    }
                    CHECK(in_folds == 0);

                    /* Navigating to next change still steps from hunk 0 to hunk 1 */
                    cui_push_id_int(h.ui, tab_id);
                    cui_rect dvr = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-diff-view"));
                    cui_pop_id(h.ui);
                    if (dvr.w > 100.0f && dvr.h > 80.0f) {
                        click_rect_center(&h, dvr);
                        step_frames(&h, 2);
                        press_key(&h, CUI_KEY_DOWN, CUI_MOD_ALT);
                        step_frames(&h, 3);
                        CHECK(h.mcode.tabs[h.mcode.active_tab].diff_change_idx == 1);
                    }
                }
            }

            mcode_ui_remove_project(&h.mcode, h.ui, p_nf_id);
            step_frames(&h, 3);
        }

        snprintf(h.mcode.store.selected_project_id, sizeof h.mcode.store.selected_project_id,
                 "%s", saved_sel_pid);
        if (saved_sel_tid[0] && mcode_store_find_thread(&h.mcode.store, saved_sel_tid)) {
            mcode_ui_select_thread(&h.mcode, saved_sel_tid);
        }
        h.mcode.store.show_sidebar = saved_sidebar;
        h.mcode.store.show_diff_panel = saved_diff;
        h.mcode.store.show_terminal_panel = saved_term;
        h.mcode.store.changes_expanded = saved_chg_exp;
        h.mcode.store.diff_inline_mode = saved_inline;
        h.chrome.settings.appearance.theme_mode = saved_theme;
        cui_input_mouse_leave(h.ui);
        step_frames(&h, 4);
    }

    /* ====================================================================== */
    /* PR AI Generate, Android Logcat->Chat, Prompt Snippets & iOS Simulator  */
    /* ====================================================================== */
    {
        bool saved_sidebar = h.mcode.store.show_sidebar;
        bool saved_diff = h.mcode.store.show_diff_panel;
        bool saved_term = h.mcode.store.show_terminal_panel;
        app_theme_mode saved_theme = h.chrome.settings.appearance.theme_mode;
        char saved_sel_pid[MCODE_ID_MAX], saved_sel_tid[MCODE_ID_MAX];
        snprintf(saved_sel_pid, sizeof saved_sel_pid, "%s", h.mcode.store.selected_project_id);
        snprintf(saved_sel_tid, sizeof saved_sel_tid, "%s", h.mcode.store.selected_thread_id);

        char feat_dir[MCODE_PATH_MAX];
        make_temp_dir(feat_dir, sizeof feat_dir, "feat-demo");
        char ferr[256] = "";
        CHECK(mcode_git_init_repo(feat_dir, ferr, sizeof ferr));
        CHECK(mcode_file_write(feat_dir, "hello.c", "int hello(void) { return 1; }\n",
                               30, ferr, sizeof ferr));

        mcode_project *fp = mcode_ui_add_project_and_open(&h.mcode, h.ui, feat_dir, "FeatDemo");
        CHECK(fp != NULL);
        char fp_id[MCODE_ID_MAX] = "";
        char ft_id[MCODE_ID_MAX] = "";
        if (fp) {
            snprintf(fp_id, sizeof fp_id, "%s", fp->id);
            mcode_thread *ft = mcode_store_add_thread(&h.mcode.store, fp, "Feature Verification",
                                                      APP_AGENT_CLAUDE, "", false, feat_dir, "main");
            CHECK(ft != NULL);
            if (ft) {
                snprintf(ft_id, sizeof ft_id, "%s", ft->id);
                mcode_ui_select_thread(&h.mcode, ft_id);
            }
        }
        h.mcode.store.show_sidebar = true;
        h.mcode.store.show_diff_panel = true;
        h.mcode.store.show_terminal_panel = false;
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 4);

        /* 1. PR Dialog AI Generate button rendering (Dark & Light) */
        mcode_app_action_create_pr(h.ui, &h.mcode);
        step_frames(&h, 3);
        CHECK(h.mcode.git_dialog_open && h.mcode.git_dialog_is_pr);
        cui_rect pr_gen_r = get_dialog_rect(h.ui, "Push & Create Pull Request", "###git-pr-autogen");
        CHECK(pr_gen_r.w > 40.0f && pr_gen_r.h > 16.0f);
        save_screenshot(&h, "190_pr_autogen_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 3);
        save_screenshot(&h, "191_pr_autogen_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        h.mcode.git_dialog_open = false;
        step_frames(&h, 3);

        /* 2. Android Logcat Send Crash & Send Selection to Chat */
        {
            static const char *const k_lc[] = {
                "12-25 11:00:01.000 I/ActivityTaskManager( 100): Displayed com.demo/.MainActivity",
                "12-25 11:00:02.100 W/ComposeUI( 200): Slow recomposition on FeedList",
                "12-25 11:00:03.200 E/AndroidRuntime( 200): FATAL EXCEPTION: main",
                "12-25 11:00:03.201 E/AndroidRuntime( 200): java.lang.NullPointerException: token null",
                "12-25 11:00:03.202 E/AndroidRuntime( 200): \tat com.demo.Session.load(Session.kt:88)",
            };
            mcode_android_log_entry ents[5];
            for (int i = 0; i < 5; ++i) {
                CHECK(mcode_android_parse_logcat_line(k_lc[i], &ents[i]));
                ents[i].seq = (uint64_t)(i + 1);
            }
            mcode_ui_open_android_emulator(&h.mcode, h.ui);
            mcode_ui_android_set_test_logcat(&h.mcode, ents, 5);
            step_frames(&h, 4);

            cui_rect send_chat_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-send-chat"));
            cui_rect send_crash_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-send-crash"));
            CHECK(send_chat_r.w >= 16.0f && send_crash_r.w >= 16.0f);
            save_screenshot(&h, "192_android_logcat_chat_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "193_android_logcat_chat_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            mcode_thread *ft = mcode_store_find_thread(&h.mcode.store, ft_id);
            CHECK(ft != NULL);
            if (ft) {
                mcode_str_clear(&ft->composer_draft);
                click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-send-crash")));
                step_frames(&h, 3);
                const char *d = mcode_str_cstr(&ft->composer_draft);
                CHECK(strstr(d, "Android crash / error logcat:") != NULL);
                CHECK(strstr(d, "FATAL EXCEPTION: main") != NULL);
                CHECK(strstr(d, "Session.kt:88") != NULL);

                /* Drag-select row 0..1 and click Send to Chat */
                mcode_str_clear(&ft->composer_draft);
                cui_rect cv_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                CHECK(cv_r.w > 80.0f && cv_r.h > 40.0f);
                cui_input_mouse_move(h.ui, cv_r.x + 12.0f, cv_r.y + 10.0f);
                step_frame(&h);
                cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
                step_frame(&h);
                cui_input_mouse_move(h.ui, cv_r.x + 160.0f, cv_r.y + 28.0f);
                step_frames(&h, 2);
                cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
                step_frames(&h, 2);

                click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-send-chat")));
                step_frames(&h, 3);
                d = mcode_str_cstr(&ft->composer_draft);
                CHECK(strstr(d, "Android logcat:") != NULL);
                CHECK(strstr(d, "ActivityTaskManager") != NULL);
                CHECK(strstr(d, "Session.kt:88") == NULL);
                mcode_str_clear(&ft->composer_draft);

                /* Right-click selected logcat text -> context menu opens without jump,
                 * preserves selection, and supports Copy / Send to Chat / Send Last Crash /
                 * Select All / Clear Selection / Clear Logcat */
                cui_input_mouse_move(h.ui, cv_r.x + 80.0f, cv_r.y + 18.0f);
                step_frame(&h);
                cui_input_mouse_button(h.ui, CUI_MOUSE_RIGHT, true);
                step_frame(&h);
                cui_rect lmenu_f1 = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
                cui_input_mouse_button(h.ui, CUI_MOUSE_RIGHT, false);
                step_frames(&h, 2);
                CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_LOGCAT);
                cui_rect lmenu_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
                CHECK(lmenu_f1.w > 0.0f && fabsf(lmenu_f1.y - lmenu_r.y) < 0.5f);
                CHECK(fabsf(lmenu_f1.h - lmenu_r.h) < 0.5f);

                save_screenshot(&h, "203_logcat_ctx_menu_dark.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
                step_frames(&h, 2);
                save_screenshot(&h, "204_logcat_ctx_menu_light.png");
                h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
                step_frames(&h, 2);

                /* Escape closes only the menu while preserving the selection */
                press_key(&h, CUI_KEY_ESCAPE, 0);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                bool has_sel_after_esc = false;
                CHECK(mcode_ui_android_logcat_ctx_info(&h.mcode, &has_sel_after_esc, NULL, NULL, NULL));
                CHECK(has_sel_after_esc);

                /* Left-clicking outside menu dismisses menu without clearing selection */
                cv_r = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                right_click_point(&h, cv_r.x + 80.0f, cv_r.y + 18.0f);
                step_frames(&h, 2);
                CHECK(h.mcode.file_ctx_open && h.mcode.file_ctx_kind == MCODE_FILE_CTX_LOGCAT);
                lmenu_r = cui_get_rect(h.ui, cui_make_id(h.ui, "mcode-file-ctx-menu"));
                float out_x = (lmenu_r.x > 40.0f) ? (lmenu_r.x - 20.0f) : (lmenu_r.x + lmenu_r.w + 20.0f);
                cui_input_mouse_move(h.ui, out_x, lmenu_r.y + 10.0f);
                step_frame(&h);
                cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
                step_frame(&h);
                cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                has_sel_after_esc = false;
                CHECK(mcode_ui_android_logcat_ctx_info(&h.mcode, &has_sel_after_esc, NULL, NULL, NULL));
                CHECK(has_sel_after_esc);

                /* Copy selected logcat text via context menu */
                right_click_point(&h, cv_r.x + 80.0f, cv_r.y + 18.0f);
                step_frames(&h, 2);
                s_fake_clip_set_buf[0] = '\0';
                click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "lc-copy")));
                step_frames(&h, 2);
                CHECK(!h.mcode.file_ctx_open);
                CHECK(strstr(s_fake_clip_set_buf, "ActivityTaskManager") != NULL);
                CHECK(strstr(s_fake_clip_set_buf, "Session.kt:88") == NULL);

                /* Send selected logcat text to chat via context menu */
                mcode_str_clear(&ft->composer_draft);
                right_click_point(&h, cv_r.x + 80.0f, cv_r.y + 18.0f);
                step_frames(&h, 2);
                click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "lc-send-chat")));
                step_frames(&h, 3);
                CHECK(!h.mcode.file_ctx_open);
                d = mcode_str_cstr(&ft->composer_draft);
                CHECK(strstr(d, "Android logcat:") != NULL);
                CHECK(strstr(d, "ActivityTaskManager") != NULL);
                CHECK(strstr(d, "Session.kt:88") == NULL);

                /* Send Last Crash via context menu */
                mcode_str_clear(&ft->composer_draft);
                right_click_point(&h, cv_r.x + 80.0f, cv_r.y + 18.0f);
                step_frames(&h, 2);
                click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "lc-send-crash")));
                step_frames(&h, 3);
                CHECK(!h.mcode.file_ctx_open);
                d = mcode_str_cstr(&ft->composer_draft);
                CHECK(strstr(d, "FATAL EXCEPTION: main") != NULL);
                CHECK(strstr(d, "Session.kt:88") != NULL);
                mcode_str_clear(&ft->composer_draft);

                /* Select All then Copy copies first and last lines */
                right_click_point(&h, cv_r.x + 80.0f, cv_r.y + 18.0f);
                step_frames(&h, 2);
                click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "lc-selall")));
                step_frames(&h, 2);
                right_click_point(&h, cv_r.x + 80.0f, cv_r.y + 18.0f);
                step_frames(&h, 2);
                s_fake_clip_set_buf[0] = '\0';
                click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "lc-copy")));
                step_frames(&h, 2);
                CHECK(strstr(s_fake_clip_set_buf, "ActivityTaskManager") != NULL);
                CHECK(strstr(s_fake_clip_set_buf, "Session.kt:88") != NULL);

                /* Clear Selection via context menu */
                right_click_point(&h, cv_r.x + 80.0f, cv_r.y + 18.0f);
                step_frames(&h, 2);
                click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "lc-clear-sel")));
                step_frames(&h, 2);
                bool has_sel_cleared = true;
                CHECK(mcode_ui_android_logcat_ctx_info(&h.mcode, &has_sel_cleared, NULL, NULL, NULL));
                CHECK(!has_sel_cleared);

                /* Clear Logcat via context menu */
                right_click_point(&h, cv_r.x + 80.0f, cv_r.y + 18.0f);
                step_frames(&h, 2);
                click_rect_center(&h, cui_get_rect(h.ui, cui_make_id(h.ui, "lc-clear")));
                step_frames(&h, 2);
                int lc_vis_after = -1, lc_tot_after = -1;
                CHECK(mcode_ui_android_logcat_ctx_info(&h.mcode, NULL, NULL, &lc_vis_after, &lc_tot_after));
                CHECK(lc_vis_after == 0 && lc_tot_after == 0);
                s_fake_clip_set_buf[0] = '\0';
                h.mcode.file_ctx_open = false;
            }

            /* Manual scroll pauses logcat auto-scroll; returning to bottom resumes it */
            {
                mcode_android_log_entry *stream = (mcode_android_log_entry *)calloc(
                    90, sizeof *stream);
                CHECK(stream != NULL);
                if (stream) {
                    for (int i = 0; i < 60; ++i) {
                        char raw[128];
                        snprintf(raw, sizeof raw,
                                 "12-25 11:01:%02d.000 I/StreamTag( 100): Log line %d",
                                 i % 60, i);
                        CHECK(mcode_android_parse_logcat_line(raw, &stream[i]));
                        stream[i].seq = (uint64_t)(i + 1);
                    }
                    mcode_ui_android_set_test_logcat(&h.mcode, NULL, 0);
                    mcode_ui_android_set_test_logcat(&h.mcode, stream, 60);
                    step_frames(&h, 5);

                    cui_rect sr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-scroll"));
                    cui_rect cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                    CHECK(sr.h > 80.0f && cr.h > sr.h + 100.0f);
                    float dist_init = (cr.y + cr.h) - (sr.y + sr.h);
                    CHECK(dist_init <= 4.0f);

                    /* Scroll up manually: auto-scroll must stop */
                    cui_input_mouse_move(h.ui, sr.x + sr.w * 0.5f, sr.y + sr.h * 0.5f);
                    step_frame(&h);
                    cui_input_scroll(h.ui, 0.0f, 6.0f);
                    step_frames(&h, 14);
                    cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                    float scrolled_y = sr.y - cr.y;
                    float dist_after_up = (cr.y + cr.h) - (sr.y + sr.h);
                    CHECK(dist_after_up > 80.0f);

                    /* Append 15 new lines while scrolled up: scroll position and rows stay frozen */
                    for (int i = 60; i < 75; ++i) {
                        char raw[128];
                        snprintf(raw, sizeof raw,
                                 "12-25 11:02:%02d.000 I/StreamTag( 100): New line %d",
                                 i % 60, i);
                        CHECK(mcode_android_parse_logcat_line(raw, &stream[i]));
                        stream[i].seq = (uint64_t)(i + 1);
                    }
                    mcode_ui_android_set_test_logcat(&h.mcode, stream, 75);
                    step_frames(&h, 5);
                    cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                    float stayed_y = sr.y - cr.y;
                    int vis_while_paused = 0;
                    CHECK(mcode_ui_android_logcat_ctx_info(&h.mcode, NULL, NULL, &vis_while_paused, NULL));
                    CHECK(fabsf(stayed_y - scrolled_y) <= 2.0f);
                    CHECK(vis_while_paused == 60);

                    /* Scroll manually back to the bottom: syncs buffered lines and resumes live tail */
                    cui_input_mouse_move(h.ui, sr.x + sr.w * 0.5f, sr.y + sr.h * 0.5f);
                    step_frame(&h);
                    cui_input_scroll(h.ui, 0.0f, -40.0f);
                    step_frames(&h, 16);
                    cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                    int vis_after_return = 0;
                    CHECK(mcode_ui_android_logcat_ctx_info(&h.mcode, NULL, NULL, &vis_after_return, NULL));
                    float dist_at_bottom = (cr.y + cr.h) - (sr.y + sr.h);
                    CHECK(vis_after_return == 75);
                    CHECK(dist_at_bottom <= 4.0f);

                    /* Append 15 more lines: automatically scrolls to the new bottom */
                    for (int i = 75; i < 90; ++i) {
                        char raw[128];
                        snprintf(raw, sizeof raw,
                                 "12-25 11:03:%02d.000 I/StreamTag( 100): Resumed line %d",
                                 i % 60, i);
                        CHECK(mcode_android_parse_logcat_line(raw, &stream[i]));
                        stream[i].seq = (uint64_t)(i + 1);
                    }
                    mcode_ui_android_set_test_logcat(&h.mcode, stream, 90);
                    step_frames(&h, 5);
                    cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                    float dist_resumed = (cr.y + cr.h) - (sr.y + sr.h);
                    CHECK(dist_resumed <= 4.0f);

                    /* Single-click scrollbar track in the middle right after a live update:
                     * stops follow immediately and stays put even when more lines stream in */
                    float bar_x = sr.x + sr.w - 6.0f;
                    mcode_android_log_entry *stream2 = (mcode_android_log_entry *)calloc(
                        450, sizeof *stream2);
                    CHECK(stream2 != NULL);
                    if (stream2) {
                        memcpy(stream2, stream, 90 * sizeof *stream2);
                        for (int i = 90; i < 95; ++i) {
                            char raw[128];
                            snprintf(raw, sizeof raw,
                                     "12-25 11:04:%02d.000 I/StreamTag( 100): Pre-click %d",
                                     i % 60, i);
                            CHECK(mcode_android_parse_logcat_line(raw, &stream2[i]));
                            stream2[i].seq = (uint64_t)(i + 1);
                        }
                        mcode_ui_android_set_test_logcat(&h.mcode, stream2, 95);
                        step_frame(&h); /* logcat_scroll_frames is active here */
                        cui_input_mouse_move(h.ui, bar_x, sr.y + sr.h * 0.45f);
                        step_frame(&h);
                        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
                        step_frame(&h);
                        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
                        step_frames(&h, 4);
                        cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                        float dist_bar_mid = (cr.y + cr.h) - (sr.y + sr.h);
                        CHECK(dist_bar_mid > 150.0f);

                        /* Drag scrollbar back down to bottom while new lines arrive */
                        cui_input_mouse_move(h.ui, bar_x, sr.y + sr.h * 0.45f);
                        step_frame(&h);
                        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
                        step_frame(&h);
                        cui_input_mouse_move(h.ui, bar_x, sr.y + sr.h - 6.0f);
                        step_frames(&h, 2);
                        for (int i = 95; i < 105; ++i) {
                            char raw[128];
                            snprintf(raw, sizeof raw,
                                     "12-25 11:04:%02d.000 I/StreamTag( 100): Mid-drag line %d",
                                     i % 60, i);
                            CHECK(mcode_android_parse_logcat_line(raw, &stream2[i]));
                            stream2[i].seq = (uint64_t)(i + 1);
                        }
                        mcode_ui_android_set_test_logcat(&h.mcode, stream2, 105);
                        step_frames(&h, 2);
                        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
                        step_frames(&h, 5);
                        cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                        float dist_bar_bottom = (cr.y + cr.h) - (sr.y + sr.h);
                        CHECK(dist_bar_bottom <= 4.0f);

                        /* Stream more lines after release: stays glued to bottom live */
                        for (int i = 105; i < 120; ++i) {
                            char raw[128];
                            snprintf(raw, sizeof raw,
                                     "12-25 11:05:%02d.000 I/StreamTag( 100): Live tail %d",
                                     i % 60, i);
                            CHECK(mcode_android_parse_logcat_line(raw, &stream2[i]));
                            stream2[i].seq = (uint64_t)(i + 1);
                        }
                        mcode_ui_android_set_test_logcat(&h.mcode, stream2, 120);
                        step_frames(&h, 4);
                        cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                        float dist_live = (cr.y + cr.h) - (sr.y + sr.h);
                        CHECK(dist_live <= 4.0f);

                        /* Select text in the visible viewport -> ring stays frozen ->
                         * Escape clears selection and catches up to live bottom */
                        cui_input_mouse_move(h.ui, sr.x + 24.0f, sr.y + 24.0f);
                        step_frame(&h);
                        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, true);
                        step_frame(&h);
                        cui_input_mouse_move(h.ui, sr.x + 140.0f, sr.y + 24.0f);
                        step_frames(&h, 2);
                        cui_input_mouse_button(h.ui, CUI_MOUSE_LEFT, false);
                        step_frames(&h, 2);
                        for (int i = 120; i < 135; ++i) {
                            char raw[128];
                            snprintf(raw, sizeof raw,
                                     "12-25 11:06:%02d.000 I/StreamTag( 100): Sel hold %d",
                                     i % 60, i);
                            CHECK(mcode_android_parse_logcat_line(raw, &stream2[i]));
                            stream2[i].seq = (uint64_t)(i + 1);
                        }
                        mcode_ui_android_set_test_logcat(&h.mcode, stream2, 135);
                        step_frames(&h, 4);
                        int vis_sel_hold = 0;
                        CHECK(mcode_ui_android_logcat_ctx_info(&h.mcode, NULL, NULL, &vis_sel_hold, NULL));
                        CHECK(vis_sel_hold == 120);

                        /* Wheel down at bottom clears selection, catches up, and resumes live */
                        cui_input_mouse_move(h.ui, sr.x + sr.w * 0.5f, sr.y + sr.h * 0.5f);
                        step_frame(&h);
                        cui_input_scroll(h.ui, 0.0f, -4.0f);
                        step_frames(&h, 5);
                        int vis_post_sel = 0;
                        CHECK(mcode_ui_android_logcat_ctx_info(&h.mcode, NULL, NULL, &vis_post_sel, NULL));
                        CHECK(vis_post_sel == 135);
                        cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                        CHECK((cr.y + cr.h) - (sr.y + sr.h) <= 4.0f);

                        /* Full 400-line ring eviction test: fill 400 lines, scroll up on the
                         * very next frame after live jump (no 1e9f eaten scroll), then evict
                         * 50 oldest lines from the ring -> rows in middle stay completely frozen
                         * until scrolling back to bottom */
                        for (int i = 0; i < 450; ++i) {
                            char raw[128];
                            snprintf(raw, sizeof raw,
                                     "12-25 11:09:%02d.000 I/RingTag( 100): RingLine_%04d",
                                     i % 60, i + 1);
                            CHECK(mcode_android_parse_logcat_line(raw, &stream2[i]));
                            stream2[i].seq = (uint64_t)(i + 1);
                        }
                        mcode_ui_android_set_test_logcat(&h.mcode, stream2, 400);
                        step_frames(&h, 2); /* live jump just ran */
                        cui_input_mouse_move(h.ui, sr.x + sr.w * 0.5f, sr.y + sr.h * 0.5f);
                        step_frame(&h);
                        cui_input_scroll(h.ui, 0.0f, 30.0f);
                        step_frames(&h, 14);
                        cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                        float mid_y = sr.y - cr.y;
                        CHECK((cr.y + cr.h) - (sr.y + sr.h) > 500.0f);

                        /* Evict 50 oldest lines in ring (entries 51..450) while user is in middle */
                        mcode_ui_android_set_test_logcat(&h.mcode, stream2 + 50, 400);
                        step_frames(&h, 6);
                        cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                        CHECK(fabsf((sr.y - cr.y) - mid_y) <= 2.0f);
                        /* Verify frozen snapshot still contains RingLine_0001..0400 (NOT shifted!) */
                        s_fake_clip_set_buf[0] = '\0';
                        mcode_ui_android_logcat_ctx_action(&h.mcode, h.ui, MCODE_LOGCAT_CTX_SELECT_ALL);
                        mcode_ui_android_logcat_ctx_action(&h.mcode, h.ui, MCODE_LOGCAT_CTX_COPY);
                        CHECK(strstr(s_fake_clip_set_buf, "RingLine_0001") != NULL);
                        CHECK(strstr(s_fake_clip_set_buf, "RingLine_0450") == NULL);
                        mcode_ui_android_logcat_ctx_action(&h.mcode, h.ui, MCODE_LOGCAT_CTX_CLEAR_SEL);
                        step_frames(&h, 2);

                        /* Scroll back to bottom: immediately syncs RingLine_0051..0450 and tails live */
                        cui_input_mouse_move(h.ui, sr.x + sr.w * 0.5f, sr.y + sr.h * 0.5f);
                        step_frame(&h);
                        cui_input_scroll(h.ui, 0.0f, -60.0f);
                        step_frames(&h, 16);
                        cr = cui_get_rect(h.ui, cui_make_id(h.ui, "an-lc-canvas"));
                        CHECK((cr.y + cr.h) - (sr.y + sr.h) <= 4.0f);
                        s_fake_clip_set_buf[0] = '\0';
                        mcode_ui_android_logcat_ctx_action(&h.mcode, h.ui, MCODE_LOGCAT_CTX_SELECT_ALL);
                        mcode_ui_android_logcat_ctx_action(&h.mcode, h.ui, MCODE_LOGCAT_CTX_COPY);
                        CHECK(strstr(s_fake_clip_set_buf, "RingLine_0051") != NULL);
                        CHECK(strstr(s_fake_clip_set_buf, "RingLine_0001") == NULL);
                        mcode_ui_android_logcat_ctx_action(&h.mcode, h.ui, MCODE_LOGCAT_CTX_CLEAR_SEL);
                        if (ft) {
                            mcode_str_clear(&ft->composer_draft);
                            mcode_ui_android_logcat_ctx_action(&h.mcode, h.ui, MCODE_LOGCAT_CTX_SEND_CHAT);
                            CHECK(strstr(mcode_str_cstr(&ft->composer_draft), "RingLine_0450") != NULL);
                            mcode_str_clear(&ft->composer_draft);
                        }
                        s_fake_clip_set_buf[0] = '\0';
                        free(stream2);
                    }

                    free(stream);
                }
            }

            mcode_ui_android_set_test_logcat(&h.mcode, NULL, 0);
            h.mcode.emulator_open = false;
            h.mcode.emulator_active = false;
            step_frames(&h, 3);
        }

        /* 3. Prompt Snippets Dialog, Composer Popover, and '/' Slash Autocomplete */
        {
            int before_snips = h.mcode.store.snippet_count;
            mcode_app_action_prompt_snippets(h.ui, &h.mcode);
            step_frames(&h, 3);
            CHECK(h.mcode.snippets_dialog_open);

            snprintf(h.mcode.snippets_name, sizeof h.mcode.snippets_name, "Review Staged Diff");
            snprintf(h.mcode.snippets_body, sizeof h.mcode.snippets_body,
                     "Review my staged changes for bugs, edge cases, and missing tests.");
            step_frames(&h, 2);
            cui_rect save_btn_r = get_dialog_rect(h.ui, "Prompt Snippets", "###snip-save-btn");
            CHECK(save_btn_r.w > 40.0f && save_btn_r.h > 18.0f);
            click_rect_center(&h, save_btn_r);
            step_frames(&h, 3);
            CHECK(h.mcode.store.snippet_count == before_snips + 1);
            char added_snip_id[MCODE_ID_MAX] = "";
            if (h.mcode.store.snippet_count > 0) {
                snprintf(added_snip_id, sizeof added_snip_id, "%s",
                         h.mcode.store.snippets[h.mcode.store.snippet_count - 1].id);
            }

            save_screenshot(&h, "194_snippets_dialog_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "195_snippets_dialog_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            h.mcode.snippets_dialog_open = false;
            step_frames(&h, 3);

            /* Open composer toolbar Snippets popover and click to insert */
            cui_rect snip_btn_r = cui_get_rect(h.ui, cui_make_id(h.ui, "cmp-snippets-btn"));
            CHECK(snip_btn_r.w >= 24.0f && snip_btn_r.h >= 24.0f);
            click_rect_center(&h, snip_btn_r);
            step_frames(&h, 3);
            CHECK(cui_popover_is_open(h.ui, "prompt-snippets-pop"));
            save_screenshot(&h, "196_snippets_popover_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "197_snippets_popover_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            cui_push_id_int(h.ui, (int)cui_make_id(h.ui, "prompt-snippets-pop"));
            cui_push_id(h.ui, added_snip_id);
            cui_rect row_r = cui_get_rect(h.ui, cui_make_id(h.ui, "snip-pop-row"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(row_r.w > 80.0f && row_r.h > 20.0f);
            click_rect_center(&h, row_r);
            step_frames(&h, 3);

            mcode_thread *ft = mcode_store_find_thread(&h.mcode.store, ft_id);
            CHECK(ft != NULL);
            if (ft) {
                CHECK(strstr(mcode_str_cstr(&ft->composer_draft), "staged changes for bugs") != NULL);
                /* Now test '/' slash autocomplete expansion for the snippet */
                mcode_thread_set_composer_draft(ft, "/rev");
                mcode_ui_focus_composer(&h.mcode, h.ui);
                step_frames(&h, 3);
                CHECK(h.mcode.chat_autocomplete_open);
                save_screenshot(&h, "198_snippets_slash_ac_dark.png");
                press_key(&h, CUI_KEY_ENTER, 0);
                step_frames(&h, 3);
                CHECK_STR(mcode_str_cstr(&ft->composer_draft),
                          "Review my staged changes for bugs, edge cases, and missing tests.");
                CHECK(!mcode_thread_is_running(ft));
                mcode_str_clear(&ft->composer_draft);
            }
            cui_popover_close(h.ui, "prompt-snippets-pop");
            if (added_snip_id[0]) mcode_store_remove_snippet(&h.mcode.store, added_snip_id);
            step_frames(&h, 2);
        }

        /* 4. iOS Simulator Panel (Booted + Logs + Crash->Chat & Device List views) */
        {
            mcode_ios_snapshot isnap;
            memset(&isnap, 0, sizeof isnap);
            isnap.has_simctl = true;
            isnap.device_count = 2;
            snprintf(isnap.devices[0].udid, sizeof isnap.devices[0].udid, "IOS-SIM-16PRO");
            snprintf(isnap.devices[0].name, sizeof isnap.devices[0].name, "iPhone 16 Pro");
            snprintf(isnap.devices[0].runtime, sizeof isnap.devices[0].runtime, "iOS 18.2");
            isnap.devices[0].state = MCODE_IOS_DEV_SHUTDOWN;
            isnap.devices[0].is_available = true;
            snprintf(isnap.devices[1].udid, sizeof isnap.devices[1].udid, "IOS-SIM-16");
            snprintf(isnap.devices[1].name, sizeof isnap.devices[1].name, "iPhone 16");
            snprintf(isnap.devices[1].runtime, sizeof isnap.devices[1].runtime, "iOS 18.2");
            isnap.devices[1].state = MCODE_IOS_DEV_SHUTDOWN;
            isnap.devices[1].is_available = true;
            snprintf(isnap.selected_udid, sizeof isnap.selected_udid, "IOS-SIM-16PRO");

            mcode_ui_open_ios_simulator(&h.mcode, h.ui);
            mcode_ui_ios_set_test_state(&h.mcode, &isnap, NULL, 0);
            step_frames(&h, 4);
            CHECK(h.mcode.ios_open && h.mcode.ios_active);
            /* Shutdown simulator toolbar shows Play (Boot) button instead of Refresh */
            cui_rect ios_start_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ios-btn-start"));
            CHECK(ios_start_r.w >= 24.0f && ios_start_r.h >= 24.0f);
            save_screenshot(&h, "199_ios_sim_list_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "200_ios_sim_list_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;

            /* Connected + live simulator log stream with crash + native HID controls */
            isnap.devices[0].state = MCODE_IOS_DEV_BOOTED;
            isnap.connected = true;
            isnap.using_native = true;
            isnap.has_hid = true;
            isnap.appearance = MCODE_IOS_APPEARANCE_DARK;
            mcode_ios_log_entry ilogs[3];
            CHECK(mcode_ios_parse_log_line("2026-12-25 14:30:00.100 Df DemoApp[401:900] Scene active", &ilogs[0]));
            CHECK(mcode_ios_parse_log_line("2026-12-25 14:30:01.200 E  DemoApp[401:900] Fatal error: Index out of range", &ilogs[1]));
            CHECK(mcode_ios_parse_log_line("2026-12-25 14:30:01.201 F  DemoApp[401:900] *** Terminating app due to Swift trap", &ilogs[2]));
            for (int i = 0; i < 3; ++i) ilogs[i].seq = (uint64_t)(i + 1);

            mcode_ui_ios_set_test_state(&h.mcode, &isnap, ilogs, 3);
            step_frames(&h, 4);
            cui_rect ios_crash_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ios-log-send-crash"));
            cui_rect ios_ctrl_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ios-controls"));
            cui_rect ios_home_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ios-btn-home"));
            cui_rect ios_lock_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ios-btn-lock"));
            cui_rect ios_stop_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ios-btn-stop"));
            cui_rect ios_more_r = cui_get_rect(h.ui, cui_make_id(h.ui, "ios-more"));
            CHECK(ios_crash_r.w >= 16.0f && ios_crash_r.h >= 16.0f);
            CHECK(ios_ctrl_r.w > 180.0f && ios_ctrl_r.h >= 34.0f);
            CHECK(ios_home_r.w >= 24.0f && ios_home_r.h >= 24.0f);
            CHECK(ios_lock_r.w >= 24.0f && ios_lock_r.h >= 24.0f);
            CHECK(ios_stop_r.w >= 24.0f && ios_stop_r.h >= 24.0f);
            CHECK(ios_more_r.w >= 24.0f && ios_more_r.h >= 24.0f);
            if (h.chrome.last_notify_handle > 0) cui_toast_dismiss(h.ui, h.chrome.last_notify_handle);
            step_frames(&h, 3);
            save_screenshot(&h, "201_ios_sim_logs_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "202_ios_sim_logs_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Open 3-dot Simulator Tools menu and verify Refresh Simulators moved inside */
            click_rect_center(&h, ios_more_r);
            step_frames(&h, 3);
            CHECK(cui_popover_is_open(h.ui, "ios-more-pop"));
            cui_rect ios_ref_item = get_popover_rect(h.ui, "ios-more-pop", "###ios-m-refresh");
            CHECK(ios_ref_item.w > 120.0f && ios_ref_item.h >= 22.0f);
            save_screenshot(&h, "202b_ios_more_menu_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 2);
            save_screenshot(&h, "202c_ios_more_menu_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            cui_popover_close(h.ui, "ios-more-pop");
            step_frames(&h, 2);

            mcode_thread *ft = mcode_store_find_thread(&h.mcode.store, ft_id);
            if (ft) {
                mcode_str_clear(&ft->composer_draft);
                click_rect_center(&h, ios_crash_r);
                step_frames(&h, 3);
                const char *d = mcode_str_cstr(&ft->composer_draft);
                CHECK(strstr(d, "iOS Simulator crash / error:") != NULL);
                CHECK(strstr(d, "Index out of range") != NULL);
                mcode_str_clear(&ft->composer_draft);
            }

            mcode_ui_ios_set_test_state(&h.mcode, NULL, NULL, 0);
            h.mcode.ios_open = false;
            h.mcode.ios_active = false;
            h.mcode.ios_auto_opened = false;
            step_frames(&h, 3);
        }

        /* Clean up temporary thread & project cleanly so session state is untouched */
        if (ft_id[0]) mcode_ui_delete_thread(&h.mcode, h.ui, ft_id);
        if (fp_id[0]) mcode_ui_remove_project(&h.mcode, h.ui, fp_id);
        snprintf(h.mcode.store.selected_project_id, sizeof h.mcode.store.selected_project_id,
                 "%s", saved_sel_pid);
        if (saved_sel_tid[0] && mcode_store_find_thread(&h.mcode.store, saved_sel_tid)) {
            mcode_ui_select_thread(&h.mcode, saved_sel_tid);
        }
        h.mcode.store.show_sidebar = saved_sidebar;
        h.mcode.store.show_diff_panel = saved_diff;
        h.mcode.store.show_terminal_panel = saved_term;
        h.chrome.settings.appearance.theme_mode = saved_theme;
        h.chrome.last_notify_message[0] = '\0';
        cui_input_mouse_leave(h.ui);
        step_frames(&h, 4);
    }

    /* Chat response filename link color under default CUI_ACCENT_NEUTRAL (dark & light) */
    {
        char saved_sel_pid[64] = "", saved_sel_tid[64] = "";
        snprintf(saved_sel_pid, sizeof saved_sel_pid, "%s", h.mcode.store.selected_project_id);
        snprintf(saved_sel_tid, sizeof saved_sel_tid, "%s", h.mcode.store.selected_thread_id);
        bool saved_sidebar = h.mcode.store.show_sidebar;
        bool saved_diff = h.mcode.store.show_diff_panel;
        bool saved_term = h.mcode.store.show_terminal_panel;
        app_theme_mode saved_theme = h.chrome.settings.appearance.theme_mode;
        cui_accent saved_accent = h.chrome.settings.appearance.accent;

        mcode_project *p0 = mcode_store_find_project_by_path(&h.mcode.store, repo_dir);
        char fn_tid[64] = "";
        mcode_thread *ft = p0 ? mcode_store_add_thread(&h.mcode.store, p0, "Chat Filename Colors",
                                                       APP_AGENT_CLAUDE, "", false, p0->path, "main") : NULL;
        CHECK(ft != NULL);
        if (ft) {
            snprintf(fn_tid, sizeof fn_tid, "%s", ft->id);
            ft->is_draft = false;
            mcode_turn *tr = mcode_thread_add_turn(ft, "Summarize updated files.");
            if (tr) {
                tr->running = false;
                mcode_block *b0 = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
                if (b0) {
                    mcode_str_set(&b0->text,
                        "Updated [src/z_target_needle.c](src/z_target_needle.c) and "
                        "[`src/main.c:2`](src/main.c:2) while leaving `FINDME_MARKER` plain.");
                }
            }

            h.chrome.settings.appearance.accent = CUI_ACCENT_NEUTRAL;
            mcode_ui_select_thread(&h.mcode, fn_tid);
            h.mcode.active_tab = -1;
            h.mcode.store.show_diff_panel = false;
            h.mcode.store.show_terminal_panel = false;

            const app_theme_mode modes[2] = { APP_THEME_DARK, APP_THEME_LIGHT };
            const char *shots[2] = { "203_chat_filename_colors_dark.png", "204_chat_filename_colors_light.png" };
            for (int mi = 0; mi < 2; ++mi) {
                h.chrome.settings.appearance.theme_mode = modes[mi];
                step_frames(&h, 16);
                CHECK(!cui_needs_redraw(h.ui));

                cui_push_id(h.ui, "thread-transcript");
                cui_push_id(h.ui, fn_tid);
                cui_push_id_int(h.ui, 0);
                cui_rect md_r = cui_get_rect(h.ui, cui_make_id(h.ui, "blk-0-0"));
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                cui_pop_id(h.ui);
                CHECK(md_r.w > 200.0f && md_r.h > 14.0f);

                const cui_draw_data *dd = cui_get_draw_data(h.ui);
                CHECK(dd != NULL);
                if (dd) {
                    cui_sw_render(h.sw, dd, h.pixels, h.width, h.height, h.width * 4, CUI_SW_RGBA);
                    int x0 = (int)md_r.x; if (x0 < 0) x0 = 0;
                    int y0 = (int)md_r.y; if (y0 < 0) y0 = 0;
                    int x1 = (int)(md_r.x + md_r.w); if (x1 > h.width) x1 = h.width;
                    int y1 = (int)(md_r.y + md_r.h); if (y1 > h.height) y1 = h.height;
                    int colored_px = 0;
                    for (int py = y0; py < y1; ++py) {
                        for (int px = x0; px < x1; ++px) {
                            const uint8_t *p = &h.pixels[(py * h.width + px) * 4];
                            if ((int)p[2] - (int)p[0] > 35 && p[2] > 110) ++colored_px;
                        }
                    }
                    CHECK(colored_px >= 20);
                }
                if (h.chrome.last_notify_handle > 0) cui_toast_dismiss(h.ui, h.chrome.last_notify_handle);
                save_screenshot(&h, shots[mi]);
            }
        }

        if (fn_tid[0]) mcode_ui_delete_thread(&h.mcode, h.ui, fn_tid);
        snprintf(h.mcode.store.selected_project_id, sizeof h.mcode.store.selected_project_id,
                 "%s", saved_sel_pid);
        if (saved_sel_tid[0] && mcode_store_find_thread(&h.mcode.store, saved_sel_tid)) {
            mcode_ui_select_thread(&h.mcode, saved_sel_tid);
        }
        h.mcode.store.show_sidebar = saved_sidebar;
        h.mcode.store.show_diff_panel = saved_diff;
        h.mcode.store.show_terminal_panel = saved_term;
        h.chrome.settings.appearance.theme_mode = saved_theme;
        h.chrome.settings.appearance.accent = saved_accent;
        h.chrome.last_notify_message[0] = '\0';
        cui_input_mouse_leave(h.ui);
        step_frames(&h, 4);
    }

    /* Material Icon Theme file icon resolution & visual verification (dark & light) */
    {
        struct {
            const char *path;
            const char *dark_name;
            const char *light_name;
        } cases[] = {
            { "app/src/Routes/AdminRoutes.php",   "php",            "php" },
            { "C:\\app\\index.PHP",               "php",            "php" },
            { "views/home.blade.php",             "laravel",        "laravel" },
            { "app/templates/app_reports.twig",   "twig",           "twig" },
            { "db.sql",                           "database",       "database" },
            { "prisma/schema.prisma",             "prisma",         "prisma" },
            { "composer.lock",                    "lock",           "lock" },
            { "package-lock.json",                "lock",           "lock" },
            { "pnpm-lock.yaml",                   "lock",           "lock" },
            { "go.sum",                           "lock",           "lock" },
            { "package.json",                     "nodejs",         "nodejs" },
            { "composer.json",                    "json",           "json" },
            { ".eslintrc.json",                   "eslint",         "eslint" },
            { "tsconfig.json",                    "tsconfig",       "tsconfig" },
            { "vite.config.ts",                   "vite",           "vite" },
            { "next.config.mjs",                  "next",           "next_light" },
            { "tailwind.config.js",               "tailwindcss",    "tailwindcss" },
            { "Cargo.toml",                       "toml",           "toml_light" },
            { "template.jinja2",                  "jinja",          "jinja_light" },
            { "pnpm-workspace.yaml",              "pnpm",           "pnpm_light" },
            { "bunfig.toml",                      "bun",            "bun_light" },
            { "policy.hcl",                       "hcl",            "hcl_light" },
            { ".gitignore",                       "git",            "git" },
            { ".htaccess",                        "settings",       "settings" },
            { ".env",                             "tune",           "tune" },
            { ".env.local",                       "tune",           "tune" },
            { "cert.pem",                         "key",            "key" },
            { "Dockerfile",                       "docker",         "docker" },
            { "Dockerfile.prod",                  "docker",         "docker" },
            { "docker-compose.yml",               "docker",         "docker" },
            { "LICENSE",                          "license",        "license" },
            { "LICENSE.md",                       "license",        "license" },
            { "README.md",                        "readme",         "readme" },
            { "AGENTS.md",                        "markdown",       "markdown" },
            { "styles.css",                       "css",            "css" },
            { "theme.scss",                       "sass",           "sass" },
            { "App.jsx",                          "react",          "react" },
            { "App.tsx",                          "react_ts",       "react_ts" },
            { "types.d.ts",                       "typescript-def", "typescript-def" },
            { "App.vue",                          "vue",            "vue" },
            { "App.svelte",                       "svelte",         "svelte" },
            { "index.astro",                      "astro",          "astro" },
            { "Main.java",                        "java",           "java" },
            { "App.kt",                           "kotlin",         "kotlin" },
            { "View.swift",                       "swift",          "swift" },
            { "Program.cs",                       "csharp",         "csharp" },
            { "app.rb",                           "ruby",           "ruby" },
            { "Gemfile",                          "gemfile",        "gemfile" },
            { "main.dart",                        "dart",           "dart" },
            { "mix.exs",                          "elixir",         "elixir" },
            { "init.lua",                         "lua",            "lua" },
            { "build.zig",                        "zig",            "zig" },
            { "query.graphql",                    "graphql",        "graphql" },
            { "data.csv",                         "table",          "table" },
            { "report.pdf",                       "pdf",            "pdf" },
            { "notebook.ipynb",                   "jupyter",        "jupyter" },
            { "demo.mp4",                         "video",          "video" },
            { "track.mp3",                        "audio",          "audio" },
            { "Inter.woff2",                      "font",           "font" },
            { "release.zip",                      "zip",            "zip" },
            { "deploy.tf",                        "terraform",      "terraform" },
            { "shader.wgsl",                      "shader",         "shader" },
            { ".zshrc",                           "console",        "console" },
            { "run.ps1",                          "powershell",     "powershell" },
            { "CLAUDE.md",                        "claude",         "claude" },
            { "copilot-instructions.md",          "copilot",        "copilot_light" },
            { ".cursorrules",                     "cursor",         "cursor_light" },
            { "GEMINI.md",                        "gemini",         "gemini" },
            { "Button.stories.tsx",               "storybook",      "storybook" },
            { "Button.test.tsx",                  "test-jsx",       "test-jsx" },
            { "auth.spec.ts",                     "test-ts",        "test-ts" },
            { "utils.test.js",                    "test-js",        "test-js" },
            { "vitest.config.ts",                 "vitest",         "vitest" },
            { "playwright.config.ts",             "playwright",     "playwright" },
            { "turbo.json",                       "turborepo",      "turborepo_light" },
            { "deno.json",                        "deno",           "deno_light" },
            { "vercel.json",                      "vercel",         "vercel_light" },
            { "netlify.toml",                     "netlify",        "netlify_light" },
            { "openapi.yaml",                     "openapi",        "openapi_light" },
            { "remix.config.js",                  "remix",          "remix_light" },
            { "phpunit.xml",                      "phpunit",        "phpunit" },
            { "phpstan.neon",                     "phpstan",        "phpstan" },
            { "uv.lock",                          "uv",             "uv" },
            { "ruff.toml",                        "ruff",           "ruff" },
            { "AndroidManifest.xml",              "android",        "android" },
            { "Fastfile",                         "fastlane",       "fastlane" },
            { "Justfile",                         "just",           "just" },
            { "CHANGELOG.md",                     "changelog",      "changelog" },
            { "diagram.mmd",                      "mermaid",        "mermaid" },
            { "design.fig",                       "figma",          "figma" },
            { "scene.glb",                        "3d",             "3d" },
            { "cert.crt",                         "certificate",    "certificate" },
            { "unknown.xyz",                      "document",       "document" },
        };

        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            CHECK_STR(mcode_ui_resolve_file_icon_name(cases[i].path, true), cases[i].dark_name);
            CHECK_STR(mcode_ui_resolve_file_icon_name(cases[i].path, false), cases[i].light_name);
        }

        /* Visual screenshot of right sidebar Changes + Files with Material file icons */
        char saved_sel_pid[MCODE_ID_MAX] = "", saved_sel_tid[MCODE_ID_MAX] = "";
        snprintf(saved_sel_pid, sizeof saved_sel_pid, "%s", h.mcode.store.selected_project_id);
        snprintf(saved_sel_tid, sizeof saved_sel_tid, "%s", h.mcode.store.selected_thread_id);
        bool saved_sidebar = h.mcode.store.show_sidebar;
        bool saved_diff = h.mcode.store.show_diff_panel;
        bool saved_term = h.mcode.store.show_terminal_panel;
        app_theme_mode saved_theme = h.chrome.settings.appearance.theme_mode;

        char icon_dir[MCODE_PATH_MAX];
        make_temp_dir(icon_dir, sizeof icon_dir, "icon-demo");
        char ierr[256] = "";
        CHECK(mcode_git_init_repo(icon_dir, ierr, sizeof ierr));
        const char *demo_files[] = {
            ".env.local", ".gitignore", ".htaccess", "AdminRoutes.php",
            "App.kt", "App.vue", "Cargo.toml", "Dockerfile", "LICENSE",
            "Main.java", "README.md", "View.swift", "app_reports.twig",
            "composer.json", "composer.lock", "data.csv", "db.sql",
            "index.php", "report.pdf", "styles.css", "theme.scss"
        };
        for (size_t fi = 0; fi < sizeof(demo_files) / sizeof(demo_files[0]); ++fi) {
            CHECK(mcode_file_write(icon_dir, demo_files[fi], "demo\n", 5, ierr, sizeof ierr));
        }

        mcode_project *ip = mcode_ui_add_project_and_open(&h.mcode, h.ui, icon_dir, "IconDemo");
        CHECK(ip != NULL);
        char ip_id[MCODE_ID_MAX] = "";
        if (ip) {
            snprintf(ip_id, sizeof ip_id, "%s", ip->id);
            h.mcode.store.show_sidebar = false;
            h.mcode.store.show_diff_panel = true;
            h.mcode.store.show_terminal_panel = false;
            h.mcode.active_tab = -1;
            for (int w = 0; w < 40 && h.mcode.git_file_count == 0; ++w) {
                step_frames(&h, 1);
                ui_sleep_ms(15);
            }
            const app_theme_mode modes[2] = { APP_THEME_DARK, APP_THEME_LIGHT };
            const char *shots[2] = { "205_common_file_icons_dark.png", "206_common_file_icons_light.png" };
            for (int mi = 0; mi < 2; ++mi) {
                h.chrome.settings.appearance.theme_mode = modes[mi];
                step_frames(&h, 12);
                if (h.chrome.last_notify_handle > 0) cui_toast_dismiss(h.ui, h.chrome.last_notify_handle);
                step_frames(&h, 2);
                save_screenshot(&h, shots[mi]);
            }
            /* Remove all threads belonging to the temporary project before removing the project */
            for (int ti = h.mcode.store.thread_count - 1; ti >= 0; --ti) {
                if (strcmp(h.mcode.store.threads[ti].project_id, ip_id) == 0) {
                    char tid[MCODE_ID_MAX];
                    snprintf(tid, sizeof tid, "%s", h.mcode.store.threads[ti].id);
                    mcode_ui_delete_thread(&h.mcode, h.ui, tid);
                }
            }
            mcode_ui_remove_project(&h.mcode, h.ui, ip_id);
        }
        snprintf(h.mcode.store.selected_project_id, sizeof h.mcode.store.selected_project_id,
                 "%s", saved_sel_pid);
        if (saved_sel_tid[0] && mcode_store_find_thread(&h.mcode.store, saved_sel_tid)) {
            mcode_ui_select_thread(&h.mcode, saved_sel_tid);
        }
        h.mcode.store.show_sidebar = saved_sidebar;
        h.mcode.store.show_diff_panel = saved_diff;
        h.mcode.store.show_terminal_panel = saved_term;
        h.chrome.settings.appearance.theme_mode = saved_theme;
        h.chrome.last_notify_message[0] = '\0';
        cui_input_mouse_leave(h.ui);
        step_frames(&h, 4);
    }

    /* Local thread immediate send: Enter clears composer, shows turn on next frame, requests redraw */
    {
        char saved_sel_pid[64] = "", saved_sel_tid[64] = "";
        snprintf(saved_sel_pid, sizeof saved_sel_pid, "%s", h.mcode.store.selected_project_id);
        snprintf(saved_sel_tid, sizeof saved_sel_tid, "%s", h.mcode.store.selected_thread_id);
        bool saved_sidebar = h.mcode.store.show_sidebar;
        bool saved_diff = h.mcode.store.show_diff_panel;
        bool saved_term = h.mcode.store.show_terminal_panel;
        app_theme_mode saved_theme = h.chrome.settings.appearance.theme_mode;
        app_busy_submit_mode saved_busy_mode = h.chrome.settings.mcode.busy_submit_mode;
        char saved_claude_bin[sizeof h.chrome.settings.mcode.claude_bin];
        snprintf(saved_claude_bin, sizeof saved_claude_bin, "%s", h.chrome.settings.mcode.claude_bin);

        char fast_cli[MCODE_PATH_MAX];
#ifdef _WIN32
        snprintf(fast_cli, sizeof fast_cli, "%s/mock-fast-claude.cmd", tmp_base);
        write_text_file(fast_cli, "@more >nul\r\n");
#else
        snprintf(fast_cli, sizeof fast_cli, "%s/mock-fast-claude.sh", tmp_base);
        write_text_file(fast_cli, "#!/bin/sh\nwhile IFS= read -r _; do :; done\n");
        (void)chmod(fast_cli, 0755);
#endif
        snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin,
                 "%s", fast_cli);
        h.chrome.settings.mcode.busy_submit_mode = APP_BUSY_SUBMIT_STEER;
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);

        mcode_project *p0 = mcode_store_find_project_by_path(&h.mcode.store, repo_dir);
        bool saved_p0_collapsed = p0 ? p0->collapsed : false;
        mcode_thread *lt = p0 ? mcode_store_add_thread(&h.mcode.store, p0, "New thread",
                                                       APP_AGENT_CLAUDE, "", false, p0->path, "main") : NULL;
        CHECK(lt != NULL);
        char lt_id[MCODE_ID_MAX] = "";
        if (lt) {
            snprintf(lt_id, sizeof lt_id, "%s", lt->id);
            lt->is_draft = true;
            mcode_ui_select_thread(&h.mcode, lt_id);
            h.mcode.active_tab = -1;
            h.mcode.store.show_sidebar = true;
            h.mcode.store.show_diff_panel = false;
            h.mcode.store.show_terminal_panel = false;
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 3);

            mcode_thread_set_composer_draft(lt, "Send immediately without lag");
            mcode_ui_focus_composer(&h.mcode, h.ui);
            step_frames(&h, 2);

            /* Press Enter: must add turn, clear composer, and request immediate redraw (no 0.53s wait). */
            press_key(&h, CUI_KEY_ENTER, 0);
            CHECK(cui_needs_redraw(h.ui));
            CHECK(lt->turn_count == 1);
            CHECK(!lt->is_draft);
            CHECK(lt->active_run != NULL);
            CHECK(lt->turns[0].running);
            CHECK_STR(mcode_str_cstr(&lt->composer_draft), "");

            /* Very next frame renders the transcript & new user turn box immediately. */
            step_frames(&h, 2);
            cui_push_id(h.ui, "thread-transcript");
            cui_push_id(h.ui, lt->id);
            cui_push_id_int(h.ui, 0);
            cui_rect turn0_r = cui_get_rect(h.ui, cui_make_id(h.ui, "turn-box"));
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            cui_pop_id(h.ui);
            CHECK(turn0_r.w > 120.0f && turn0_r.h > 20.0f);

            save_screenshot(&h, "207_local_instant_send_dark.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
            step_frames(&h, 3);
            save_screenshot(&h, "208_local_instant_send_light.png");
            h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
            step_frames(&h, 2);

            /* Async Git checkpoint completes in the background and populates turn->checkpoint_tree. */
            for (int w = 0; w < 200 && !lt->turns[0].checkpoint_tree[0]; ++w) {
                step_frames(&h, 1);
                ui_sleep_ms(15);
            }
            CHECK(strlen(lt->turns[0].checkpoint_tree) >= 40);

            /* Local steer while running also requests immediate redraw. */
            mcode_thread_set_composer_draft(lt, "Redirect immediately");
            mcode_ui_focus_composer(&h.mcode, h.ui);
            step_frames(&h, 2);
            press_key(&h, CUI_KEY_ENTER, 0);
            CHECK(cui_needs_redraw(h.ui));
            CHECK_STR(mcode_str_cstr(&lt->composer_draft), "");

            if (lt->active_run) {
                mcode_agent_destroy_timeout(lt->active_run, 200);
                lt->active_run = NULL;
            }
            if (lt->title_run) {
                mcode_agent_title_destroy(lt->title_run);
                lt->title_run = NULL;
            }
            mcode_ui_delete_thread(&h.mcode, h.ui, lt_id);
        }
        p0 = mcode_store_find_project_by_path(&h.mcode.store, repo_dir);
        if (p0) p0->collapsed = saved_p0_collapsed;

        snprintf(h.chrome.settings.mcode.claude_bin, sizeof h.chrome.settings.mcode.claude_bin,
                 "%s", saved_claude_bin);
        h.chrome.settings.mcode.busy_submit_mode = saved_busy_mode;
        mcode_agent_detect_clis(&h.chrome.settings, &h.mcode.cli_status);
        snprintf(h.mcode.store.selected_project_id, sizeof h.mcode.store.selected_project_id,
                 "%s", saved_sel_pid);
        if (saved_sel_tid[0] && mcode_store_find_thread(&h.mcode.store, saved_sel_tid)) {
            mcode_ui_select_thread(&h.mcode, saved_sel_tid);
        }
        h.mcode.store.show_sidebar = saved_sidebar;
        h.mcode.store.show_diff_panel = saved_diff;
        h.mcode.store.show_terminal_panel = saved_term;
        h.chrome.settings.appearance.theme_mode = saved_theme;
        h.chrome.last_notify_message[0] = '\0';
        cui_input_mouse_leave(h.ui);
        step_frames(&h, 4);
    }

#ifdef __APPLE__
    /* iOS Run App end-to-end UI flow: clicking topbar iOS button auto-boots an iPhone simulator
     * (preferring iPhone over iPad) and dispatches Xcode build+install+launch to the terminal. */
    {
        char saved_sel_pid[64] = "", saved_sel_tid[64] = "";
        snprintf(saved_sel_pid, sizeof saved_sel_pid, "%s", h.mcode.store.selected_project_id);
        snprintf(saved_sel_tid, sizeof saved_sel_tid, "%s", h.mcode.store.selected_thread_id);
        bool saved_sidebar = h.mcode.store.show_sidebar;
        bool saved_diff = h.mcode.store.show_diff_panel;
        bool saved_term = h.mcode.store.show_terminal_panel;
        app_theme_mode saved_theme = h.chrome.settings.appearance.theme_mode;
        char old_xcrun[1024] = "";
        const char *ex = getenv("MCODE_IOS_XCRUN_BIN");
        if (ex) snprintf(old_xcrun, sizeof old_xcrun, "%s", ex);

        char ios_tmp[MCODE_PATH_MAX];
        snprintf(ios_tmp, sizeof ios_tmp, "%s/iosrun", settings_dir);
        (void)mkdir(ios_tmp, 0755);
        char ios_proj_dir[MCODE_PATH_MAX + 32];
        char ios_xcodeproj[MCODE_PATH_MAX + 64];
        char mock_xcrun[MCODE_PATH_MAX + 32];
        char booted_flag[MCODE_PATH_MAX + 32];
        char boot_log[MCODE_PATH_MAX + 32];
        snprintf(ios_proj_dir, sizeof ios_proj_dir, "%s/app", ios_tmp);
        snprintf(ios_xcodeproj, sizeof ios_xcodeproj, "%s/SampleApp.xcodeproj", ios_proj_dir);
        snprintf(mock_xcrun, sizeof mock_xcrun, "%s/mock_xcrun.sh", ios_tmp);
        snprintf(booted_flag, sizeof booted_flag, "%s/booted", ios_tmp);
        snprintf(boot_log, sizeof boot_log, "%s/boot.log", ios_tmp);
        (void)mkdir(ios_proj_dir, 0755);
        (void)mkdir(ios_xcodeproj, 0755);

        FILE *xf = fopen(mock_xcrun, "wb");
        CHECK(xf != NULL);
        if (xf) {
            fprintf(xf,
                    "#!/bin/sh\n"
                    "if [ \"$1\" = \"--find\" ] && [ \"$2\" = \"simctl\" ]; then echo '%s'; exit 0; fi\n"
                    "if [ \"$1\" = \"simctl\" ] && [ \"$2\" = \"list\" ]; then\n"
                    "  st=Shutdown\n"
                    "  [ -f '%s' ] && st=Booted\n"
                    "  printf '{\"devices\":{\"com.apple.CoreSimulator.SimRuntime.iOS-26-3\":["
                    "{\"udid\":\"AAAA1111-1111-1111-1111-111111111111\",\"name\":\"iPad (A16)\",\"state\":\"Shutdown\",\"isAvailable\":true},"
                    "{\"udid\":\"BBBB2222-2222-2222-2222-222222222222\",\"name\":\"iPhone 17\",\"state\":\"%%s\",\"isAvailable\":true}"
                    "]}}\\n' \"$st\"\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$1\" = \"simctl\" ] && [ \"$2\" = \"boot\" ]; then\n"
                    "  echo \"boot $3\" >> '%s'\n"
                    "  sleep 0.15\n"
                    "  : > '%s'\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$1\" = \"simctl\" ] && [ \"$2\" = \"ui\" ]; then echo light; exit 0; fi\n"
                    "if [ \"$1\" = \"simctl\" ] && [ \"$2\" = \"shutdown\" ]; then rm -f '%s'; exit 0; fi\n"
                    "exit 1\n",
                    mock_xcrun, booted_flag, boot_log, booted_flag, booted_flag);
            fclose(xf);
            (void)chmod(mock_xcrun, 0755);
        }

        /* Reset any prior iOS manager so the new mock xcrun is picked up */
        mcode_ui_ios_shutdown(&h.mcode);
        setenv("MCODE_IOS_XCRUN_BIN", mock_xcrun, 1);

        char ip_id[64] = "", it_id[64] = "";
        mcode_project *ip = mcode_store_add_project(&h.mcode.store, ios_proj_dir, "iOS Sample");
        CHECK(ip != NULL);
        if (ip) {
            snprintf(ip_id, sizeof ip_id, "%s", ip->id);
            mcode_thread *it = mcode_store_add_thread(&h.mcode.store, ip, "iOS Run Test",
                                                      APP_AGENT_CLAUDE, "", false, ios_proj_dir, "main");
            CHECK(it != NULL);
            if (it) {
                snprintf(it_id, sizeof it_id, "%s", it->id);
                mcode_ui_select_thread(&h.mcode, it->id);
            }
        }
        h.mcode.store.show_terminal_panel = false;
        h.mcode.ios_open = false;
        h.mcode.ios_active = false;
        h.mcode.ios_project_checked_path[0] = '\0';
        h.mcode.ios_tab_synced_path[0] = '\0';
        step_frames(&h, 4);

        cui_rect ios_run_r = cui_get_rect(h.ui, cui_make_id(h.ui, "tb-ios-run"));
        CHECK(ios_run_r.w > 24.0f && ios_run_r.h >= 22.0f);
        click_rect_center(&h, ios_run_r);
        step_frames(&h, 3);
        CHECK(h.mcode.ios_open && h.mcode.ios_active);
        CHECK(mcode_ui_ios_is_starting_run(&h.mcode));
        save_screenshot(&h, "203_ios_run_booting_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 2);
        save_screenshot(&h, "204_ios_run_booting_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;

        /* Poll until mock simulator boots and run command opens & dispatches to terminal */
        bool dispatched = false;
        for (int wi = 0; wi < 120; ++wi) {
            step_frames(&h, 2);
            if (!mcode_ui_ios_is_starting_run(&h.mcode) &&
                mcode_ui_ios_is_connected(&h.mcode) &&
                h.mcode.store.show_terminal_panel) {
                dispatched = true;
                break;
            }
            ui_sleep_ms(30);
        }
        CHECK(dispatched);

        /* Verify the iPhone (not iPad) simulator was auto-booted */
        {
            char blog[512] = "";
            FILE *bf = fopen(boot_log, "rb");
            if (bf) {
                size_t bn = fread(blog, 1, sizeof(blog) - 1, bf);
                blog[bn] = '\0';
                fclose(bf);
            }
            CHECK(strstr(blog, "boot BBBB2222-2222-2222-2222-222222222222") != NULL);
            CHECK(strstr(blog, "AAAA1111") == NULL);
        }

        /* Verify terminal received the Xcode build+install+launch command for SampleApp */
        bool saw_term_cmd = false;
        for (int wi = 0; wi < 80 && !saw_term_cmd; ++wi) {
            step_frames(&h, 2);
            if (h.mcode.active_term >= 0 && h.mcode.active_term < h.mcode.term_count) {
                cui_vterm_session *ts = h.mcode.terms[h.mcode.active_term].session;
                if (ts) {
                    char *txt = cui_vterm_copy_screen(ts);
                    if (txt) {
                        /* Strip line-wrap newlines so long commands match reliably at any terminal width */
                        char *dst = txt;
                        for (const char *src = txt; *src; ++src) {
                            if (*src != '\n' && *src != '\r') *dst++ = *src;
                        }
                        *dst = '\0';
                        if (strstr(txt, "SampleApp.xcodeproj") != NULL &&
                            strstr(txt, "simctl install") != NULL &&
                            strstr(txt, "BBBB2222-2222-2222-2222-222222222222") != NULL) {
                            saw_term_cmd = true;
                        }
                        free(txt);
                    }
                }
            }
            ui_sleep_ms(30);
        }
        CHECK(saw_term_cmd);
        if (h.chrome.last_notify_handle > 0) cui_toast_dismiss(h.ui, h.chrome.last_notify_handle);
        step_frames(&h, 3);
        save_screenshot(&h, "205_ios_run_dispatched_dark.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_LIGHT;
        step_frames(&h, 2);
        save_screenshot(&h, "206_ios_run_dispatched_light.png");
        h.chrome.settings.appearance.theme_mode = APP_THEME_DARK;
        step_frames(&h, 2);

        /* Stopping the iOS simulator should not emit a notification on success */
        h.chrome.last_notify_message[0] = '\0';
        cui_rect ios_stop_btn = cui_get_rect(h.ui, cui_make_id(h.ui, "ios-btn-stop"));
        CHECK(ios_stop_btn.w >= 24.0f && ios_stop_btn.h >= 24.0f);
        click_rect_center(&h, ios_stop_btn);
        bool ios_stopped = false;
        for (int wi = 0; wi < 100; ++wi) {
            step_frames(&h, 2);
            if (!mcode_ui_ios_is_connected(&h.mcode)) {
                ios_stopped = true;
                break;
            }
            ui_sleep_ms(25);
        }
        CHECK(ios_stopped);
        CHECK_STR(h.chrome.last_notify_message, "");

        /* Close temporary terminal tabs belonging to this project before cleanup */
        for (int ti = h.mcode.term_count - 1; ti >= 0; --ti) {
            if (strcmp(h.mcode.terms[ti].project_id, ip_id) == 0 ||
                strcmp(h.mcode.terms[ti].cwd, ios_proj_dir) == 0) {
                mcode_ui_close_terminal_tab(&h.mcode, ti);
            }
        }
        mcode_ui_ios_shutdown(&h.mcode);
        h.mcode.ios_open = false;
        h.mcode.ios_active = false;
        h.mcode.ios_auto_opened = false;
        h.mcode.ios_project_checked_path[0] = '\0';
        h.mcode.ios_tab_synced_path[0] = '\0';
        if (old_xcrun[0]) setenv("MCODE_IOS_XCRUN_BIN", old_xcrun, 1);
        else unsetenv("MCODE_IOS_XCRUN_BIN");

        if (it_id[0]) mcode_ui_delete_thread(&h.mcode, h.ui, it_id);
        if (ip_id[0]) mcode_ui_remove_project(&h.mcode, h.ui, ip_id);
        snprintf(h.mcode.store.selected_project_id, sizeof h.mcode.store.selected_project_id,
                 "%s", saved_sel_pid);
        if (saved_sel_tid[0] && mcode_store_find_thread(&h.mcode.store, saved_sel_tid)) {
            mcode_ui_select_thread(&h.mcode, saved_sel_tid);
        }
        h.mcode.store.show_sidebar = saved_sidebar;
        h.mcode.store.show_diff_panel = saved_diff;
        h.mcode.store.show_terminal_panel = saved_term;
        h.chrome.settings.appearance.theme_mode = saved_theme;
        h.chrome.last_notify_message[0] = '\0';
        if (h.chrome.last_notify_handle > 0) cui_toast_dismiss(h.ui, h.chrome.last_notify_handle);
        cui_input_mouse_leave(h.ui);
        step_frames(&h, 4);
    }
#endif

    mcode_app_shutdown(&h.mcode);
    cui_destroy(h.ui);
    cui_sw_destroy(h.sw);
    app_chrome_shutdown(&h.chrome);
    free(h.pixels);

    /* Verify Mcode workspace state persisted to SQLite while settings stayed JSON */
    {
        char db_path[MCODE_PATH_MAX];
        snprintf(db_path, sizeof db_path, "%s/mcode.db", settings_dir);
        FILE *dbf = fopen(db_path, "rb");
        CHECK(dbf != NULL);
        if (dbf) {
            char hdr[16] = "";
            CHECK(fread(hdr, 1, sizeof hdr, dbf) == sizeof hdr &&
                  memcmp(hdr, "SQLite format 3\0", 16) == 0);
            fclose(dbf);
        }
        check_file_contains(settings_dir, "settings.json", "{");
        mcode_store reloaded;
        mcode_store_init(&reloaded);
        CHECK(mcode_store_load(&reloaded, db_path));
        CHECK(reloaded.project_count >= 1 && reloaded.thread_count >= 1);
        for (int i = 0; i < reloaded.project_count; ++i) {
            CHECK(reloaded.projects[i].collapsed);
        }
        if (renamed_tid[0]) {
            mcode_thread *rt = mcode_store_find_or_load_thread(&reloaded, renamed_tid);
            CHECK(rt != NULL);
            if (rt) CHECK_STR(rt->title, "Refactored Auth Flow");
        }
        mcode_store_free(&reloaded);
    }

    if (g_failures > 0) {
        fprintf(stderr, "ui_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("ui_tests: all interactive UI checks passed\n");
    return 0;
}
