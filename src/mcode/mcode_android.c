#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_android.h"
#include "mcode_android_grpc.h"
#include "mcode_proc.h"
#include "mcode_thread.h"
#include "mcode_types.h"
#include "platform.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

enum {
    ANDROID_INPUT_QUEUE_CAP = 32,
    ANDROID_MAX_LAUNCHED_EMUS = 4,
    ANDROID_SCREENCAP_MAX_BYTES = 48 * 1024 * 1024,
    ANDROID_ADB_TIMEOUT_MS = 5000,
    ANDROID_SCREENCAP_TIMEOUT_MS = 4000,
};

typedef enum {
    ANDROID_CMD_TAP = 0,
    ANDROID_CMD_SWIPE,
    ANDROID_CMD_TOUCH_DOWN,
    ANDROID_CMD_TOUCH_MOVE,
    ANDROID_CMD_TOUCH_UP,
    ANDROID_CMD_KEYEVENT,
    ANDROID_CMD_TEXT,
    ANDROID_CMD_ROTATE,
    ANDROID_CMD_STOP_EMU,
} android_cmd_kind;

typedef struct {
    android_cmd_kind kind;
    char serial[MCODE_ANDROID_SERIAL_MAX];
    int x1, y1, x2, y2;
    int arg; /* duration_ms, keycode, or rotation */
    char text[256];
} android_cmd;

typedef struct {
    mcode_android_mgr *mgr;
    char avd_name[MCODE_ANDROID_NAME_MAX];
    int grpc_port;
    mcode_proc *proc;
    bool exited;
    int exit_code;
    char last_err[MCODE_ANDROID_ERR_MAX];
} launched_emu_slot;

struct mcode_android_mgr {
    mcode_mutex mu;
    mcode_cond cond;
    mcode_cond input_cond;

    mcode_thread_handle capture_thread;
    bool capture_started;
    mcode_thread_handle input_thread;
    bool input_started;

    bool shutdown;
    bool active;
    bool paused;
    bool refresh_requested;
    bool device_switched;
    double last_discover_at;
    double boost_until;

    void *wake_win;
    const char *wake_backend;

    bool has_adb;
    bool has_emulator;
    char adb_path[1024];
    char emulator_path[1024];

    mcode_android_device devices[MCODE_ANDROID_MAX_DEVICES];
    int device_count;
    mcode_android_avd avds[MCODE_ANDROID_MAX_AVDS];
    int avd_count;

    char selected_serial[MCODE_ANDROID_SERIAL_MAX];
    bool refreshing;
    bool launching;
    char launching_avd[MCODE_ANDROID_NAME_MAX];
    double launch_started_at;
    bool connected;
    bool using_grpc;
    int grpc_port;
    char grpc_token[256];
    int grpc_lcd_w;
    int grpc_lcd_h;
    int viewport_hint_w;
    int viewport_hint_h;
    int rotation;
    int screen_rotation;
    int corner_radii[4];
    char corner_queried_serial[MCODE_ANDROID_SERIAL_MAX];
    char error[MCODE_ANDROID_ERR_MAX];

    /* Latest decoded RGBA frame */
    unsigned char *frame_rgba;
    int frame_w;
    int frame_h;
    int device_w;
    int device_h;
    uint64_t frame_gen;
    uint64_t frame_hash;
    float fps;
    double last_frame_at;

    /* In-flight cancellable processes & gRPC sockets */
    mcode_proc *active_capture_proc;
    mcode_proc *active_input_proc;
    mcode_android_grpc_conn *active_grpc_stream;
    mcode_android_grpc_conn *active_grpc_input;

    /* Headless emulators spawned by Mcode (terminated on shutdown) */
    launched_emu_slot *launched[ANDROID_MAX_LAUNCHED_EMUS];

    /* Bounded async input command ring queue */
    android_cmd input_q[ANDROID_INPUT_QUEUE_CAP];
    int input_head;
    int input_count;
};

/* ---- SDK Tool Resolution ---- */

static bool try_sdk_tool(const char *sdk_root, const char *rel_posix, const char *rel_win,
                         char *out, size_t cap) {
    if (!sdk_root || !sdk_root[0] || !out || cap == 0) return false;
    char cand[4096];
#ifdef _WIN32
    (void)rel_posix;
    int n = snprintf(cand, sizeof cand, "%s\\%s", sdk_root, rel_win);
#else
    (void)rel_win;
    int n = snprintf(cand, sizeof cand, "%s/%s", sdk_root, rel_posix);
#endif
    if (n <= 0 || (size_t)n >= sizeof cand) return false;
    return mcode_find_executable(cand, out, cap);
}

static bool resolve_single_tool(const char *override_env, const char *bin_name,
                                const char *sdk_rel_posix, const char *sdk_rel_win,
                                char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!out || cap == 0) return false;

    const char *ov = getenv(override_env);
    if (ov && ov[0]) {
        if (strcmp(ov, "__disabled__") == 0 || strcmp(ov, "none") == 0) return false;
        return mcode_find_executable(ov, out, cap);
    }

    static const char *const k_sdk_envs[] = { "ANDROID_HOME", "ANDROID_SDK_ROOT" };
    for (size_t i = 0; i < sizeof k_sdk_envs / sizeof k_sdk_envs[0]; ++i) {
        const char *sdk = getenv(k_sdk_envs[i]);
        if (try_sdk_tool(sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
    }

    if (mcode_find_executable(bin_name, out, cap)) return true;

#ifdef _WIN32
    const char *local_app = getenv("LOCALAPPDATA");
    if (local_app && local_app[0]) {
        char sdk[4096];
        snprintf(sdk, sizeof sdk, "%s\\Android\\Sdk", local_app);
        if (try_sdk_tool(sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
    }
    const char *user_prof = getenv("USERPROFILE");
    if (user_prof && user_prof[0]) {
        char sdk[4096];
        snprintf(sdk, sizeof sdk, "%s\\AppData\\Local\\Android\\Sdk", user_prof);
        if (try_sdk_tool(sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
    }
    if (try_sdk_tool("C:\\Android\\Sdk", sdk_rel_posix, sdk_rel_win, out, cap)) return true;
#elif defined(__APPLE__)
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char sdk[4096];
        snprintf(sdk, sizeof sdk, "%s/Library/Android/sdk", home);
        if (try_sdk_tool(sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
        snprintf(sdk, sizeof sdk, "%s/Android/Sdk", home);
        if (try_sdk_tool(sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
    }
#else
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char sdk[4096];
        snprintf(sdk, sizeof sdk, "%s/Android/Sdk", home);
        if (try_sdk_tool(sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
        snprintf(sdk, sizeof sdk, "%s/android-sdk", home);
        if (try_sdk_tool(sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
    }
    if (try_sdk_tool("/opt/android-sdk", sdk_rel_posix, sdk_rel_win, out, cap)) return true;
    if (try_sdk_tool("/usr/lib/android-sdk", sdk_rel_posix, sdk_rel_win, out, cap)) return true;
#endif
    return false;
}

bool mcode_android_resolve_tools(char *adb_out, size_t adb_cap,
                                 char *emu_out, size_t emu_cap) {
    bool has_adb = resolve_single_tool("MCODE_ANDROID_ADB", "adb",
                                       "platform-tools/adb", "platform-tools\\adb.exe",
                                       adb_out, adb_cap);
    (void)resolve_single_tool("MCODE_ANDROID_EMULATOR", "emulator",
                              "emulator/emulator", "emulator\\emulator.exe",
                              emu_out, emu_cap);
    return has_adb;
}

/* ---- Pure Parsers & Frame Decoder ---- */

static void copy_friendly_name(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    size_t w = 0;
    for (const char *p = src ? src : ""; *p && w + 1 < cap; ++p) {
        dst[w++] = (*p == '_') ? ' ' : *p;
    }
    dst[w] = '\0';
}

int mcode_android_parse_devices(const char *text, mcode_android_device *out, int max_out) {
    if (!text || !out || max_out <= 0) return 0;
    int count = 0;
    const char *p = text;
    while (*p && count < max_out) {
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') ++eol;
        size_t len = (size_t)(eol - p);
        while (len > 0 && (*p == ' ' || *p == '\t')) { ++p; --len; }
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) --len;

        if (len > 0 && p[0] != '*' &&
            !(len >= 15 && strncmp(p, "List of devices", 15) == 0)) {
            char line[512];
            size_t clen = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
            memcpy(line, p, clen);
            line[clen] = '\0';

            char *tok1 = line;
            char *sp = tok1;
            while (*sp && !isspace((unsigned char)*sp)) ++sp;
            if (*sp) {
                *sp++ = '\0';
                while (*sp && isspace((unsigned char)*sp)) ++sp;
                char *tok2 = sp;
                while (*sp && !isspace((unsigned char)*sp)) ++sp;
                char *rest = *sp ? (*sp++ = '\0', sp) : sp;

                mcode_android_dev_state st;
                bool valid_state = true;
                if (strcmp(tok2, "device") == 0) st = MCODE_ANDROID_DEV_ONLINE;
                else if (strcmp(tok2, "offline") == 0) st = MCODE_ANDROID_DEV_OFFLINE;
                else if (strcmp(tok2, "unauthorized") == 0) st = MCODE_ANDROID_DEV_UNAUTHORIZED;
                else if (strcmp(tok2, "booting") == 0) st = MCODE_ANDROID_DEV_BOOTING;
                else valid_state = false;

                if (valid_state && tok1[0]) {
                    mcode_android_device *d = &out[count++];
                    memset(d, 0, sizeof *d);
                    snprintf(d->serial, sizeof d->serial, "%s", tok1);
                    d->state = st;
                    d->is_emulator = (strncmp(d->serial, "emulator-", 9) == 0);

                    const char *mp = strstr(rest, "model:");
                    if (mp) {
                        mp += 6;
                        char raw_model[MCODE_ANDROID_NAME_MAX];
                        size_t mw = 0;
                        while (*mp && !isspace((unsigned char)*mp) && mw + 1 < sizeof raw_model) {
                            raw_model[mw++] = *mp++;
                        }
                        raw_model[mw] = '\0';
                        copy_friendly_name(raw_model, d->model, sizeof d->model);
                    }
                    if (!d->model[0]) {
                        snprintf(d->model, sizeof d->model, "%s", d->serial);
                    }
                }
            }
        }

        p = eol;
        while (*p == '\r' || *p == '\n') ++p;
    }
    return count;
}

int mcode_android_parse_avds(const char *text, mcode_android_avd *out, int max_out) {
    if (!text || !out || max_out <= 0) return 0;
    int count = 0;
    const char *p = text;
    while (*p && count < max_out) {
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') ++eol;
        size_t len = (size_t)(eol - p);
        while (len > 0 && (*p == ' ' || *p == '\t')) { ++p; --len; }
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) --len;

        if (len > 0) {
            bool is_log = (len >= 5 && (strncmp(p, "INFO ", 5) == 0 ||
                                        strncmp(p, "INFO|", 5) == 0 ||
                                        strncmp(p, "WARN ", 5) == 0 ||
                                        strncmp(p, "ERROR", 5) == 0 ||
                                        strncmp(p, "WARNING", 7) == 0));
            bool has_space = false;
            for (size_t i = 0; i < len; ++i) {
                if (isspace((unsigned char)p[i])) { has_space = true; break; }
            }
            if (!is_log && !has_space) {
                mcode_android_avd *a = &out[count++];
                memset(a, 0, sizeof *a);
                size_t clen = len < sizeof(a->name) - 1 ? len : sizeof(a->name) - 1;
                memcpy(a->name, p, clen);
                a->name[clen] = '\0';
                copy_friendly_name(a->name, a->display_name, sizeof a->display_name);
            }
        }

        p = eol;
        while (*p == '\r' || *p == '\n') ++p;
    }
    return count;
}

static int parse_corner_pos_radius(const char *blk, const char *blk_end, const char *pos_name) {
    char needle[64];
    snprintf(needle, sizeof needle, "position=%s", pos_name);
    size_t nlen = strlen(needle);
    for (const char *p = blk; p + nlen < blk_end; ++p) {
        if (memcmp(p, needle, nlen) != 0) continue;
        const char *q = p + nlen;
        const char *lim = blk_end;
        for (const char *r = q; r < lim; ++r) {
            if (*r == '}') { lim = r; break; }
        }
        for (const char *r = q; r + 7 < lim; ++r) {
            if (memcmp(r, "radius=", 7) == 0) {
                int v = atoi(r + 7);
                if (v >= 0 && v <= 2048) return v;
            }
        }
    }
    return -1;
}

bool mcode_android_parse_rounded_corners(const char *dumpsys_text, int out_radii[4]) {
    if (out_radii) {
        out_radii[0] = out_radii[1] = out_radii[2] = out_radii[3] = 0;
    }
    if (!dumpsys_text || !out_radii) return false;

    /* Prefer primary DisplayDeviceInfo block so secondary virtual displays don't override it */
    const char *base = strstr(dumpsys_text, "DisplayDeviceInfo{");
    const char *rc = strstr(base ? base : dumpsys_text, "RoundedCorners{");
    if (!rc) return false;
    const char *end = strchr(rc, '\n');
    if (!end) end = rc + strlen(rc);

    int tl = parse_corner_pos_radius(rc, end, "TopLeft");
    int tr = parse_corner_pos_radius(rc, end, "TopRight");
    int br = parse_corner_pos_radius(rc, end, "BottomRight");
    int bl = parse_corner_pos_radius(rc, end, "BottomLeft");
    if (tl < 0 && tr < 0 && br < 0 && bl < 0) return false;

    out_radii[0] = tl > 0 ? tl : 0;
    out_radii[1] = tr > 0 ? tr : 0;
    out_radii[2] = br > 0 ? br : 0;
    out_radii[3] = bl > 0 ? bl : 0;
    return true;
}

static uint32_t read_le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t read_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void read_raw_pixel(const unsigned char *src, uint32_t fmt,
                                  unsigned int *r, unsigned int *g,
                                  unsigned int *b, unsigned int *a) {
    if (fmt == 1) { /* RGBA_8888 */
        *r = src[0]; *g = src[1]; *b = src[2]; *a = src[3];
    } else if (fmt == 2) { /* RGBX_8888 */
        *r = src[0]; *g = src[1]; *b = src[2]; *a = 255u;
    } else if (fmt == 3) { /* RGB_888 */
        *r = src[0]; *g = src[1]; *b = src[2]; *a = 255u;
    } else if (fmt == 4) { /* RGB_565 */
        uint16_t px = (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8));
        unsigned int r5 = (px >> 11) & 0x1Fu;
        unsigned int g6 = (px >> 5) & 0x3Fu;
        unsigned int b5 = px & 0x1Fu;
        *r = (r5 << 3) | (r5 >> 2);
        *g = (g6 << 2) | (g6 >> 4);
        *b = (b5 << 3) | (b5 >> 2);
        *a = 255u;
    } else { /* 5 = BGRA_8888 */
        *r = src[2]; *g = src[1]; *b = src[0]; *a = src[3];
    }
}

static bool decode_png_fallback(const unsigned char *data, size_t len,
                                unsigned char **out_rgba,
                                int *out_frame_w, int *out_frame_h,
                                int *out_device_w, int *out_device_h) {
    if (len < 24 || memcmp(data, "\x89PNG\r\n\x1a\n", 8) != 0) return false;
    int orig_w = 0, orig_h = 0;
    if (memcmp(data + 12, "IHDR", 4) == 0) {
        uint32_t iw = read_be32(data + 16);
        uint32_t ih = read_be32(data + 20);
        if (iw > 0 && ih > 0 && iw <= 8192 && ih <= 8192) {
            orig_w = (int)iw;
            orig_h = (int)ih;
        }
    }

    char tmp_path[4096];
    char id[MCODE_ID_MAX];
    mcode_gen_id(id, sizeof id, "adbfrm");
#ifdef _WIN32
    char tdir[MAX_PATH];
    DWORD tn = GetTempPathA((DWORD)sizeof tdir, tdir);
    if (tn == 0 || tn >= sizeof tdir) return false;
    snprintf(tmp_path, sizeof tmp_path, "%s%s.png", tdir, id);
#else
    const char *tdir = getenv("TMPDIR");
    if (!tdir || !tdir[0]) tdir = "/tmp";
    snprintf(tmp_path, sizeof tmp_path, "%s/%s.png", tdir, id);
#endif

    FILE *f = fopen(tmp_path, "wb");
    if (!f) return false;
    bool wrote = (fwrite(data, 1, len, f) == len);
    if (fclose(f) != 0) wrote = false;
    if (!wrote) {
        (void)remove(tmp_path);
        return false;
    }

    unsigned char *rgba = NULL;
    int fw = 0, fh = 0;
    bool ok = app_image_decode_file_rgba(tmp_path, 1280, &rgba, &fw, &fh);
    (void)remove(tmp_path);
    if (!ok || !rgba || fw <= 0 || fh <= 0) {
        free(rgba);
        return false;
    }
    *out_rgba = rgba;
    *out_frame_w = fw;
    *out_frame_h = fh;
    *out_device_w = orig_w > 0 ? orig_w : fw;
    *out_device_h = orig_h > 0 ? orig_h : fh;
    return true;
}

bool mcode_android_decode_screencap(const unsigned char *data, size_t len,
                                    unsigned char **out_rgba,
                                    int *out_frame_w, int *out_frame_h,
                                    int *out_device_w, int *out_device_h) {
    if (out_rgba) *out_rgba = NULL;
    if (out_frame_w) *out_frame_w = 0;
    if (out_frame_h) *out_frame_h = 0;
    if (out_device_w) *out_device_w = 0;
    if (out_device_h) *out_device_h = 0;
    if (!data || len < 16 || !out_rgba || !out_frame_w || !out_frame_h ||
        !out_device_w || !out_device_h) {
        return false;
    }

    if (len >= 24 && memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0) {
        return decode_png_fallback(data, len, out_rgba, out_frame_w, out_frame_h,
                                   out_device_w, out_device_h);
    }

    uint32_t w = read_le32(data + 0);
    uint32_t h = read_le32(data + 4);
    uint32_t fmt = read_le32(data + 8);
    if (w == 0 || h == 0 || w > 4096 || h > 4096) return false;

    size_t bpp = 0;
    if (fmt == 1 || fmt == 2 || fmt == 5) bpp = 4;
    else if (fmt == 3) bpp = 3;
    else if (fmt == 4) bpp = 2;
    else return false;

    size_t payload = (size_t)w * (size_t)h * bpp;
    size_t hdr = 0;
    if (len == 16 + payload || (len > 16 + payload && len <= 16 + payload + 64)) {
        hdr = 16;
    } else if (len == 12 + payload) {
        hdr = 12;
    } else {
        return false;
    }

    int step = 1;
    if (w > 1920 || h > 2880) step = 3;
    else if (w > 960 || h > 1440) step = 2;

    int fw = (int)(w / (uint32_t)step);
    int fh = (int)(h / (uint32_t)step);
    if (fw <= 0 || fh <= 0) {
        step = 1;
        fw = (int)w;
        fh = (int)h;
    }

    unsigned char *rgba = (unsigned char *)malloc((size_t)fw * (size_t)fh * 4u);
    if (!rgba) return false;

    const unsigned char *px = data + hdr;
    size_t src_stride = (size_t)w * bpp;

    if (step == 1 && fmt == 1) {
        memcpy(rgba, px, (size_t)fw * (size_t)fh * 4u);
    } else if (step == 1) {
        unsigned char *dst = rgba;
        for (uint32_t y = 0; y < h; ++y) {
            const unsigned char *row = px + (size_t)y * src_stride;
            for (uint32_t x = 0; x < w; ++x) {
                unsigned int r, g, b, a;
                read_raw_pixel(row + (size_t)x * bpp, fmt, &r, &g, &b, &a);
                dst[0] = (unsigned char)r;
                dst[1] = (unsigned char)g;
                dst[2] = (unsigned char)b;
                dst[3] = (unsigned char)a;
                dst += 4;
            }
        }
    } else {
        unsigned int area = (unsigned int)(step * step);
        unsigned char *dst = rgba;
        for (int y = 0; y < fh; ++y) {
            int sy0 = y * step;
            for (int x = 0; x < fw; ++x) {
                int sx0 = x * step;
                unsigned int sr = 0, sg = 0, sb = 0, sa = 0;
                for (int dy = 0; dy < step; ++dy) {
                    const unsigned char *row = px + (size_t)(sy0 + dy) * src_stride;
                    for (int dx = 0; dx < step; ++dx) {
                        unsigned int r, g, b, a;
                        read_raw_pixel(row + (size_t)(sx0 + dx) * bpp, fmt, &r, &g, &b, &a);
                        sr += r; sg += g; sb += b; sa += a;
                    }
                }
                dst[0] = (unsigned char)(sr / area);
                dst[1] = (unsigned char)(sg / area);
                dst[2] = (unsigned char)(sb / area);
                dst[3] = (unsigned char)(sa / area);
                dst += 4;
            }
        }
    }

    *out_rgba = rgba;
    *out_frame_w = fw;
    *out_frame_h = fh;
    *out_device_w = (int)w;
    *out_device_h = (int)h;
    return true;
}

bool mcode_android_escape_input_text(const char *utf8, char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!utf8 || !out || cap < 2) return false;
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)utf8; *p; ++p) {
        unsigned char c = *p;
        if (c < 0x20 || c >= 0x7F) continue;
        if (c == ' ') {
            if (w + 2 >= cap) break;
            out[w++] = '%';
            out[w++] = 's';
        } else if (strchr("\\'\"`$&|;()<>*?[~#!{}%", (int)c) != NULL) {
            if (w + 2 >= cap) break;
            out[w++] = '\\';
            out[w++] = (char)c;
        } else {
            if (w + 1 >= cap) break;
            out[w++] = (char)c;
        }
    }
    out[w] = '\0';
    return w > 0;
}

static uint64_t hash_rgba_frame(const unsigned char *rgba, int w, int h) {
    uint64_t h1 = 14695981039346656037ULL;
    size_t total = (size_t)w * (size_t)h * 4u;
    /* Sample in 64-bit chunks across the whole buffer for fast change detection */
    size_t n64 = total / 8u;
    const uint64_t *p64 = (const uint64_t *)rgba;
    for (size_t i = 0; i < n64; ++i) {
        h1 ^= p64[i];
        h1 *= 1099511628211ULL;
    }
    for (size_t i = n64 * 8u; i < total; ++i) {
        h1 ^= rgba[i];
        h1 *= 1099511628211ULL;
    }
    return h1;
}

/* ---- Cancellable Subprocess Runner ---- */

typedef struct {
    mcode_str buf;
    mcode_mutex mu;
    mcode_cond cond;
    size_t max_bytes;
    bool merge_stderr;
    bool done;
    int exit_code;
} adb_run_ctx;

static void adb_on_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    adb_run_ctx *c = (adb_run_ctx *)user;
    if (is_stderr && !c->merge_stderr) return;
    mcode_mutex_lock(&c->mu);
    if (c->max_bytes == 0 || c->buf.len < c->max_bytes) {
        size_t take = len;
        if (c->max_bytes > 0 && take > c->max_bytes - c->buf.len) {
            take = c->max_bytes - c->buf.len;
        }
        if (take > 0) mcode_str_append(&c->buf, data, take);
    }
    mcode_mutex_unlock(&c->mu);
}

static void adb_on_exit(int exit_code, bool killed, void *user) {
    (void)killed;
    adb_run_ctx *c = (adb_run_ctx *)user;
    mcode_mutex_lock(&c->mu);
    c->exit_code = exit_code;
    c->done = true;
    mcode_cond_broadcast(&c->cond);
    mcode_mutex_unlock(&c->mu);
}

static bool run_proc_cancellable(mcode_android_mgr *mgr, bool is_capture_slot,
                                 const char *const *argv, bool merge_stderr,
                                 size_t max_bytes, int timeout_ms,
                                 int *out_exit, char **out_buf, size_t *out_len) {
    if (out_exit) *out_exit = -1;
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;

    mcode_mutex_lock(&mgr->mu);
    bool quitting = mgr->shutdown;
    mcode_mutex_unlock(&mgr->mu);
    if (quitting) return false;

    adb_run_ctx ctx;
    mcode_str_init(&ctx.buf);
    mcode_mutex_init(&ctx.mu);
    mcode_cond_init(&ctx.cond);
    ctx.max_bytes = max_bytes;
    ctx.merge_stderr = merge_stderr;
    ctx.done = false;
    ctx.exit_code = -1;

    mcode_proc *proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .merge_stderr = merge_stderr,
        .on_bytes = adb_on_bytes,
        .on_exit = adb_on_exit,
        .user = &ctx,
    });
    if (!proc) {
        mcode_cond_destroy(&ctx.cond);
        mcode_mutex_destroy(&ctx.mu);
        mcode_str_free(&ctx.buf);
        return false;
    }

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown) {
        mcode_mutex_unlock(&mgr->mu);
        mcode_proc_kill(proc);
        mcode_proc_destroy_timeout(proc, 0);
        mcode_cond_destroy(&ctx.cond);
        mcode_mutex_destroy(&ctx.mu);
        mcode_str_free(&ctx.buf);
        return false;
    }
    if (is_capture_slot) mgr->active_capture_proc = proc;
    else mgr->active_input_proc = proc;
    mcode_mutex_unlock(&mgr->mu);

    bool timed_out = false;
    double deadline = mcode_now_mono() + (double)timeout_ms * 1e-3;
    mcode_mutex_lock(&ctx.mu);
    while (!ctx.done) {
        double rem = deadline - mcode_now_mono();
        if (rem <= 0.0) {
            timed_out = true;
            break;
        }
        int wms = (int)(rem * 1000.0);
        if (wms > 150) wms = 150;
        if (wms < 1) wms = 1;
        (void)mcode_cond_timedwait_ms(&ctx.cond, &ctx.mu, wms);
    }
    mcode_mutex_unlock(&ctx.mu);

    if (timed_out) mcode_proc_kill(proc);

    mcode_mutex_lock(&mgr->mu);
    if (is_capture_slot && mgr->active_capture_proc == proc) mgr->active_capture_proc = NULL;
    if (!is_capture_slot && mgr->active_input_proc == proc) mgr->active_input_proc = NULL;
    mcode_mutex_unlock(&mgr->mu);

    mcode_proc_destroy_timeout(proc, 0);
    mcode_cond_destroy(&ctx.cond);
    mcode_mutex_destroy(&ctx.mu);

    if (out_exit) *out_exit = timed_out ? -1 : ctx.exit_code;
    if (out_buf) {
        *out_buf = ctx.buf.data ? ctx.buf.data : strdup("");
        ctx.buf.data = NULL;
    } else {
        mcode_str_free(&ctx.buf);
    }
    if (out_len) *out_len = ctx.buf.len;
    return !timed_out;
}

static void wake_ui(mcode_android_mgr *mgr) {
    void *win = NULL;
    const char *backend = NULL;
    mcode_mutex_lock(&mgr->mu);
    win = mgr->wake_win;
    backend = mgr->wake_backend;
    mcode_mutex_unlock(&mgr->mu);
    if (win && backend) {
        (void)app_window_wake_event_loop(win, backend);
    }
}

static void query_emulator_avd_name(mcode_android_mgr *mgr, const char *adb_path,
                                    const char *serial, char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!adb_path || !adb_path[0] || !serial || !serial[0]) return;
    const char *argv[] = { adb_path, "-s", serial, "emu", "avd", "name", NULL };
    int ec = -1;
    char *buf = NULL;
    size_t len = 0;
    if (run_proc_cancellable(mgr, true, argv, false, 4096, 1500, &ec, &buf, &len) &&
        ec == 0 && buf && len > 0) {
        const char *p = buf;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        size_t w = 0;
        while (p[w] && p[w] != '\r' && p[w] != '\n' && w + 1 < cap) {
            out[w] = p[w];
            ++w;
        }
        while (w > 0 && (out[w - 1] == ' ' || out[w - 1] == '\t')) --w;
        out[w] = '\0';
        if (strcmp(out, "OK") == 0) out[0] = '\0';
    }
    free(buf);
}

static void refresh_devices_and_avds(mcode_android_mgr *mgr) {
    char adb_path[1024] = "";
    char emu_path[1024] = "";
    bool has_adb = mcode_android_resolve_tools(adb_path, sizeof adb_path,
                                               emu_path, sizeof emu_path);
    bool has_emu = (emu_path[0] != '\0');

    mcode_android_device devs[MCODE_ANDROID_MAX_DEVICES];
    int dev_count = 0;
    mcode_android_avd avds[MCODE_ANDROID_MAX_AVDS];
    int avd_count = 0;
    char err_buf[MCODE_ANDROID_ERR_MAX] = "";

    if (has_adb) {
        const char *argv[] = { adb_path, "devices", "-l", NULL };
        int ec = -1;
        char *buf = NULL;
        size_t len = 0;
        if (run_proc_cancellable(mgr, true, argv, true, 64 * 1024,
                                 ANDROID_ADB_TIMEOUT_MS, &ec, &buf, &len) &&
            ec == 0 && buf) {
            dev_count = mcode_android_parse_devices(buf, devs, MCODE_ANDROID_MAX_DEVICES);
        } else if (buf && buf[0]) {
            const char *s = buf;
            while (*s == '\r' || *s == '\n' || *s == ' ') ++s;
            snprintf(err_buf, sizeof err_buf, "adb failed: %.180s", s);
            char *nl = strpbrk(err_buf, "\r\n");
            if (nl) *nl = '\0';
        }
        free(buf);

        for (int i = 0; i < dev_count; ++i) {
            if (devs[i].is_emulator && devs[i].state == MCODE_ANDROID_DEV_ONLINE) {
                char avd[MCODE_ANDROID_NAME_MAX] = "";
                query_emulator_avd_name(mgr, adb_path, devs[i].serial, avd, sizeof avd);
                if (avd[0]) {
                    snprintf(devs[i].avd_name, sizeof devs[i].avd_name, "%s", avd);
                    copy_friendly_name(avd, devs[i].model, sizeof devs[i].model);
                }
            }
        }
    }

    if (has_emu) {
        const char *argv[] = { emu_path, "-list-avds", NULL };
        int ec = -1;
        char *buf = NULL;
        size_t len = 0;
        if (run_proc_cancellable(mgr, true, argv, false, 64 * 1024,
                                 ANDROID_ADB_TIMEOUT_MS, &ec, &buf, &len) &&
            ec == 0 && buf) {
            avd_count = mcode_android_parse_avds(buf, avds, MCODE_ANDROID_MAX_AVDS);
        }
        free(buf);
    }

    mcode_mutex_lock(&mgr->mu);
    mgr->has_adb = has_adb;
    mgr->has_emulator = has_emu;
    snprintf(mgr->adb_path, sizeof mgr->adb_path, "%s", adb_path);
    snprintf(mgr->emulator_path, sizeof mgr->emulator_path, "%s", emu_path);
    memcpy(mgr->devices, devs, (size_t)dev_count * sizeof devs[0]);
    mgr->device_count = dev_count;
    memcpy(mgr->avds, avds, (size_t)avd_count * sizeof avds[0]);
    mgr->avd_count = avd_count;
    mgr->refreshing = false;
    mgr->last_discover_at = mcode_now_mono();
    if (err_buf[0] && !mgr->error[0]) {
        snprintf(mgr->error, sizeof mgr->error, "%s", err_buf);
    }

    /* Reap any finished launched-emulator slots */
    for (int i = 0; i < ANDROID_MAX_LAUNCHED_EMUS; ++i) {
        launched_emu_slot *slot = mgr->launched[i];
        if (!slot || !slot->exited) continue;
        bool was_launching = mgr->launching && strcmp(mgr->launching_avd, slot->avd_name) == 0;
        if (was_launching && slot->exit_code != 0) {
            mgr->launching = false;
            if (slot->last_err[0]) {
                snprintf(mgr->error, sizeof mgr->error, "%s", slot->last_err);
            } else {
                snprintf(mgr->error, sizeof mgr->error,
                         "Emulator \"%s\" exited with code %d.", slot->avd_name, slot->exit_code);
            }
        }
        mcode_proc *old_p = slot->proc;
        mgr->launched[i] = NULL;
        mcode_mutex_unlock(&mgr->mu);
        if (old_p) mcode_proc_destroy_timeout(old_p, 0);
        free(slot);
        mcode_mutex_lock(&mgr->mu);
    }

    /* Auto-match a newly booted emulator if we launched an AVD */
    if (mgr->launching) {
        for (int i = 0; i < mgr->device_count; ++i) {
            const mcode_android_device *d = &mgr->devices[i];
            if (!d->is_emulator || d->state != MCODE_ANDROID_DEV_ONLINE) continue;
            if ((d->avd_name[0] && strcmp(d->avd_name, mgr->launching_avd) == 0) ||
                (!d->avd_name[0] && !mgr->selected_serial[0])) {
                snprintf(mgr->selected_serial, sizeof mgr->selected_serial, "%s", d->serial);
                mgr->launching = false;
                mgr->launching_avd[0] = '\0';
                mgr->device_switched = true;
                break;
            }
        }
        if (mgr->launching && (mcode_now_mono() - mgr->launch_started_at) > 90.0) {
            mgr->launching = false;
            snprintf(mgr->error, sizeof mgr->error,
                     "Timed out waiting for AVD \"%s\" to connect via ADB.", mgr->launching_avd);
            mgr->launching_avd[0] = '\0';
        }
    }

    /* Validate current selection or auto-pick the first online device */
    int sel_idx = -1;
    if (mgr->selected_serial[0]) {
        for (int i = 0; i < mgr->device_count; ++i) {
            if (strcmp(mgr->devices[i].serial, mgr->selected_serial) == 0) {
                sel_idx = i;
                break;
            }
        }
        if (sel_idx < 0) {
            mgr->selected_serial[0] = '\0';
            mgr->connected = false;
            free(mgr->frame_rgba);
            mgr->frame_rgba = NULL;
            mgr->frame_w = mgr->frame_h = 0;
            mgr->device_w = mgr->device_h = 0;
            mgr->frame_hash = 0;
            mgr->frame_gen++;
        }
    }
    if (!mgr->selected_serial[0] && mgr->device_count > 0) {
        int pick = -1;
        for (int i = 0; i < mgr->device_count; ++i) {
            if (mgr->devices[i].state == MCODE_ANDROID_DEV_ONLINE && mgr->devices[i].is_emulator) {
                pick = i;
                break;
            }
        }
        if (pick < 0) {
            for (int i = 0; i < mgr->device_count; ++i) {
                if (mgr->devices[i].state == MCODE_ANDROID_DEV_ONLINE) {
                    pick = i;
                    break;
                }
            }
        }
        if (pick < 0) pick = 0;
        snprintf(mgr->selected_serial, sizeof mgr->selected_serial, "%s", mgr->devices[pick].serial);
        sel_idx = pick;
        mgr->device_switched = true;
    }
    mgr->connected = (sel_idx >= 0 && mgr->devices[sel_idx].state == MCODE_ANDROID_DEV_ONLINE);

    /* Resolve native EmulatorController gRPC endpoint & display corner radii for the selected device */
    char sel_serial_copy[MCODE_ANDROID_SERIAL_MAX] = "";
    char sel_avd_copy[MCODE_ANDROID_NAME_MAX] = "";
    bool sel_is_emu = false;
    bool sel_online = (sel_idx >= 0 && mgr->connected);
    bool need_corner_query = sel_online &&
                             strcmp(mgr->corner_queried_serial, mgr->selected_serial) != 0;
    int launched_port = 0;
    if (sel_online) {
        snprintf(sel_serial_copy, sizeof sel_serial_copy, "%s", mgr->devices[sel_idx].serial);
        if (mgr->devices[sel_idx].is_emulator) {
            sel_is_emu = true;
            snprintf(sel_avd_copy, sizeof sel_avd_copy, "%s", mgr->devices[sel_idx].avd_name);
            for (int i = 0; i < ANDROID_MAX_LAUNCHED_EMUS; ++i) {
                if (mgr->launched[i] && !mgr->launched[i]->exited && mgr->launched[i]->grpc_port > 0 &&
                    sel_avd_copy[0] && strcmp(mgr->launched[i]->avd_name, sel_avd_copy) == 0) {
                    launched_port = mgr->launched[i]->grpc_port;
                    break;
                }
            }
        }
    }
    mcode_mutex_unlock(&mgr->mu);

    mcode_android_grpc_endpoint ep;
    memset(&ep, 0, sizeof ep);
    bool found_ep = sel_is_emu && mcode_android_grpc_find_endpoint(sel_serial_copy, &ep);
    if (!found_ep && sel_is_emu && launched_port > 0) {
        ep.port = launched_port;
        found_ep = true;
    }

    bool corners_resolved = false;
    int queried_corners[4] = { 0, 0, 0, 0 };
    if (need_corner_query && has_adb && sel_serial_copy[0]) {
        const char *argv[] = { adb_path, "-s", sel_serial_copy, "shell", "dumpsys", "display", NULL };
        int ec = -1;
        char *buf = NULL;
        size_t len = 0;
        if (run_proc_cancellable(mgr, true, argv, false, 256 * 1024, 2000, &ec, &buf, &len) &&
            ec == 0 && buf && len > 0) {
            if (mcode_android_parse_rounded_corners(buf, queried_corners)) {
                corners_resolved = true;
            } else if (strstr(buf, "DisplayDeviceInfo{") != NULL ||
                       strstr(buf, "DisplayInfo{") != NULL) {
                /* Device booted and has no RoundedCorners (square or API <= 30): fall back to skin */
                if (found_ep && ep.skin_corner_radius > 0) {
                    queried_corners[0] = queried_corners[1] =
                    queried_corners[2] = queried_corners[3] = ep.skin_corner_radius;
                }
                corners_resolved = true;
            }
        }
        free(buf);
    }

    mcode_mutex_lock(&mgr->mu);
    if (sel_online && strcmp(mgr->selected_serial, sel_serial_copy) == 0) {
        if (corners_resolved) {
            memcpy(mgr->corner_radii, queried_corners, sizeof mgr->corner_radii);
            snprintf(mgr->corner_queried_serial, sizeof mgr->corner_queried_serial,
                     "%s", sel_serial_copy);
        } else if (found_ep && ep.skin_corner_radius > 0 &&
                   mgr->corner_radii[0] == 0 && mgr->corner_radii[1] == 0 &&
                   mgr->corner_radii[2] == 0 && mgr->corner_radii[3] == 0) {
            /* Use skin corner_radius immediately while waiting for dumpsys display */
            mgr->corner_radii[0] = mgr->corner_radii[1] =
            mgr->corner_radii[2] = mgr->corner_radii[3] = ep.skin_corner_radius;
        }
    } else if (!sel_online) {
        memset(mgr->corner_radii, 0, sizeof mgr->corner_radii);
        mgr->corner_queried_serial[0] = '\0';
    }
    if (sel_is_emu && found_ep && strcmp(mgr->selected_serial, sel_serial_copy) == 0) {
        bool ep_changed = (mgr->grpc_port != ep.port || strcmp(mgr->grpc_token, ep.token) != 0);
        mgr->grpc_port = ep.port;
        snprintf(mgr->grpc_token, sizeof mgr->grpc_token, "%s", ep.token);
        mgr->grpc_lcd_w = ep.lcd_width;
        mgr->grpc_lcd_h = ep.lcd_height;
        if (ep_changed) {
            if (mgr->active_grpc_input) mcode_android_grpc_abort(mgr->active_grpc_input);
            mcode_cond_broadcast(&mgr->input_cond);
        }
    } else if (!sel_is_emu || !mgr->connected) {
        mgr->grpc_port = 0;
        mgr->grpc_token[0] = '\0';
        mgr->grpc_lcd_w = 0;
        mgr->grpc_lcd_h = 0;
        mgr->using_grpc = false;
        if (mgr->active_grpc_input) mcode_android_grpc_abort(mgr->active_grpc_input);
    }
    mcode_mutex_unlock(&mgr->mu);

    wake_ui(mgr);
}

/* ---- Background Threads ---- */

static void compute_grpc_stream_size(int hint_w, int hint_h, int *out_w, int *out_h) {
    int rw = hint_w > 0 ? hint_w : 540;
    int rh = hint_h > 0 ? hint_h : 1200;
    if (rw < 360) rw = 360;
    if (rw > 720) rw = 720;
    if (rh < 640) rh = 640;
    if (rh > 1440) rh = 1440;
    *out_w = rw;
    *out_h = rh;
}

static bool run_grpc_screenshot_loop(mcode_android_mgr *mgr, const char *serial,
                                     int grpc_port, const char *grpc_token,
                                     int lcd_w, int lcd_h) {
    mcode_android_grpc_conn *conn = mcode_android_grpc_connect(grpc_port, grpc_token, 1200);
    if (!conn) return false;

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || !mgr->active || mgr->paused ||
        strcmp(mgr->selected_serial, serial) != 0) {
        mcode_mutex_unlock(&mgr->mu);
        mcode_android_grpc_close(conn);
        return true;
    }
    mgr->active_grpc_stream = conn;
    int hint_w = mgr->viewport_hint_w;
    int hint_h = mgr->viewport_hint_h;
    mcode_mutex_unlock(&mgr->mu);

    int nat_w = lcd_w;
    int nat_h = lcd_h;
    int dw = 0, dh = 0;
    if (mcode_android_grpc_get_display_size(conn, &dw, &dh) && dw > 0 && dh > 0) {
        nat_w = dw;
        nat_h = dh;
    }

    int req_w = 0, req_h = 0;
    compute_grpc_stream_size(hint_w, hint_h, &req_w, &req_h);
    if (!mcode_android_grpc_start_screenshot_stream(conn, req_w, req_h)) {
        mcode_mutex_lock(&mgr->mu);
        if (mgr->active_grpc_stream == conn) mgr->active_grpc_stream = NULL;
        mgr->using_grpc = false;
        mcode_mutex_unlock(&mgr->mu);
        mcode_android_grpc_close(conn);
        return false;
    }

    mcode_mutex_lock(&mgr->mu);
    mgr->using_grpc = true;
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);

    bool received_any = false;
    for (;;) {
        mcode_mutex_lock(&mgr->mu);
        bool stop = mgr->shutdown || !mgr->active || mgr->paused ||
                    mgr->device_switched || strcmp(mgr->selected_serial, serial) != 0;
        int cur_hw = mgr->viewport_hint_w;
        int cur_hh = mgr->viewport_hint_h;
        mcode_mutex_unlock(&mgr->mu);
        if (stop) break;

        /* Re-open stream cleanly if the user significantly resized the sidebar */
        int want_w = 0, want_h = 0;
        compute_grpc_stream_size(cur_hw, cur_hh, &want_w, &want_h);
        if (abs(want_w - req_w) >= 120 || abs(want_h - req_h) >= 220) {
            break;
        }

        mcode_android_grpc_frame frm;
        memset(&frm, 0, sizeof frm);
        int rr = mcode_android_grpc_read_screenshot(conn, 250, &frm);
        if (rr < 0) break;
        if (rr == 0 || !frm.rgba || frm.width <= 0 || frm.height <= 0) {
            free(frm.rgba);
            continue;
        }

        received_any = true;
        double t_now = mcode_now_mono();
        int eff_dw = nat_w > 0 ? nat_w : frm.width;
        int eff_dh = nat_h > 0 ? nat_h : frm.height;

        mcode_mutex_lock(&mgr->mu);
        if (strcmp(mgr->selected_serial, serial) == 0) {
            free(mgr->frame_rgba);
            mgr->frame_rgba = frm.rgba;
            frm.rgba = NULL;
            mgr->frame_w = frm.width;
            mgr->frame_h = frm.height;
            mgr->device_w = eff_dw;
            mgr->device_h = eff_dh;
            mgr->screen_rotation = frm.rotation;
            mgr->frame_hash = 0;
            mgr->frame_gen++;
            if (mgr->last_frame_at > 0.0) {
                double dt = t_now - mgr->last_frame_at;
                if (dt > 0.002 && dt < 2.0) {
                    float inst = (float)(1.0 / dt);
                    mgr->fps = mgr->fps > 0.1f ? (mgr->fps * 0.75f + inst * 0.25f) : inst;
                }
            }
            mgr->last_frame_at = t_now;
        }
        mcode_mutex_unlock(&mgr->mu);
        free(frm.rgba);
        wake_ui(mgr);
    }

    mcode_mutex_lock(&mgr->mu);
    if (mgr->active_grpc_stream == conn) mgr->active_grpc_stream = NULL;
    mgr->using_grpc = false;
    mcode_mutex_unlock(&mgr->mu);
    mcode_android_grpc_close(conn);
    return received_any;
}

static void *capture_thread_main(void *arg) {
    mcode_android_mgr *mgr = (mcode_android_mgr *)arg;
    int static_streak = 0;

    for (;;) {
        mcode_mutex_lock(&mgr->mu);
        while (!mgr->shutdown && !mgr->active && !mgr->refresh_requested) {
            (void)mcode_cond_timedwait_ms(&mgr->cond, &mgr->mu, 500);
        }
        if (mgr->shutdown) {
            mcode_mutex_unlock(&mgr->mu);
            break;
        }

        double now = mcode_now_mono();
        double discover_interval = mgr->launching ? 1.0 : (mgr->connected ? 4.0 : 2.5);
        bool need_discover = mgr->refresh_requested ||
                             mgr->last_discover_at <= 0.0 ||
                             (now - mgr->last_discover_at) >= discover_interval;
        if (need_discover) {
            mgr->refresh_requested = false;
            mgr->refreshing = true;
        }

        bool can_capture = mgr->active && !mgr->paused && mgr->has_adb && mgr->connected &&
                           mgr->selected_serial[0] != '\0';
        char adb_path[1024] = "";
        char serial[MCODE_ANDROID_SERIAL_MAX] = "";
        int grpc_port = 0;
        char grpc_token[256] = "";
        int lcd_w = 0, lcd_h = 0;
        if (can_capture) {
            snprintf(adb_path, sizeof adb_path, "%s", mgr->adb_path);
            snprintf(serial, sizeof serial, "%s", mgr->selected_serial);
            grpc_port = mgr->grpc_port;
            snprintf(grpc_token, sizeof grpc_token, "%s", mgr->grpc_token);
            lcd_w = mgr->grpc_lcd_w;
            lcd_h = mgr->grpc_lcd_h;
        }
        if (mgr->device_switched) {
            mgr->device_switched = false;
            static_streak = 0;
        }
        mcode_mutex_unlock(&mgr->mu);

        if (need_discover) {
            refresh_devices_and_avds(mgr);
            /* Re-evaluate capture eligibility immediately after discovery */
            mcode_mutex_lock(&mgr->mu);
            can_capture = !mgr->shutdown && mgr->active && !mgr->paused &&
                          mgr->has_adb && mgr->connected && mgr->selected_serial[0] != '\0';
            if (can_capture) {
                snprintf(adb_path, sizeof adb_path, "%s", mgr->adb_path);
                snprintf(serial, sizeof serial, "%s", mgr->selected_serial);
                grpc_port = mgr->grpc_port;
                snprintf(grpc_token, sizeof grpc_token, "%s", mgr->grpc_token);
                lcd_w = mgr->grpc_lcd_w;
                lcd_h = mgr->grpc_lcd_h;
            }
            mcode_mutex_unlock(&mgr->mu);
        }

        /* Fast direct path: EmulatorController gRPC streamScreenshot (up to 60 FPS) */
        if (can_capture && grpc_port > 0) {
            bool ok = run_grpc_screenshot_loop(mgr, serial, grpc_port, grpc_token, lcd_w, lcd_h);
            mcode_mutex_lock(&mgr->mu);
            bool still_want = !mgr->shutdown && mgr->active && !mgr->paused;
            if (!ok && still_want) {
                /* Re-check discovery on next iteration in case emulator restarted or exited */
                mgr->refresh_requested = true;
            }
            if (still_want && !mgr->device_switched) {
                (void)mcode_cond_timedwait_ms(&mgr->cond, &mgr->mu, ok ? 60 : 300);
            }
            mcode_mutex_unlock(&mgr->mu);
            continue;
        }

        int sleep_ms = 200;
        if (can_capture) {
            const char *argv[] = { adb_path, "-s", serial, "exec-out", "screencap", NULL };
            int ec = -1;
            char *raw = NULL;
            size_t raw_len = 0;
            bool ran = run_proc_cancellable(mgr, true, argv, false,
                                            ANDROID_SCREENCAP_MAX_BYTES,
                                            ANDROID_SCREENCAP_TIMEOUT_MS,
                                            &ec, &raw, &raw_len);
            bool got_valid = false;
            bool changed = false;
            if (ran && ec == 0 && raw && raw_len >= 16) {
                unsigned char *rgba = NULL;
                int fw = 0, fh = 0, dw = 0, dh = 0;
                if (mcode_android_decode_screencap((const unsigned char *)raw, raw_len,
                                                   &rgba, &fw, &fh, &dw, &dh)) {
                    got_valid = true;
                    uint64_t h = hash_rgba_frame(rgba, fw, fh);
                    double t_now = mcode_now_mono();

                    mcode_mutex_lock(&mgr->mu);
                    bool still_same = (strcmp(mgr->selected_serial, serial) == 0);
                    if (still_same) {
                        bool same_pixels = (mgr->frame_rgba != NULL &&
                                            mgr->frame_w == fw && mgr->frame_h == fh &&
                                            mgr->device_w == dw && mgr->device_h == dh &&
                                            mgr->frame_hash == h &&
                                            memcmp(mgr->frame_rgba, rgba,
                                                   (size_t)fw * (size_t)fh * 4u) == 0);
                        if (!same_pixels) {
                            free(mgr->frame_rgba);
                            mgr->frame_rgba = rgba;
                            rgba = NULL;
                            mgr->frame_w = fw;
                            mgr->frame_h = fh;
                            mgr->device_w = dw;
                            mgr->device_h = dh;
                            mgr->screen_rotation = 0;
                            mgr->frame_hash = h;
                            mgr->frame_gen++;
                            if (mgr->last_frame_at > 0.0) {
                                double dt = t_now - mgr->last_frame_at;
                                if (dt > 0.005 && dt < 2.0) {
                                    float inst = (float)(1.0 / dt);
                                    mgr->fps = mgr->fps > 0.1f ? (mgr->fps * 0.7f + inst * 0.3f) : inst;
                                }
                            }
                            mgr->last_frame_at = t_now;
                            changed = true;
                        }
                    }
                    mcode_mutex_unlock(&mgr->mu);
                    free(rgba);
                }
            }
            free(raw);

            if (changed) {
                static_streak = 0;
                wake_ui(mgr);
                sleep_ms = 16;
            } else if (got_valid) {
                static_streak++;
                mcode_mutex_lock(&mgr->mu);
                bool boosted = mcode_now_mono() < mgr->boost_until;
                mcode_mutex_unlock(&mgr->mu);
                if (boosted) sleep_ms = 30;
                else if (static_streak < 6) sleep_ms = 90;
                else if (static_streak < 20) sleep_ms = 200;
                else sleep_ms = 350;
            } else {
                /* Device may still be booting or disconnected; trigger re-discovery soon */
                sleep_ms = 500;
                mcode_mutex_lock(&mgr->mu);
                if (mcode_now_mono() - mgr->last_discover_at >= 1.5) {
                    mgr->refresh_requested = true;
                }
                mcode_mutex_unlock(&mgr->mu);
            }
        } else {
            mcode_mutex_lock(&mgr->mu);
            sleep_ms = mgr->launching ? 400 : 500;
            mcode_mutex_unlock(&mgr->mu);
        }

        mcode_mutex_lock(&mgr->mu);
        if (!mgr->shutdown && !mgr->refresh_requested && !mgr->device_switched) {
            (void)mcode_cond_timedwait_ms(&mgr->cond, &mgr->mu, sleep_ms);
        }
        mcode_mutex_unlock(&mgr->mu);
    }
    return NULL;
}

static const char *keycode_to_w3c_key(int keycode) {
    switch (keycode) {
        case 4:   return "GoBack";
        case 3:   return "GoHome";
        case 187: return "AppSwitch";
        case 26:  return "Power";
        case 66:  return "Enter";
        case 67:  return "Backspace";
        case 112: return "Delete";
        case 61:  return "Tab";
        case 19:  return "ArrowUp";
        case 20:  return "ArrowDown";
        case 21:  return "ArrowLeft";
        case 22:  return "ArrowRight";
        default:  return NULL;
    }
}

static mcode_android_grpc_conn *ensure_grpc_input_conn(mcode_android_mgr *mgr,
                                                       mcode_android_grpc_conn *cur,
                                                       int *cur_port, char *cur_token,
                                                       int want_port, const char *want_token) {
    if (cur && (*cur_port != want_port || strcmp(cur_token, want_token) != 0)) {
        mcode_mutex_lock(&mgr->mu);
        if (mgr->active_grpc_input == cur) mgr->active_grpc_input = NULL;
        mcode_mutex_unlock(&mgr->mu);
        mcode_android_grpc_close(cur);
        cur = NULL;
        *cur_port = 0;
        cur_token[0] = '\0';
    }
    if (!cur && want_port > 0) {
        cur = mcode_android_grpc_connect(want_port, want_token, 1000);
        if (cur && !mcode_android_grpc_start_input_stream(cur)) {
            mcode_android_grpc_close(cur);
            cur = NULL;
        }
        if (cur) {
            *cur_port = want_port;
            snprintf(cur_token, 256, "%s", want_token);
            mcode_mutex_lock(&mgr->mu);
            mgr->active_grpc_input = cur;
            mcode_mutex_unlock(&mgr->mu);
        }
    }
    return cur;
}

static void drop_grpc_input_conn(mcode_android_mgr *mgr, mcode_android_grpc_conn **pcur,
                                 int *cur_port, char *cur_token) {
    if (!*pcur) return;
    mcode_android_grpc_conn *old = *pcur;
    *pcur = NULL;
    *cur_port = 0;
    cur_token[0] = '\0';
    mcode_mutex_lock(&mgr->mu);
    if (mgr->active_grpc_input == old) mgr->active_grpc_input = NULL;
    mcode_mutex_unlock(&mgr->mu);
    mcode_android_grpc_close(old);
}

static void *input_thread_main(void *arg) {
    mcode_android_mgr *mgr = (mcode_android_mgr *)arg;
    mcode_android_grpc_conn *in_conn = NULL;
    int in_port = 0;
    char in_token[256] = "";

    /* Fallback state for ADB-only devices translating touch down..up -> tap/swipe */
    bool adb_touch_active = false;
    int adb_down_x = 0, adb_down_y = 0;
    double adb_down_at = 0.0;

    for (;;) {
        mcode_mutex_lock(&mgr->mu);
        while (!mgr->shutdown && mgr->input_count == 0) {
            (void)mcode_cond_timedwait_ms(&mgr->input_cond, &mgr->mu, 500);
        }
        if (mgr->shutdown) {
            mcode_mutex_unlock(&mgr->mu);
            break;
        }
        android_cmd cmd = mgr->input_q[mgr->input_head];
        mgr->input_head = (mgr->input_head + 1) % ANDROID_INPUT_QUEUE_CAP;
        mgr->input_count--;
        char adb_path[1024];
        snprintf(adb_path, sizeof adb_path, "%s", mgr->adb_path);
        int gport = mgr->grpc_port;
        char gtoken[256];
        snprintf(gtoken, sizeof gtoken, "%s", mgr->grpc_token);
        mcode_mutex_unlock(&mgr->mu);

        if (!cmd.serial[0]) continue;

        /* Fast direct gRPC path (<1ms latency, continuous live multi-touch) */
        if (gport > 0) {
            if (cmd.kind == ANDROID_CMD_ROTATE) {
                float deg = (cmd.arg == 1) ? 90.0f : 0.0f;
                bool ok = mcode_android_grpc_set_rotation(gport, gtoken, deg);
                /* Also update user_rotation via adb if auto-rotate is disabled in Android */
                if (!ok && adb_path[0]) {
                    int ec = -1;
                    const char *a1[] = { adb_path, "-s", cmd.serial, "shell", "settings", "put",
                                         "system", "accelerometer_rotation", "0", NULL };
                    (void)run_proc_cancellable(mgr, false, a1, false, 4096, 2500, &ec, NULL, NULL);
                    char rs[16];
                    snprintf(rs, sizeof rs, "%d", cmd.arg);
                    const char *a2[] = { adb_path, "-s", cmd.serial, "shell", "settings", "put",
                                         "system", "user_rotation", rs, NULL };
                    (void)run_proc_cancellable(mgr, false, a2, false, 4096, 2500, &ec, NULL, NULL);
                }
                continue;
            }
            if (cmd.kind == ANDROID_CMD_STOP_EMU) {
                drop_grpc_input_conn(mgr, &in_conn, &in_port, in_token);
                bool ok = mcode_android_grpc_shutdown_vm(gport, gtoken);
                if (!ok && adb_path[0]) {
                    int ec = -1;
                    const char *argv[] = { adb_path, "-s", cmd.serial, "emu", "kill", NULL };
                    (void)run_proc_cancellable(mgr, false, argv, false, 4096, 4000, &ec, NULL, NULL);
                }
                mcode_mutex_lock(&mgr->mu);
                mgr->refresh_requested = true;
                mcode_cond_broadcast(&mgr->cond);
                mcode_mutex_unlock(&mgr->mu);
                continue;
            }

            bool sent_grpc = false;
            for (int attempt = 0; attempt < 2 && !sent_grpc; ++attempt) {
                in_conn = ensure_grpc_input_conn(mgr, in_conn, &in_port, in_token, gport, gtoken);
                if (!in_conn) break;
                if (cmd.kind == ANDROID_CMD_TOUCH_DOWN || cmd.kind == ANDROID_CMD_TOUCH_MOVE) {
                    sent_grpc = mcode_android_grpc_send_touch(in_conn, cmd.x1, cmd.y1, 0, 1024);
                } else if (cmd.kind == ANDROID_CMD_TOUCH_UP) {
                    sent_grpc = mcode_android_grpc_send_touch(in_conn, cmd.x1, cmd.y1, 0, 0);
                } else if (cmd.kind == ANDROID_CMD_TAP) {
                    sent_grpc = mcode_android_grpc_send_touch(in_conn, cmd.x1, cmd.y1, 0, 1024) &&
                                mcode_android_grpc_send_touch(in_conn, cmd.x1, cmd.y1, 0, 0);
                } else if (cmd.kind == ANDROID_CMD_SWIPE) {
                    sent_grpc = mcode_android_grpc_send_touch(in_conn, cmd.x1, cmd.y1, 0, 1024) &&
                                mcode_android_grpc_send_touch(in_conn, (cmd.x1 + cmd.x2) / 2,
                                                              (cmd.y1 + cmd.y2) / 2, 0, 1024) &&
                                mcode_android_grpc_send_touch(in_conn, cmd.x2, cmd.y2, 0, 1024) &&
                                mcode_android_grpc_send_touch(in_conn, cmd.x2, cmd.y2, 0, 0);
                } else if (cmd.kind == ANDROID_CMD_KEYEVENT) {
                    const char *wk = keycode_to_w3c_key(cmd.arg);
                    if (wk) sent_grpc = mcode_android_grpc_send_key(in_conn, wk);
                    else break; /* fall through to adb for unmapped numeric keycodes */
                } else if (cmd.kind == ANDROID_CMD_TEXT) {
                    sent_grpc = mcode_android_grpc_send_text(in_conn, cmd.text);
                }
                if (!sent_grpc) {
                    drop_grpc_input_conn(mgr, &in_conn, &in_port, in_token);
                }
            }
            if (sent_grpc) continue;
        } else {
            drop_grpc_input_conn(mgr, &in_conn, &in_port, in_token);
        }

        if (!adb_path[0]) continue;

        /* ADB fallback path (physical USB devices / emulators without gRPC) */
        int ec = -1;
        if (cmd.kind == ANDROID_CMD_TOUCH_DOWN) {
            adb_touch_active = true;
            adb_down_x = cmd.x1;
            adb_down_y = cmd.y1;
            adb_down_at = mcode_now_mono();
            continue;
        } else if (cmd.kind == ANDROID_CMD_TOUCH_MOVE) {
            continue;
        } else if (cmd.kind == ANDROID_CMD_TOUCH_UP) {
            if (!adb_touch_active) continue;
            adb_touch_active = false;
            int dx = cmd.x1 - adb_down_x;
            int dy = cmd.y1 - adb_down_y;
            int elapsed_ms = (int)((mcode_now_mono() - adb_down_at) * 1000.0);
            if (dx * dx + dy * dy < 36 * 36 && elapsed_ms < 450) {
                char xs[24], ys[24];
                snprintf(xs, sizeof xs, "%d", adb_down_x);
                snprintf(ys, sizeof ys, "%d", adb_down_y);
                const char *argv[] = { adb_path, "-s", cmd.serial, "shell", "input", "tap", xs, ys, NULL };
                (void)run_proc_cancellable(mgr, false, argv, false, 4096, 3000, &ec, NULL, NULL);
            } else {
                int dur = elapsed_ms < 80 ? 80 : (elapsed_ms > 600 ? 600 : elapsed_ms);
                char x1s[24], y1s[24], x2s[24], y2s[24], durs[24];
                snprintf(x1s, sizeof x1s, "%d", adb_down_x);
                snprintf(y1s, sizeof y1s, "%d", adb_down_y);
                snprintf(x2s, sizeof x2s, "%d", cmd.x1);
                snprintf(y2s, sizeof y2s, "%d", cmd.y1);
                snprintf(durs, sizeof durs, "%d", dur);
                const char *argv[] = { adb_path, "-s", cmd.serial, "shell", "input", "swipe",
                                       x1s, y1s, x2s, y2s, durs, NULL };
                (void)run_proc_cancellable(mgr, false, argv, false, 4096, 3500, &ec, NULL, NULL);
            }
        } else if (cmd.kind == ANDROID_CMD_TAP) {
            char xs[24], ys[24];
            snprintf(xs, sizeof xs, "%d", cmd.x1);
            snprintf(ys, sizeof ys, "%d", cmd.y1);
            const char *argv[] = { adb_path, "-s", cmd.serial, "shell", "input", "tap", xs, ys, NULL };
            (void)run_proc_cancellable(mgr, false, argv, false, 4096, 3000, &ec, NULL, NULL);
        } else if (cmd.kind == ANDROID_CMD_SWIPE) {
            char x1s[24], y1s[24], x2s[24], y2s[24], durs[24];
            snprintf(x1s, sizeof x1s, "%d", cmd.x1);
            snprintf(y1s, sizeof y1s, "%d", cmd.y1);
            snprintf(x2s, sizeof x2s, "%d", cmd.x2);
            snprintf(y2s, sizeof y2s, "%d", cmd.y2);
            snprintf(durs, sizeof durs, "%d", cmd.arg);
            const char *argv[] = { adb_path, "-s", cmd.serial, "shell", "input", "swipe",
                                   x1s, y1s, x2s, y2s, durs, NULL };
            (void)run_proc_cancellable(mgr, false, argv, false, 4096, 3500, &ec, NULL, NULL);
        } else if (cmd.kind == ANDROID_CMD_KEYEVENT) {
            char ks[24];
            snprintf(ks, sizeof ks, "%d", cmd.arg);
            const char *argv[] = { adb_path, "-s", cmd.serial, "shell", "input", "keyevent", ks, NULL };
            (void)run_proc_cancellable(mgr, false, argv, false, 4096, 3000, &ec, NULL, NULL);
        } else if (cmd.kind == ANDROID_CMD_TEXT) {
            char esc[512];
            if (mcode_android_escape_input_text(cmd.text, esc, sizeof esc)) {
                const char *argv[] = { adb_path, "-s", cmd.serial, "shell", "input", "text", esc, NULL };
                (void)run_proc_cancellable(mgr, false, argv, false, 4096, 3000, &ec, NULL, NULL);
            }
        } else if (cmd.kind == ANDROID_CMD_ROTATE) {
            const char *a1[] = { adb_path, "-s", cmd.serial, "shell", "settings", "put",
                                 "system", "accelerometer_rotation", "0", NULL };
            (void)run_proc_cancellable(mgr, false, a1, false, 4096, 2500, &ec, NULL, NULL);
            char rs[16];
            snprintf(rs, sizeof rs, "%d", cmd.arg);
            const char *a2[] = { adb_path, "-s", cmd.serial, "shell", "settings", "put",
                                 "system", "user_rotation", rs, NULL };
            (void)run_proc_cancellable(mgr, false, a2, false, 4096, 2500, &ec, NULL, NULL);
        } else if (cmd.kind == ANDROID_CMD_STOP_EMU) {
            const char *argv[] = { adb_path, "-s", cmd.serial, "emu", "kill", NULL };
            (void)run_proc_cancellable(mgr, false, argv, false, 4096, 4000, &ec, NULL, NULL);
            mcode_mutex_lock(&mgr->mu);
            mgr->refresh_requested = true;
            mcode_cond_broadcast(&mgr->cond);
            mcode_mutex_unlock(&mgr->mu);
            continue;
        }

        /* Wake capture thread immediately after user action so frame refreshes fast */
        mcode_mutex_lock(&mgr->mu);
        mgr->boost_until = mcode_now_mono() + 2.5;
        mcode_cond_broadcast(&mgr->cond);
        mcode_mutex_unlock(&mgr->mu);
    }

    drop_grpc_input_conn(mgr, &in_conn, &in_port, in_token);
    return NULL;
}

static void launched_emu_on_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    (void)is_stderr;
    launched_emu_slot *slot = (launched_emu_slot *)user;
    if (!slot || !slot->mgr || !data || len == 0) return;
    /* Remember last meaningful ERROR/FATAL line if launch fails */
    const char *p = data;
    const char *end = data + len;
    while (p < end) {
        const char *nl = p;
        while (nl < end && *nl != '\n' && *nl != '\r') ++nl;
        size_t llen = (size_t)(nl - p);
        if (llen > 0) {
            char line[MCODE_ANDROID_ERR_MAX];
            size_t take = llen < sizeof(line) - 1 ? llen : sizeof(line) - 1;
            memcpy(line, p, take);
            line[take] = '\0';
            if (strstr(line, "ERROR") != NULL || strstr(line, "FATAL") != NULL ||
                strstr(line, "PANIC") != NULL || strstr(line, "cannot") != NULL ||
                strstr(line, "failed") != NULL) {
                mcode_mutex_lock(&slot->mgr->mu);
                snprintf(slot->last_err, sizeof slot->last_err, "%s", line);
                mcode_mutex_unlock(&slot->mgr->mu);
            }
        }
        p = nl;
        while (p < end && (*p == '\r' || *p == '\n')) ++p;
    }
}

static void launched_emu_on_exit(int exit_code, bool killed, void *user) {
    (void)killed;
    launched_emu_slot *slot = (launched_emu_slot *)user;
    if (!slot || !slot->mgr) return;
    mcode_mutex_lock(&slot->mgr->mu);
    slot->exit_code = exit_code;
    slot->exited = true;
    slot->mgr->refresh_requested = true;
    mcode_cond_broadcast(&slot->mgr->cond);
    mcode_mutex_unlock(&slot->mgr->mu);
}

/* ---- Public API ---- */

mcode_android_mgr *mcode_android_create(void) {
    mcode_android_mgr *mgr = (mcode_android_mgr *)calloc(1, sizeof *mgr);
    if (!mgr) return NULL;
    mcode_mutex_init(&mgr->mu);
    mcode_cond_init(&mgr->cond);
    mcode_cond_init(&mgr->input_cond);
    if (mcode_thread_create(&mgr->capture_thread, capture_thread_main, mgr)) {
        mgr->capture_started = true;
    }
    if (mcode_thread_create(&mgr->input_thread, input_thread_main, mgr)) {
        mgr->input_started = true;
    }
    return mgr;
}

void mcode_android_set_wakeup(mcode_android_mgr *mgr, void *native_win, const char *backend) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->wake_win = native_win;
    mgr->wake_backend = backend;
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_begin_shutdown(mcode_android_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->shutdown = true;
    mgr->active = false;
    /* Kill in-flight subprocesses & abort gRPC sockets while holding mgr->mu so
     * worker threads cannot destroy them out from under us. */
    if (mgr->active_capture_proc) mcode_proc_kill(mgr->active_capture_proc);
    if (mgr->active_input_proc) mcode_proc_kill(mgr->active_input_proc);
    if (mgr->active_grpc_stream) mcode_android_grpc_abort(mgr->active_grpc_stream);
    if (mgr->active_grpc_input) mcode_android_grpc_abort(mgr->active_grpc_input);
    for (int i = 0; i < ANDROID_MAX_LAUNCHED_EMUS; ++i) {
        if (mgr->launched[i] && mgr->launched[i]->proc) {
            mcode_proc_stop(mgr->launched[i]->proc);
        }
    }
    mcode_cond_broadcast(&mgr->cond);
    mcode_cond_broadcast(&mgr->input_cond);
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_destroy(mcode_android_mgr *mgr) {
    if (!mgr) return;
    mcode_android_begin_shutdown(mgr);
    if (mgr->capture_started) {
        mcode_thread_join(mgr->capture_thread);
        mgr->capture_started = false;
    }
    if (mgr->input_started) {
        mcode_thread_join(mgr->input_thread);
        mgr->input_started = false;
    }
    for (int i = 0; i < ANDROID_MAX_LAUNCHED_EMUS; ++i) {
        launched_emu_slot *slot = mgr->launched[i];
        if (!slot) continue;
        mgr->launched[i] = NULL;
        if (slot->proc) mcode_proc_destroy_timeout(slot->proc, 1200);
        free(slot);
    }
    free(mgr->frame_rgba);
    mcode_cond_destroy(&mgr->input_cond);
    mcode_cond_destroy(&mgr->cond);
    mcode_mutex_destroy(&mgr->mu);
    free(mgr);
}

void mcode_android_set_active(mcode_android_mgr *mgr, bool active) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    bool changed = (mgr->active != active);
    mgr->active = active;
    if (!active && changed && mgr->active_grpc_stream) {
        mcode_android_grpc_abort(mgr->active_grpc_stream);
    }
    if (active && changed) {
        if (mgr->last_discover_at <= 0.0 || (mcode_now_mono() - mgr->last_discover_at) >= 1.0) {
            mgr->refresh_requested = true;
        }
        mgr->boost_until = mcode_now_mono() + 2.0;
        mcode_cond_broadcast(&mgr->cond);
    }
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_set_paused(mcode_android_mgr *mgr, bool paused) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->paused = paused;
    if (paused && mgr->active_grpc_stream) {
        mcode_android_grpc_abort(mgr->active_grpc_stream);
    }
    if (!paused) {
        mgr->boost_until = mcode_now_mono() + 1.5;
        mcode_cond_broadcast(&mgr->cond);
    }
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_set_viewport_hint(mcode_android_mgr *mgr, int px_w, int px_h) {
    if (!mgr || px_w <= 0 || px_h <= 0) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->viewport_hint_w = px_w;
    mgr->viewport_hint_h = px_h;
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_refresh(mcode_android_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->refresh_requested = true;
    mgr->error[0] = '\0';
    if (mgr->active_grpc_stream) mcode_android_grpc_abort(mgr->active_grpc_stream);
    mcode_cond_broadcast(&mgr->cond);
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_select_device(mcode_android_mgr *mgr, const char *serial) {
    if (!mgr || !serial) return;
    mcode_mutex_lock(&mgr->mu);
    if (strcmp(mgr->selected_serial, serial) != 0) {
        snprintf(mgr->selected_serial, sizeof mgr->selected_serial, "%s", serial);
        mgr->device_switched = true;
        mgr->refresh_requested = true;
        mgr->connected = false;
        mgr->using_grpc = false;
        mgr->grpc_port = 0;
        mgr->grpc_token[0] = '\0';
        for (int i = 0; i < mgr->device_count; ++i) {
            if (strcmp(mgr->devices[i].serial, serial) == 0) {
                mgr->connected = (mgr->devices[i].state == MCODE_ANDROID_DEV_ONLINE);
                break;
            }
        }
        if (mgr->active_grpc_stream) mcode_android_grpc_abort(mgr->active_grpc_stream);
        if (mgr->active_grpc_input) mcode_android_grpc_abort(mgr->active_grpc_input);
        free(mgr->frame_rgba);
        mgr->frame_rgba = NULL;
        mgr->frame_w = mgr->frame_h = 0;
        mgr->device_w = mgr->device_h = 0;
        mgr->screen_rotation = 0;
        memset(mgr->corner_radii, 0, sizeof mgr->corner_radii);
        mgr->corner_queried_serial[0] = '\0';
        mgr->frame_hash = 0;
        mgr->fps = 0.0f;
        mgr->frame_gen++;
        mgr->boost_until = mcode_now_mono() + 2.0;
        mcode_cond_broadcast(&mgr->cond);
    }
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_launch_avd(mcode_android_mgr *mgr, const char *avd_name) {
    if (!mgr || !avd_name || !avd_name[0]) return;

    char emu_path[1024] = "";
    mcode_mutex_lock(&mgr->mu);
    if (!mgr->has_emulator || !mgr->emulator_path[0]) {
        snprintf(mgr->error, sizeof mgr->error, "Android emulator binary not found.");
        mcode_mutex_unlock(&mgr->mu);
        wake_ui(mgr);
        return;
    }
    /* If already running, just select that emulator instead of spawning a duplicate */
    for (int i = 0; i < mgr->device_count; ++i) {
        if (mgr->devices[i].is_emulator && mgr->devices[i].avd_name[0] &&
            strcmp(mgr->devices[i].avd_name, avd_name) == 0) {
            char existing[MCODE_ANDROID_SERIAL_MAX];
            snprintf(existing, sizeof existing, "%s", mgr->devices[i].serial);
            mcode_mutex_unlock(&mgr->mu);
            mcode_android_select_device(mgr, existing);
            return;
        }
    }
    int free_idx = -1;
    for (int i = 0; i < ANDROID_MAX_LAUNCHED_EMUS; ++i) {
        if (!mgr->launched[i]) { free_idx = i; break; }
    }
    if (free_idx < 0) {
        snprintf(mgr->error, sizeof mgr->error, "Too many emulators launched from Mcode.");
        mcode_mutex_unlock(&mgr->mu);
        wake_ui(mgr);
        return;
    }
    snprintf(emu_path, sizeof emu_path, "%s", mgr->emulator_path);
    mgr->error[0] = '\0';
    mcode_mutex_unlock(&mgr->mu);

    launched_emu_slot *slot = (launched_emu_slot *)calloc(1, sizeof *slot);
    if (!slot) return;
    slot->mgr = mgr;
    snprintf(slot->avd_name, sizeof slot->avd_name, "%s", avd_name);
    int grpc_port = mcode_android_grpc_pick_port();
    slot->grpc_port = grpc_port;
    char port_arg[16] = "";
    if (grpc_port > 0) snprintf(port_arg, sizeof port_arg, "%d", grpc_port);

#ifdef __APPLE__
    const char *gpu_mode = "host";
#else
    const char *gpu_mode = "auto";
#endif
    const char *argv[12];
    int argc = 0;
    argv[argc++] = emu_path;
    argv[argc++] = "-avd";
    argv[argc++] = avd_name;
    argv[argc++] = "-no-window";
    argv[argc++] = "-no-boot-anim";
    argv[argc++] = "-gpu";
    argv[argc++] = gpu_mode;
    if (grpc_port > 0) {
        argv[argc++] = "-grpc";
        argv[argc++] = port_arg;
    }
    argv[argc] = NULL;
    slot->proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .merge_stderr = true,
        .on_bytes = launched_emu_on_bytes,
        .on_exit = launched_emu_on_exit,
        .user = slot,
    });
    if (!slot->proc) {
        free(slot);
        mcode_mutex_lock(&mgr->mu);
        snprintf(mgr->error, sizeof mgr->error, "Failed to launch emulator for \"%s\".", avd_name);
        mcode_mutex_unlock(&mgr->mu);
        wake_ui(mgr);
        return;
    }

    mcode_mutex_lock(&mgr->mu);
    mgr->launched[free_idx] = slot;
    mgr->launching = true;
    snprintf(mgr->launching_avd, sizeof mgr->launching_avd, "%s", avd_name);
    mgr->launch_started_at = mcode_now_mono();
    mgr->refresh_requested = true;
    mcode_cond_broadcast(&mgr->cond);
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
}

static void enqueue_cmd(mcode_android_mgr *mgr, const android_cmd *cmd) {
    if (!mgr || !cmd) return;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || !mgr->has_adb) {
        mcode_mutex_unlock(&mgr->mu);
        return;
    }
    android_cmd copy = *cmd;
    if (!copy.serial[0]) {
        if (!mgr->connected || !mgr->selected_serial[0]) {
            mcode_mutex_unlock(&mgr->mu);
            return;
        }
        snprintf(copy.serial, sizeof copy.serial, "%s", mgr->selected_serial);
    }
    if (cmd->kind == ANDROID_CMD_TOUCH_MOVE && mgr->input_count > 0) {
        /* Coalesce consecutive touch-move samples so pointer drags stay 1:1 with zero backlog */
        int last = (mgr->input_head + mgr->input_count - 1) % ANDROID_INPUT_QUEUE_CAP;
        if (mgr->input_q[last].kind == ANDROID_CMD_TOUCH_MOVE &&
            strcmp(mgr->input_q[last].serial, copy.serial) == 0) {
            mgr->input_q[last].x1 = copy.x1;
            mgr->input_q[last].y1 = copy.y1;
            mcode_cond_broadcast(&mgr->input_cond);
            mcode_mutex_unlock(&mgr->mu);
            return;
        }
    }
    if (mgr->input_count >= ANDROID_INPUT_QUEUE_CAP) {
        /* Drop oldest queued command to stay responsive under rapid input */
        mgr->input_head = (mgr->input_head + 1) % ANDROID_INPUT_QUEUE_CAP;
        mgr->input_count--;
    }
    int tail = (mgr->input_head + mgr->input_count) % ANDROID_INPUT_QUEUE_CAP;
    mgr->input_q[tail] = copy;
    mgr->input_count++;
    mcode_cond_broadcast(&mgr->input_cond);
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_touch_down(mcode_android_mgr *mgr, int x, int y) {
    if (!mgr || x < 0 || y < 0) return;
    android_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.kind = ANDROID_CMD_TOUCH_DOWN;
    cmd.x1 = x;
    cmd.y1 = y;
    enqueue_cmd(mgr, &cmd);
}

void mcode_android_touch_move(mcode_android_mgr *mgr, int x, int y) {
    if (!mgr || x < 0 || y < 0) return;
    android_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.kind = ANDROID_CMD_TOUCH_MOVE;
    cmd.x1 = x;
    cmd.y1 = y;
    enqueue_cmd(mgr, &cmd);
}

void mcode_android_touch_up(mcode_android_mgr *mgr, int x, int y) {
    if (!mgr || x < 0 || y < 0) return;
    android_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.kind = ANDROID_CMD_TOUCH_UP;
    cmd.x1 = x;
    cmd.y1 = y;
    enqueue_cmd(mgr, &cmd);
}

void mcode_android_stop_emulator(mcode_android_mgr *mgr, const char *serial) {
    if (!mgr) return;
    android_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.kind = ANDROID_CMD_STOP_EMU;
    if (serial && serial[0]) {
        snprintf(cmd.serial, sizeof cmd.serial, "%s", serial);
    }
    enqueue_cmd(mgr, &cmd);
}

void mcode_android_clear_error(mcode_android_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->error[0] = '\0';
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_send_tap(mcode_android_mgr *mgr, int x, int y) {
    if (!mgr || x < 0 || y < 0) return;
    android_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.kind = ANDROID_CMD_TAP;
    cmd.x1 = x;
    cmd.y1 = y;
    enqueue_cmd(mgr, &cmd);
}

void mcode_android_send_swipe(mcode_android_mgr *mgr, int x1, int y1, int x2, int y2, int duration_ms) {
    if (!mgr || x1 < 0 || y1 < 0 || x2 < 0 || y2 < 0) return;
    if (duration_ms < 50) duration_ms = 50;
    if (duration_ms > 2000) duration_ms = 2000;
    android_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.kind = ANDROID_CMD_SWIPE;
    cmd.x1 = x1;
    cmd.y1 = y1;
    cmd.x2 = x2;
    cmd.y2 = y2;
    cmd.arg = duration_ms;
    enqueue_cmd(mgr, &cmd);
}

void mcode_android_send_keyevent(mcode_android_mgr *mgr, int keycode) {
    if (!mgr || keycode <= 0) return;
    android_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.kind = ANDROID_CMD_KEYEVENT;
    cmd.arg = keycode;
    enqueue_cmd(mgr, &cmd);
}

void mcode_android_send_text(mcode_android_mgr *mgr, const char *utf8) {
    if (!mgr || !utf8 || !utf8[0]) return;
    android_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.kind = ANDROID_CMD_TEXT;
    snprintf(cmd.text, sizeof cmd.text, "%s", utf8);
    enqueue_cmd(mgr, &cmd);
}

void mcode_android_toggle_rotation(mcode_android_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->rotation = (mgr->rotation == 0) ? 1 : 0;
    int rot = mgr->rotation;
    mcode_mutex_unlock(&mgr->mu);

    android_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.kind = ANDROID_CMD_ROTATE;
    cmd.arg = rot;
    enqueue_cmd(mgr, &cmd);
}

void mcode_android_get_snapshot(mcode_android_mgr *mgr, mcode_android_snapshot *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    out->has_adb = mgr->has_adb;
    out->has_emulator = mgr->has_emulator;
    snprintf(out->adb_path, sizeof out->adb_path, "%s", mgr->adb_path);
    snprintf(out->emulator_path, sizeof out->emulator_path, "%s", mgr->emulator_path);
    out->device_count = mgr->device_count;
    if (mgr->device_count > 0) {
        memcpy(out->devices, mgr->devices, (size_t)mgr->device_count * sizeof mgr->devices[0]);
    }
    out->avd_count = mgr->avd_count;
    if (mgr->avd_count > 0) {
        memcpy(out->avds, mgr->avds, (size_t)mgr->avd_count * sizeof mgr->avds[0]);
    }
    snprintf(out->selected_serial, sizeof out->selected_serial, "%s", mgr->selected_serial);
    out->refreshing = mgr->refreshing;
    out->launching = mgr->launching;
    snprintf(out->launching_avd, sizeof out->launching_avd, "%s", mgr->launching_avd);
    out->paused = mgr->paused;
    out->connected = mgr->connected;
    out->using_grpc = mgr->using_grpc;
    out->has_frame = (mgr->frame_rgba != NULL && mgr->frame_w > 0 && mgr->frame_h > 0);
    out->device_w = mgr->device_w;
    out->device_h = mgr->device_h;
    out->frame_w = mgr->frame_w;
    out->frame_h = mgr->frame_h;
    out->screen_rotation = mgr->screen_rotation;
    memcpy(out->corner_radii, mgr->corner_radii, sizeof out->corner_radii);
    out->frame_gen = mgr->frame_gen;
    out->fps = mgr->fps;
    out->rotation = mgr->rotation;
    snprintf(out->error, sizeof out->error, "%s", mgr->error);
    mcode_mutex_unlock(&mgr->mu);
}

bool mcode_android_copy_frame(mcode_android_mgr *mgr, uint64_t known_gen,
                              unsigned char **out_rgba, int *out_w, int *out_h,
                              int *out_device_w, int *out_device_h, uint64_t *out_gen) {
    if (out_rgba) *out_rgba = NULL;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_device_w) *out_device_w = 0;
    if (out_device_h) *out_device_h = 0;
    if (!mgr) return false;

    mcode_mutex_lock(&mgr->mu);
    if (out_gen) *out_gen = mgr->frame_gen;
    if (mgr->frame_gen == known_gen || !mgr->frame_rgba ||
        mgr->frame_w <= 0 || mgr->frame_h <= 0) {
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    size_t nbytes = (size_t)mgr->frame_w * (size_t)mgr->frame_h * 4u;
    unsigned char *copy = (unsigned char *)malloc(nbytes);
    if (!copy) {
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    memcpy(copy, mgr->frame_rgba, nbytes);
    int fw = mgr->frame_w, fh = mgr->frame_h;
    int dw = mgr->device_w, dh = mgr->device_h;
    uint64_t gen = mgr->frame_gen;
    mcode_mutex_unlock(&mgr->mu);

    if (out_rgba) *out_rgba = copy;
    else free(copy);
    if (out_w) *out_w = fw;
    if (out_h) *out_h = fh;
    if (out_device_w) *out_device_w = dw;
    if (out_device_h) *out_device_h = dh;
    if (out_gen) *out_gen = gen;
    return true;
}
