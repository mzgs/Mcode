#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_android.h"
#include "mcode_android_grpc.h"
#include "mcode_files.h"
#include "mcode_proc.h"
#include "mcode_thread.h"
#include "mcode_types.h"
#include "platform.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

enum {
    ANDROID_INPUT_QUEUE_CAP = 32,
    ANDROID_MAX_LAUNCHED_EMUS = 4,
    ANDROID_SCREENCAP_MAX_BYTES = 48 * 1024 * 1024,
    ANDROID_ADB_TIMEOUT_MS = 5000,
    ANDROID_SCREENCAP_TIMEOUT_MS = 4000,
    ANDROID_APK_TIMEOUT_MS = 120000,
    ANDROID_MEDIA_MAX_BATCH = 64,
    ANDROID_STOP_FALLBACK_SEC = 4,
    ANDROID_STOP_FORCE_SEC = 9,
    ANDROID_STOP_TIMEOUT_SEC = 30,
};

typedef enum {
    PROC_SLOT_CAPTURE = 0,
    PROC_SLOT_INPUT,
    PROC_SLOT_APK,
    PROC_SLOT_RUN,
    PROC_SLOT_AAB,
} android_proc_slot;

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

typedef enum {
    APK_WORK_INSTALL = 0,
    APK_WORK_MEDIA,
    APK_WORK_TOOL,
} apk_work_kind;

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
    char serial[MCODE_ANDROID_SERIAL_MAX];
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
    uint64_t discover_gen;
    double boost_until;

    void *wake_win;
    const char *wake_backend;

    bool has_adb;
    bool has_emulator;
    char custom_sdk_path[1024];
    char sdk_root[1024];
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
    bool stopping;
    char stopping_serial[MCODE_ANDROID_SERIAL_MAX];
    double stop_started_at;
    int stop_stage;
    bool stop_used_grpc;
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
    mcode_proc *active_apk_proc;
    mcode_proc *active_run_proc;
    mcode_proc *active_aab_proc;
    mcode_android_grpc_conn *active_grpc_stream;
    mcode_android_grpc_conn *active_grpc_input;

    /* Async APK installation / media copy / ADB tool worker */
    mcode_thread_handle apk_thread;
    bool apk_thread_valid;
    bool apk_thread_done;
    bool apk_installing;
    apk_work_kind apk_work_kind;
    mcode_android_adb_tool apk_pending_tool;
    char apk_pending_app_id[256];
    char apk_pending_path[1024];
    char **apk_pending_media;
    int apk_pending_media_count;
    char apk_pending_serial[MCODE_ANDROID_SERIAL_MAX];
    char apk_pending_adb[1024];
    char apk_status[MCODE_ANDROID_ERR_MAX];
    bool apk_status_ok;
    uint64_t apk_status_seq;

    /* Async native Gradle debug build / install / launch worker */
    mcode_thread_handle run_thread;
    bool run_thread_valid;
    bool run_thread_done;
    bool app_running;
    bool run_cancel;
    char run_pending_root[MCODE_PATH_MAX];
    char app_run_stage[128];
    char app_run_status[MCODE_ANDROID_ERR_MAX];
    bool app_run_status_ok;
    bool app_run_cancelled;
    uint64_t app_run_status_seq;
    char *app_run_error_log;

    /* Async signed release AAB build worker */
    mcode_thread_handle aab_thread;
    bool aab_thread_valid;
    bool aab_thread_done;
    bool aab_building;
    bool aab_cancel;
    char aab_pending_project_id[MCODE_ID_MAX];
    char aab_pending_root[MCODE_PATH_MAX];
    mcode_android_project_kind aab_pending_kind;
    mcode_android_signing aab_pending_signing;
    char aab_build_stage[128];
    char aab_build_status[MCODE_ANDROID_ERR_MAX];
    char aab_built_path[1024];
    char aab_result_project_id[MCODE_ID_MAX];
    mcode_android_signing aab_result_signing;
    bool aab_build_ok;
    bool aab_build_signing_err;
    bool aab_build_cancelled;
    uint64_t aab_build_seq;
    char *aab_error_log;

    /* Live logcat stream & bounded ring buffer (heap-allocated on demand) */
    bool logcat_enabled;
    bool logcat_paused;
    bool logcat_dirty;
    bool logcat_exited;
    char logcat_serial[MCODE_ANDROID_SERIAL_MAX];
    char logcat_app_id[192];
    int logcat_app_pid;
    char logcat_stream_app_id[192];
    int logcat_stream_pid;
    double logcat_pid_checked_at;
    mcode_proc *logcat_proc;
    mcode_str logcat_partial;
    mcode_android_log_entry *logcat_ring;
    int logcat_head;
    int logcat_count;
    uint64_t logcat_next_seq;
    uint64_t logcat_gen;
    double logcat_last_wake;
    double logcat_restart_after;

    /* Headless emulators spawned by Mcode (terminated on shutdown) */
    launched_emu_slot *launched[ANDROID_MAX_LAUNCHED_EMUS];

    /* Bounded async input command ring queue */
    android_cmd input_q[ANDROID_INPUT_QUEUE_CAP];
    int input_head;
    int input_count;
};

/* ---- Filesystem & SDK Tool Resolution ---- */

static bool path_is_dir(const char *path) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static bool path_exists(const char *path) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
#else
    struct stat st;
    return stat(path, &st) == 0;
#endif
}

static bool path_is_file(const char *path) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static int list_subdirs(const char *dir_path, char out[][64], int max_out) {
    if (!dir_path || !dir_path[0] || !out || max_out <= 0) return 0;
    int count = 0;
#ifdef _WIN32
    char pattern[2048];
    int n = snprintf(pattern, sizeof pattern, "%s\\*", dir_path);
    if (n <= 0 || (size_t)n >= sizeof pattern) return 0;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if (fd.cFileName[0] == '.') continue;
        snprintf(out[count], 64, "%s", fd.cFileName);
        count++;
    } while (count < max_out && FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir_path);
    if (!d) return 0;
    struct dirent *ent;
    while (count < max_out && (ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char full[2048];
        int n = snprintf(full, sizeof full, "%s/%s", dir_path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof full) continue;
        if (!path_is_dir(full)) continue;
        snprintf(out[count], 64, "%s", ent->d_name);
        count++;
    }
    closedir(d);
#endif
    return count;
}

static void trim_sdk_path(const char *src, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (!src) {
        out[0] = '\0';
        return;
    }
    while (*src && isspace((unsigned char)*src)) ++src;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) --len;
    while (len > 1 && (src[len - 1] == '/' || src[len - 1] == '\\')) {
        if (len == 3 && src[1] == ':') break;
        --len;
    }
    if (len >= cap) len = cap - 1;
    if (len > 0) memmove(out, src, len);
    out[len] = '\0';
}

static bool try_sdk_tool(const char *sdk_root, const char *rel_posix, const char *rel_win,
                         char *out, size_t cap) {
    if (!sdk_root || !sdk_root[0] || !out || cap == 0) return false;
    char clean[1024];
    trim_sdk_path(sdk_root, clean, sizeof clean);
    if (!clean[0]) return false;
    char cand[2048];
#ifdef _WIN32
    (void)rel_posix;
    int n = snprintf(cand, sizeof cand, "%s\\%s", clean, rel_win);
#else
    (void)rel_win;
    int n = snprintf(cand, sizeof cand, "%s/%s", clean, rel_posix);
#endif
    if (n <= 0 || (size_t)n >= sizeof cand) return false;
    return mcode_find_executable(cand, out, cap);
}

static bool derive_sdk_root_from_tool(const char *tool_path, const char *subdir_name,
                                      char *out, size_t cap) {
    if (!tool_path || !tool_path[0] || !subdir_name || !out || cap == 0) return false;
    /* Expect .../<sdk_root>/<subdir_name>/<exe> */
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", tool_path);
    char *s1 = strrchr(buf, '/');
    char *b1 = strrchr(buf, '\\');
    if (b1 && (!s1 || b1 > s1)) s1 = b1;
    if (!s1) return false;
    *s1 = '\0';
    char *s2 = strrchr(buf, '/');
    char *b2 = strrchr(buf, '\\');
    if (b2 && (!s2 || b2 > s2)) s2 = b2;
    if (!s2) return false;
    if (strcmp(s2 + 1, subdir_name) != 0) return false;
    *s2 = '\0';
    if (!buf[0] || !path_is_dir(buf)) return false;
    snprintf(out, cap, "%s", buf);
    return true;
}

static bool resolve_single_tool(const char *override_env, const char *custom_sdk,
                                const char *bin_name,
                                const char *sdk_rel_posix, const char *sdk_rel_win,
                                char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!out || cap == 0) return false;

    const char *ov = getenv(override_env);
    if (ov && ov[0]) {
        if (strcmp(ov, "__disabled__") == 0 || strcmp(ov, "none") == 0) return false;
        return mcode_find_executable(ov, out, cap);
    }

    if (custom_sdk && custom_sdk[0]) {
        if (try_sdk_tool(custom_sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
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
        char sdk[1024];
        snprintf(sdk, sizeof sdk, "%s\\Android\\Sdk", local_app);
        if (try_sdk_tool(sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
    }
    const char *user_prof = getenv("USERPROFILE");
    if (user_prof && user_prof[0]) {
        char sdk[1024];
        snprintf(sdk, sizeof sdk, "%s\\AppData\\Local\\Android\\Sdk", user_prof);
        if (try_sdk_tool(sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
    }
    if (try_sdk_tool("C:\\Android\\Sdk", sdk_rel_posix, sdk_rel_win, out, cap)) return true;
#elif defined(__APPLE__)
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char sdk[1024];
        snprintf(sdk, sizeof sdk, "%s/Library/Android/sdk", home);
        if (try_sdk_tool(sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
        snprintf(sdk, sizeof sdk, "%s/Android/Sdk", home);
        if (try_sdk_tool(sdk, sdk_rel_posix, sdk_rel_win, out, cap)) return true;
    }
#else
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char sdk[1024];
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

static void resolve_sdk_root(const char *custom_sdk, const char *adb_path, const char *emu_path,
                             char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';

    if (custom_sdk && custom_sdk[0]) {
        char clean[1024];
        trim_sdk_path(custom_sdk, clean, sizeof clean);
        if (clean[0] && path_is_dir(clean)) {
            snprintf(out, cap, "%s", clean);
            return;
        }
    }
    if (derive_sdk_root_from_tool(emu_path, "emulator", out, cap)) return;
    if (derive_sdk_root_from_tool(adb_path, "platform-tools", out, cap)) return;

    static const char *const k_sdk_envs[] = { "ANDROID_HOME", "ANDROID_SDK_ROOT" };
    for (size_t i = 0; i < sizeof k_sdk_envs / sizeof k_sdk_envs[0]; ++i) {
        const char *sdk = getenv(k_sdk_envs[i]);
        if (sdk && sdk[0]) {
            char clean[1024];
            trim_sdk_path(sdk, clean, sizeof clean);
            if (clean[0] && path_is_dir(clean)) {
                snprintf(out, cap, "%s", clean);
                return;
            }
        }
    }

#ifdef _WIN32
    const char *local_app = getenv("LOCALAPPDATA");
    if (local_app && local_app[0]) {
        char sdk[1024];
        snprintf(sdk, sizeof sdk, "%s\\Android\\Sdk", local_app);
        if (path_is_dir(sdk)) { snprintf(out, cap, "%s", sdk); return; }
    }
    if (path_is_dir("C:\\Android\\Sdk")) { snprintf(out, cap, "C:\\Android\\Sdk"); return; }
#elif defined(__APPLE__)
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char sdk[1024];
        snprintf(sdk, sizeof sdk, "%s/Library/Android/sdk", home);
        if (path_is_dir(sdk)) { snprintf(out, cap, "%s", sdk); return; }
        snprintf(sdk, sizeof sdk, "%s/Android/Sdk", home);
        if (path_is_dir(sdk)) { snprintf(out, cap, "%s", sdk); return; }
    }
#else
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char sdk[1024];
        snprintf(sdk, sizeof sdk, "%s/Android/Sdk", home);
        if (path_is_dir(sdk)) { snprintf(out, cap, "%s", sdk); return; }
        snprintf(sdk, sizeof sdk, "%s/android-sdk", home);
        if (path_is_dir(sdk)) { snprintf(out, cap, "%s", sdk); return; }
    }
    if (path_is_dir("/opt/android-sdk")) { snprintf(out, cap, "/opt/android-sdk"); return; }
    if (path_is_dir("/usr/lib/android-sdk")) { snprintf(out, cap, "/usr/lib/android-sdk"); return; }
#endif
}

bool mcode_android_resolve_tools_ex(const char *custom_sdk,
                                    char *adb_out, size_t adb_cap,
                                    char *emu_out, size_t emu_cap,
                                    char *sdk_root_out, size_t sdk_root_cap) {
    bool has_adb = resolve_single_tool("MCODE_ANDROID_ADB", custom_sdk, "adb",
                                       "platform-tools/adb", "platform-tools\\adb.exe",
                                       adb_out, adb_cap);
    (void)resolve_single_tool("MCODE_ANDROID_EMULATOR", custom_sdk, "emulator",
                              "emulator/emulator", "emulator\\emulator.exe",
                              emu_out, emu_cap);
    if (sdk_root_out && sdk_root_cap > 0) {
        resolve_sdk_root(custom_sdk, adb_out ? adb_out : "", emu_out ? emu_out : "",
                         sdk_root_out, sdk_root_cap);
    }
    return has_adb;
}

bool mcode_android_resolve_tools(char *adb_out, size_t adb_cap,
                                 char *emu_out, size_t emu_cap) {
    return mcode_android_resolve_tools_ex(NULL, adb_out, adb_cap, emu_out, emu_cap, NULL, 0);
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

static bool is_logcat_level(char c) {
    return c == 'V' || c == 'D' || c == 'I' || c == 'W' || c == 'E' || c == 'F';
}

bool mcode_android_parse_logcat_line(const char *line, mcode_android_log_entry *out) {
    if (!line || !out) return false;
    memset(out, 0, sizeof *out);

    while (*line == ' ' || *line == '\t') ++line;
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' ||
                       line[len - 1] == ' ' || line[len - 1] == '\t')) {
        --len;
    }
    if (len == 0) return false;
    if (len >= 10 && strncmp(line, "--------- ", 10) == 0) return false;

    const char *p = line;
    const char *end = line + len;

    /* Optional leading date+time: "MM-DD HH:MM:SS.mmm " or "YYYY-MM-DD HH:MM:SS.mmm " */
    if ((end - p) >= 19 && isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) &&
        p[2] == '-' && isdigit((unsigned char)p[3]) && isdigit((unsigned char)p[4]) &&
        p[5] == ' ' && isdigit((unsigned char)p[6]) && isdigit((unsigned char)p[7]) &&
        p[8] == ':') {
        const char *ts_start = p + 6;
        const char *ts_end = ts_start;
        while (ts_end < end && *ts_end != ' ' && *ts_end != '\t') ++ts_end;
        size_t tlen = (size_t)(ts_end - ts_start);
        if (tlen >= sizeof out->time_str) tlen = sizeof(out->time_str) - 1;
        memcpy(out->time_str, ts_start, tlen);
        out->time_str[tlen] = '\0';
        p = ts_end;
        while (p < end && (*p == ' ' || *p == '\t')) ++p;
    }

    /* Format 1 & 2 (-v time / -v brief): "L/Tag( PID): message" */
    if ((end - p) >= 3 && is_logcat_level(p[0]) && p[1] == '/') {
        out->level = p[0];
        const char *tag_start = p + 2;
        const char *colon = NULL;
        const char *paren = NULL;
        for (const char *q = tag_start; q < end; ++q) {
            if (*q == '(' && !paren) paren = q;
            if (*q == ':') { colon = q; break; }
        }
        const char *tag_end = paren ? paren : (colon ? colon : end);
        while (tag_end > tag_start && (tag_end[-1] == ' ' || tag_end[-1] == '\t')) --tag_end;
        size_t tag_len = (size_t)(tag_end - tag_start);
        if (tag_len >= sizeof out->tag) tag_len = sizeof(out->tag) - 1;
        memcpy(out->tag, tag_start, tag_len);
        out->tag[tag_len] = '\0';

        if (paren && (!colon || paren < colon)) {
            const char *pp = paren + 1;
            while (pp < end && (*pp == ' ' || *pp == '\t')) ++pp;
            if (pp < end && isdigit((unsigned char)*pp)) {
                long pv = strtol(pp, NULL, 10);
                if (pv > 0 && pv <= 2147483647L) out->pid = (int)pv;
            }
        }

        const char *msg_start = colon ? (colon + 1) : end;
        if (msg_start < end && *msg_start == ' ') ++msg_start;
        size_t msg_len = (size_t)(end - msg_start);
        if (msg_len >= sizeof out->msg) msg_len = sizeof(out->msg) - 1;
        memcpy(out->msg, msg_start, msg_len);
        out->msg[msg_len] = '\0';
        return true;
    }

    /* Format 3 (-v threadtime): "PID TID L Tag : message" */
    if (out->time_str[0] && p < end && isdigit((unsigned char)*p)) {
        long pv = strtol(p, NULL, 10);
        const char *q = p;
        while (q < end && isdigit((unsigned char)*q)) ++q;
        while (q < end && (*q == ' ' || *q == '\t')) ++q;
        if (q < end && isdigit((unsigned char)*q)) {
            while (q < end && isdigit((unsigned char)*q)) ++q;
            while (q < end && (*q == ' ' || *q == '\t')) ++q;
            if ((end - q) >= 2 && is_logcat_level(q[0]) && (q[1] == ' ' || q[1] == '\t')) {
                if (pv > 0 && pv <= 2147483647L) out->pid = (int)pv;
                out->level = q[0];
                q += 2;
                while (q < end && (*q == ' ' || *q == '\t')) ++q;
                const char *colon = memchr(q, ':', (size_t)(end - q));
                if (colon) {
                    const char *tag_end = colon;
                    while (tag_end > q && (tag_end[-1] == ' ' || tag_end[-1] == '\t')) --tag_end;
                    size_t tag_len = (size_t)(tag_end - q);
                    if (tag_len >= sizeof out->tag) tag_len = sizeof(out->tag) - 1;
                    memcpy(out->tag, q, tag_len);
                    out->tag[tag_len] = '\0';
                    const char *msg_start = colon + 1;
                    if (msg_start < end && *msg_start == ' ') ++msg_start;
                    size_t msg_len = (size_t)(end - msg_start);
                    if (msg_len >= sizeof out->msg) msg_len = sizeof(out->msg) - 1;
                    memcpy(out->msg, msg_start, msg_len);
                    out->msg[msg_len] = '\0';
                    return true;
                }
            }
        }
    }

    /* Fallback for plain/unformatted lines */
    out->level = 'I';
    size_t msg_len = len < sizeof(out->msg) - 1 ? len : sizeof(out->msg) - 1;
    memcpy(out->msg, line, msg_len);
    out->msg[msg_len] = '\0';
    return true;
}

int mcode_android_parse_pid_list(const char *text) {
    if (!text || !text[0]) return 0;
    int last_pid = 0;
    const char *p = text;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) ++p;
        if (!*p) break;
        const char *tok = p;
        while (*p && !isspace((unsigned char)*p)) ++p;
        bool all_digits = (p > tok);
        for (const char *q = tok; q < p; ++q) {
            if (!isdigit((unsigned char)*q)) { all_digits = false; break; }
        }
        if (all_digits) {
            long v = strtol(tok, NULL, 10);
            if (v > 0 && v <= 2147483647L) last_pid = (int)v;
        }
    }
    return last_pid;
}

static bool android_log_is_crash_marker(const mcode_android_log_entry *e) {
    if (!e) return false;
    if (e->level == 'F') return true;
    if (strcmp(e->tag, "AndroidRuntime") == 0 && e->level == 'E') return true;
    if (strstr(e->msg, "FATAL EXCEPTION") != NULL ||
        strstr(e->msg, "EXCEPTION CAUGHT") != NULL ||
        strstr(e->msg, "Unhandled Exception") != NULL ||
        strstr(e->msg, "Abort message:") != NULL ||
        strstr(e->msg, "Fatal signal ") != NULL ||
        strstr(e->msg, "ANR in ") != NULL ||
        strstr(e->msg, "backtrace:") != NULL) {
        return true;
    }
    return false;
}

static bool android_log_is_stack_line(const mcode_android_log_entry *e) {
    if (!e) return false;
    const char *m = e->msg;
    while (*m == ' ' || *m == '\t') ++m;
    return strncmp(m, "at ", 3) == 0 ||
           strncmp(m, "Caused by:", 10) == 0 ||
           strncmp(m, "Suppressed:", 11) == 0 ||
           strncmp(m, "... ", 4) == 0 ||
           (m[0] == '#' && isdigit((unsigned char)m[1]) && isdigit((unsigned char)m[2]));
}

bool mcode_android_extract_last_crash(const mcode_android_log_entry *entries, int count,
                                      char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!entries || count <= 0 || !out || cap < 2) return false;

    int anchor = -1;
    for (int i = count - 1; i >= 0; --i) {
        if (android_log_is_crash_marker(&entries[i])) {
            anchor = i;
            break;
        }
    }
    if (anchor < 0) {
        for (int i = count - 1; i >= 0; --i) {
            if (entries[i].level == 'E' || entries[i].level == 'F') {
                anchor = i;
                break;
            }
        }
    }
    if (anchor < 0) return false;

    const char *anchor_tag = entries[anchor].tag;
    int start = anchor;
    while (start > 0 && (anchor - start) < 20) {
        const mcode_android_log_entry *prev = &entries[start - 1];
        bool same_tag = anchor_tag[0] && strcmp(prev->tag, anchor_tag) == 0;
        if (prev->level == 'E' || prev->level == 'F' || same_tag ||
            android_log_is_crash_marker(prev) || android_log_is_stack_line(prev)) {
            --start;
        } else {
            break;
        }
    }

    int end = anchor;
    while (end + 1 < count && (end - start) < 59) {
        const mcode_android_log_entry *next = &entries[end + 1];
        bool same_tag = anchor_tag[0] && strcmp(next->tag, anchor_tag) == 0;
        if (next->level == 'E' || next->level == 'F' ||
            (same_tag && (next->level == 'W' || android_log_is_stack_line(next))) ||
            android_log_is_stack_line(next)) {
            ++end;
        } else {
            break;
        }
    }

    size_t pos = 0;
    for (int i = start; i <= end; ++i) {
        const mcode_android_log_entry *e = &entries[i];
        char row[384];
        int n = snprintf(row, sizeof row, "%s%s%c/%s: %s%s",
                         e->time_str, e->time_str[0] ? " " : "",
                         e->level ? e->level : 'E',
                         e->tag[0] ? e->tag : "-",
                         e->msg,
                         (i < end) ? "\n" : "");
        if (n <= 0) continue;
        size_t take = (size_t)n;
        if (pos + take >= cap) {
            take = mcode_utf8_truncate_len(row, cap - 1 - pos);
            if (take > 0) {
                memcpy(out + pos, row, take);
                pos += take;
            }
            break;
        }
        memcpy(out + pos, row, take);
        pos += take;
    }
    out[pos] = '\0';
    return pos > 0;
}

/* ---- AVD Discovery & Creation (Direct, No avdmanager / Java Required) ---- */

static const mcode_android_device_preset k_avd_presets[] = {
    { "pixel_9",      "Pixel 9 (1080\xc3\x97" "2424)",      "pixel_9",      1080, 2424, 420, 2048 },
    { "medium_phone", "Medium Phone (1080\xc3\x97" "2400)", "pixel_7",      1080, 2400, 420, 2048 },
    { "compact_phone","Compact Phone (720\xc3\x97" "1280)", "nexus_5",       720, 1280, 320, 2048 },
    { "pixel_tablet", "Pixel Tablet (2560\xc3\x97" "1600)", "pixel_tablet", 2560, 1600, 320, 3072 },
};

const mcode_android_device_preset *mcode_android_device_presets(int *out_count) {
    if (out_count) *out_count = (int)(sizeof k_avd_presets / sizeof k_avd_presets[0]);
    return k_avd_presets;
}

bool mcode_android_resolve_avd_home(char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';

    const char *ov = getenv("MCODE_ANDROID_AVD_HOME");
    if (ov && ov[0]) {
        trim_sdk_path(ov, out, cap);
        return out[0] != '\0';
    }
    const char *ah = getenv("ANDROID_AVD_HOME");
    if (ah && ah[0]) {
        trim_sdk_path(ah, out, cap);
        return out[0] != '\0';
    }
#ifdef _WIN32
    const char *home = getenv("USERPROFILE");
    if (!home || !home[0]) return false;
    int n = snprintf(out, cap, "%s\\.android\\avd", home);
#else
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    int n = snprintf(out, cap, "%s/.android/avd", home);
#endif
    return n > 0 && (size_t)n < cap;
}

static const char *friendly_sysimg_tag(const char *tag, char *buf, size_t cap) {
    if (strcmp(tag, "google_apis_playstore") == 0) return "Google Play";
    if (strcmp(tag, "google_apis") == 0) return "Google APIs";
    if (strcmp(tag, "google_atd") == 0) return "Google ATD";
    if (strcmp(tag, "aosp_atd") == 0) return "AOSP ATD";
    if (strcmp(tag, "default") == 0) return "AOSP";
    copy_friendly_name(tag, buf, cap);
    return buf;
}

static bool abi_matches_host(const char *abi) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return strcmp(abi, "arm64-v8a") == 0;
#else
    return strcmp(abi, "x86_64") == 0;
#endif
}

static double parse_api_sort_key(const char *api) {
    if (strncmp(api, "android-", 8) == 0) {
        return atof(api + 8);
    }
    return 0.0;
}

static int cmp_sysimg_desc(const void *a, const void *b) {
    const mcode_android_sysimg *sa = (const mcode_android_sysimg *)a;
    const mcode_android_sysimg *sb = (const mcode_android_sysimg *)b;
    bool ha = abi_matches_host(sa->abi);
    bool hb = abi_matches_host(sb->abi);
    if (ha != hb) return hb ? 1 : -1;
    double ka = parse_api_sort_key(sa->api);
    double kb = parse_api_sort_key(sb->api);
    if (ka != kb) return (kb > ka) ? 1 : -1;
    if (sa->has_playstore != sb->has_playstore) return sb->has_playstore ? 1 : -1;
    return strcmp(sa->label, sb->label);
}

int mcode_android_list_sysimgs(const char *sdk_root, mcode_android_sysimg *out, int max_out) {
    if (!sdk_root || !sdk_root[0] || !out || max_out <= 0) return 0;
    char clean_sdk[1024];
    trim_sdk_path(sdk_root, clean_sdk, sizeof clean_sdk);
    if (!clean_sdk[0]) return 0;

    char sys_base[1280];
#ifdef _WIN32
    snprintf(sys_base, sizeof sys_base, "%s\\system-images", clean_sdk);
#else
    snprintf(sys_base, sizeof sys_base, "%s/system-images", clean_sdk);
#endif
    if (!path_is_dir(sys_base)) return 0;

    char apis[32][64];
    int api_count = list_subdirs(sys_base, apis, 32);
    int count = 0;

    for (int i = 0; i < api_count && count < max_out; ++i) {
        char api_dir[1408];
#ifdef _WIN32
        snprintf(api_dir, sizeof api_dir, "%s\\%s", sys_base, apis[i]);
#else
        snprintf(api_dir, sizeof api_dir, "%s/%s", sys_base, apis[i]);
#endif
        char tags[16][64];
        int tag_count = list_subdirs(api_dir, tags, 16);
        for (int j = 0; j < tag_count && count < max_out; ++j) {
            char tag_dir[1536];
#ifdef _WIN32
            snprintf(tag_dir, sizeof tag_dir, "%s\\%s", api_dir, tags[j]);
#else
            snprintf(tag_dir, sizeof tag_dir, "%s/%s", api_dir, tags[j]);
#endif
            char abis[8][64];
            int abi_count = list_subdirs(tag_dir, abis, 8);
            for (int k = 0; k < abi_count && count < max_out; ++k) {
                char abi_dir[1664];
                char check_img[1792];
                char check_props[1792];
                char check_build[1792];
#ifdef _WIN32
                snprintf(abi_dir, sizeof abi_dir, "%s\\%s", tag_dir, abis[k]);
                snprintf(check_img, sizeof check_img, "%s\\system.img", abi_dir);
                snprintf(check_props, sizeof check_props, "%s\\source.properties", abi_dir);
                snprintf(check_build, sizeof check_build, "%s\\build.prop", abi_dir);
#else
                snprintf(abi_dir, sizeof abi_dir, "%s/%s", tag_dir, abis[k]);
                snprintf(check_img, sizeof check_img, "%s/system.img", abi_dir);
                snprintf(check_props, sizeof check_props, "%s/source.properties", abi_dir);
                snprintf(check_build, sizeof check_build, "%s/build.prop", abi_dir);
#endif
                if (!path_exists(check_img) && !path_exists(check_props) && !path_exists(check_build)) {
                    continue;
                }

                mcode_android_sysimg *s = &out[count++];
                memset(s, 0, sizeof *s);
                snprintf(s->api, sizeof s->api, "%s", apis[i]);
                snprintf(s->tag, sizeof s->tag, "%s", tags[j]);
                snprintf(s->abi, sizeof s->abi, "%s", abis[k]);
                snprintf(s->rel_sysdir, sizeof s->rel_sysdir,
                         "system-images/%s/%s/%s/", s->api, s->tag, s->abi);
                s->has_playstore = (strstr(s->tag, "playstore") != NULL);

                char tag_tmp[64];
                const char *tag_lbl = friendly_sysimg_tag(s->tag, tag_tmp, sizeof tag_tmp);
                const char *api_num = (strncmp(s->api, "android-", 8) == 0) ? (s->api + 8) : s->api;
                snprintf(s->label, sizeof s->label, "API %s \xc2\xb7 %s (%s)",
                         api_num, tag_lbl, s->abi);
            }
        }
    }

    if (count > 1) {
        qsort(out, (size_t)count, sizeof out[0], cmp_sysimg_desc);
    }
    return count;
}

static const char *abi_to_cpu_arch(const char *abi) {
    if (!abi) return "arm64";
    if (strcmp(abi, "arm64-v8a") == 0) return "arm64";
    if (strcmp(abi, "x86_64") == 0) return "x86_64";
    if (strcmp(abi, "x86") == 0) return "x86";
    if (strncmp(abi, "armeabi", 7) == 0) return "arm";
    return "arm64";
}

bool mcode_android_create_avd(mcode_android_mgr *mgr, const char *sdk_root,
                              const char *display_name, const mcode_android_sysimg *sysimg,
                              int preset_idx, char *out_avd_id, size_t id_cap,
                              char *err, size_t err_cap) {
    if (out_avd_id && id_cap > 0) out_avd_id[0] = '\0';
    if (err && err_cap > 0) err[0] = '\0';

    if (!display_name) {
        if (err) snprintf(err, err_cap, "Enter a name for the virtual device.");
        return false;
    }
    while (*display_name && isspace((unsigned char)*display_name)) ++display_name;
    size_t dlen = strlen(display_name);
    while (dlen > 0 && isspace((unsigned char)display_name[dlen - 1])) --dlen;
    if (dlen == 0) {
        if (err) snprintf(err, err_cap, "Enter a name for the virtual device.");
        return false;
    }
    if (dlen > 64) {
        if (err) snprintf(err, err_cap, "AVD name must be 64 characters or fewer.");
        return false;
    }

    char clean_display[80];
    memcpy(clean_display, display_name, dlen);
    clean_display[dlen] = '\0';

    char avd_id[80];
    size_t w = 0;
    for (size_t i = 0; i < dlen; ++i) {
        unsigned char c = (unsigned char)clean_display[i];
        if (c == ' ') {
            avd_id[w++] = '_';
        } else if (isalnum(c) || c == '_' || c == '-' || c == '.') {
            avd_id[w++] = (char)c;
        } else {
            if (err) snprintf(err, err_cap, "AVD name may only contain letters, numbers, spaces, '.', '_', and '-'.");
            return false;
        }
    }
    avd_id[w] = '\0';
    if (avd_id[0] == '.' || strstr(avd_id, "..") != NULL) {
        if (err) snprintf(err, err_cap, "Invalid AVD name.");
        return false;
    }

    if (!sysimg || !sysimg->api[0] || !sysimg->abi[0] || !sysimg->rel_sysdir[0]) {
        if (err) snprintf(err, err_cap, "Select an installed Android system image.");
        return false;
    }

    int preset_count = 0;
    const mcode_android_device_preset *presets = mcode_android_device_presets(&preset_count);
    if (preset_idx < 0 || preset_idx >= preset_count) preset_idx = 0;
    const mcode_android_device_preset *pr = &presets[preset_idx];

    char avd_home[1024];
    if (!mcode_android_resolve_avd_home(avd_home, sizeof avd_home)) {
        if (err) snprintf(err, err_cap, "Could not determine AVD home directory.");
        return false;
    }
    if (!mcode_mkdir_p(avd_home)) {
        if (err) snprintf(err, err_cap, "Could not create AVD directory: %s", avd_home);
        return false;
    }

    char ini_path[1280];
    char avd_dir[1280];
    char cfg_path[1408];
#ifdef _WIN32
    snprintf(ini_path, sizeof ini_path, "%s\\%s.ini", avd_home, avd_id);
    snprintf(avd_dir, sizeof avd_dir, "%s\\%s.avd", avd_home, avd_id);
    snprintf(cfg_path, sizeof cfg_path, "%s\\config.ini", avd_dir);
#else
    snprintf(ini_path, sizeof ini_path, "%s/%s.ini", avd_home, avd_id);
    snprintf(avd_dir, sizeof avd_dir, "%s/%s.avd", avd_home, avd_id);
    snprintf(cfg_path, sizeof cfg_path, "%s/config.ini", avd_dir);
#endif

    if (path_exists(ini_path) || path_exists(avd_dir)) {
        if (err) snprintf(err, err_cap, "An AVD named \"%s\" already exists.", avd_id);
        return false;
    }

    if (!mcode_mkdir_p(avd_dir)) {
        if (err) snprintf(err, err_cap, "Could not create AVD folder.");
        return false;
    }

    /* Attach matching SDK hardware skin when installed (enables accurate corner_radius too) */
    char skin_path[1280] = "_no_skin";
    char skin_name[64];
    snprintf(skin_name, sizeof skin_name, "%dx%d", pr->width, pr->height);
    if (sdk_root && sdk_root[0] && pr->skin_name && pr->skin_name[0]) {
        char clean_sdk[1024];
        trim_sdk_path(sdk_root, clean_sdk, sizeof clean_sdk);
        char cand_skin[1280];
#ifdef _WIN32
        snprintf(cand_skin, sizeof cand_skin, "%s\\skins\\%s", clean_sdk, pr->skin_name);
#else
        snprintf(cand_skin, sizeof cand_skin, "%s/skins/%s", clean_sdk, pr->skin_name);
#endif
        if (path_is_dir(cand_skin)) {
            snprintf(skin_path, sizeof skin_path, "%s", cand_skin);
            snprintf(skin_name, sizeof skin_name, "%s", pr->skin_name);
        }
    }

    char tag_tmp[64];
    const char *tag_disp = friendly_sysimg_tag(sysimg->tag, tag_tmp, sizeof tag_tmp);
    const char *cpu_arch = abi_to_cpu_arch(sysimg->abi);

    FILE *cf = fopen(cfg_path, "wb");
    if (!cf) {
        if (err) snprintf(err, err_cap, "Could not write AVD config.ini.");
        return false;
    }
    int cw = fprintf(cf,
        "AvdId=%s\n"
        "PlayStore.enabled=%s\n"
        "abi.type=%s\n"
        "avd.ini.displayname=%s\n"
        "avd.ini.encoding=UTF-8\n"
        "disk.dataPartition.size=6G\n"
        "fastboot.forceFastBoot=yes\n"
        "hw.accelerometer=yes\n"
        "hw.audioInput=yes\n"
        "hw.battery=yes\n"
        "hw.camera.back=virtualscene\n"
        "hw.camera.front=emulated\n"
        "hw.cpu.arch=%s\n"
        "hw.cpu.ncore=4\n"
        "hw.dPad=no\n"
        "hw.device.name=%s\n"
        "hw.gps=yes\n"
        "hw.gpu.enabled=yes\n"
        "hw.gpu.mode=auto\n"
        "hw.keyboard=yes\n"
        "hw.lcd.density=%d\n"
        "hw.lcd.height=%d\n"
        "hw.lcd.width=%d\n"
        "hw.mainKeys=no\n"
        "hw.ramSize=%d\n"
        "hw.sdCard=yes\n"
        "hw.sensors.orientation=yes\n"
        "hw.sensors.proximity=yes\n"
        "image.sysdir.1=%s\n"
        "runtime.network.latency=none\n"
        "runtime.network.speed=full\n"
        "showDeviceFrame=no\n"
        "skin.dynamic=yes\n"
        "skin.name=%s\n"
        "skin.path=%s\n"
        "tag.display=%s\n"
        "tag.id=%s\n"
        "tag.ids=%s\n"
        "target=%s\n",
        avd_id,
        sysimg->has_playstore ? "true" : "false",
        sysimg->abi,
        clean_display,
        cpu_arch,
        pr->id,
        pr->density,
        pr->height,
        pr->width,
        pr->ram_mb,
        sysimg->rel_sysdir,
        skin_name,
        skin_path,
        tag_disp,
        sysimg->tag,
        sysimg->tag,
        sysimg->api);
    bool cf_ok = (cw > 0 && fclose(cf) == 0);
    if (!cf_ok) {
        (void)remove(cfg_path);
        if (err) snprintf(err, err_cap, "Failed writing AVD config.ini.");
        return false;
    }

    FILE *inf = fopen(ini_path, "wb");
    if (!inf) {
        (void)remove(cfg_path);
        if (err) snprintf(err, err_cap, "Could not write AVD metadata file.");
        return false;
    }
    int iw = fprintf(inf,
        "avd.ini.encoding=UTF-8\n"
        "path=%s\n"
        "path.rel=avd/%s.avd\n"
        "target=%s\n",
        avd_dir, avd_id, sysimg->api);
    bool inf_ok = (iw > 0 && fclose(inf) == 0);
    if (!inf_ok) {
        (void)remove(ini_path);
        (void)remove(cfg_path);
        if (err) snprintf(err, err_cap, "Failed writing AVD metadata file.");
        return false;
    }

    if (out_avd_id && id_cap > 0) snprintf(out_avd_id, id_cap, "%s", avd_id);
    if (mgr) mcode_android_refresh(mgr);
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

static bool run_proc_cancellable_ex(mcode_android_mgr *mgr, android_proc_slot slot,
                                    const char *const *argv, const char *cwd,
                                    const char *const *env, bool merge_stderr,
                                    size_t max_bytes, int timeout_ms,
                                    int *out_exit, char **out_buf, size_t *out_len) {
    if (out_exit) *out_exit = -1;
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;

    mcode_mutex_lock(&mgr->mu);
    bool quitting = mgr->shutdown ||
                    (slot == PROC_SLOT_RUN && mgr->run_cancel) ||
                    (slot == PROC_SLOT_AAB && mgr->aab_cancel);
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
        .cwd = cwd,
        .env = env,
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
    if (mgr->shutdown ||
        (slot == PROC_SLOT_RUN && mgr->run_cancel) ||
        (slot == PROC_SLOT_AAB && mgr->aab_cancel)) {
        mcode_mutex_unlock(&mgr->mu);
        mcode_proc_kill(proc);
        mcode_proc_destroy_timeout(proc, 0);
        mcode_cond_destroy(&ctx.cond);
        mcode_mutex_destroy(&ctx.mu);
        mcode_str_free(&ctx.buf);
        return false;
    }
    if (slot == PROC_SLOT_CAPTURE) mgr->active_capture_proc = proc;
    else if (slot == PROC_SLOT_INPUT) mgr->active_input_proc = proc;
    else if (slot == PROC_SLOT_APK) mgr->active_apk_proc = proc;
    else if (slot == PROC_SLOT_RUN) mgr->active_run_proc = proc;
    else mgr->active_aab_proc = proc;
    mcode_mutex_unlock(&mgr->mu);

    bool timed_out = false;
    bool cancelled = false;
    double deadline = mcode_now_mono() + (double)timeout_ms * 1e-3;
    mcode_mutex_lock(&ctx.mu);
    while (!ctx.done) {
        if (slot == PROC_SLOT_RUN || slot == PROC_SLOT_AAB) {
            mcode_mutex_lock(&mgr->mu);
            cancelled = mgr->shutdown ||
                        (slot == PROC_SLOT_RUN ? mgr->run_cancel : mgr->aab_cancel);
            mcode_mutex_unlock(&mgr->mu);
            if (cancelled) break;
        }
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

    if (timed_out || cancelled) mcode_proc_kill(proc);

    mcode_mutex_lock(&mgr->mu);
    if (slot == PROC_SLOT_CAPTURE && mgr->active_capture_proc == proc) mgr->active_capture_proc = NULL;
    if (slot == PROC_SLOT_INPUT && mgr->active_input_proc == proc) mgr->active_input_proc = NULL;
    if (slot == PROC_SLOT_APK && mgr->active_apk_proc == proc) mgr->active_apk_proc = NULL;
    if (slot == PROC_SLOT_RUN && mgr->active_run_proc == proc) mgr->active_run_proc = NULL;
    if (slot == PROC_SLOT_AAB && mgr->active_aab_proc == proc) mgr->active_aab_proc = NULL;
    mcode_mutex_unlock(&mgr->mu);

    mcode_proc_destroy_timeout(proc, 0);
    mcode_cond_destroy(&ctx.cond);
    mcode_mutex_destroy(&ctx.mu);

    if (out_exit) *out_exit = (timed_out || cancelled) ? -1 : ctx.exit_code;
    if (out_buf) {
        *out_buf = ctx.buf.data ? ctx.buf.data : strdup("");
        ctx.buf.data = NULL;
    } else {
        mcode_str_free(&ctx.buf);
    }
    if (out_len) *out_len = ctx.buf.len;
    return !timed_out && !cancelled;
}

static bool run_proc_cancellable_slot(mcode_android_mgr *mgr, android_proc_slot slot,
                                      const char *const *argv, bool merge_stderr,
                                      size_t max_bytes, int timeout_ms,
                                      int *out_exit, char **out_buf, size_t *out_len) {
    return run_proc_cancellable_ex(mgr, slot, argv, NULL, NULL, merge_stderr,
                                   max_bytes, timeout_ms, out_exit, out_buf, out_len);
}

static bool run_proc_cancellable(mcode_android_mgr *mgr, bool is_capture_slot,
                                 const char *const *argv, bool merge_stderr,
                                 size_t max_bytes, int timeout_ms,
                                 int *out_exit, char **out_buf, size_t *out_len) {
    return run_proc_cancellable_slot(mgr, is_capture_slot ? PROC_SLOT_CAPTURE : PROC_SLOT_INPUT,
                                     argv, merge_stderr, max_bytes, timeout_ms,
                                     out_exit, out_buf, out_len);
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

static void push_stop_cmd_locked(mcode_android_mgr *mgr, const char *serial, int stage) {
    if (!mgr || !serial || !serial[0]) return;
    android_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.kind = ANDROID_CMD_STOP_EMU;
    cmd.arg = stage;
    snprintf(cmd.serial, sizeof cmd.serial, "%s", serial);
    if (mgr->input_count >= ANDROID_INPUT_QUEUE_CAP) {
        mgr->input_head = (mgr->input_head + 1) % ANDROID_INPUT_QUEUE_CAP;
        mgr->input_count--;
    }
    int tail = (mgr->input_head + mgr->input_count) % ANDROID_INPUT_QUEUE_CAP;
    mgr->input_q[tail] = cmd;
    mgr->input_count++;
}

static const char *device_avd_for_serial_locked(const mcode_android_mgr *mgr, const char *serial) {
    for (int i = 0; i < mgr->device_count; ++i) {
        if (strcmp(mgr->devices[i].serial, serial) == 0) return mgr->devices[i].avd_name;
    }
    return "";
}

static int find_launched_grpc_port_locked(const mcode_android_mgr *mgr, const char *serial) {
    if (!mgr || !serial || !serial[0]) return 0;
    const char *dev_avd = device_avd_for_serial_locked(mgr, serial);
    for (int i = 0; i < ANDROID_MAX_LAUNCHED_EMUS; ++i) {
        const launched_emu_slot *slot = mgr->launched[i];
        if (!slot || slot->exited || slot->grpc_port <= 0) continue;
        if (slot->serial[0] && strcmp(slot->serial, serial) != 0) continue;
        if ((slot->serial[0] && strcmp(slot->serial, serial) == 0) ||
            (dev_avd[0] && slot->avd_name[0] && strcmp(slot->avd_name, dev_avd) == 0)) {
            return slot->grpc_port;
        }
    }
    return 0;
}

static bool signal_launched_slot_for_serial_locked(mcode_android_mgr *mgr,
                                                   const char *serial,
                                                   int gport,
                                                   bool force_kill) {
    if (!mgr || !serial || !serial[0]) return false;
    const char *dev_avd = device_avd_for_serial_locked(mgr, serial);
    bool signaled = false;
    for (int i = 0; i < ANDROID_MAX_LAUNCHED_EMUS; ++i) {
        launched_emu_slot *slot = mgr->launched[i];
        if (!slot || slot->exited || !slot->proc) continue;
        if (slot->serial[0] && strcmp(slot->serial, serial) != 0) continue;
        bool match = (slot->serial[0] && strcmp(slot->serial, serial) == 0) ||
                     (gport > 0 && slot->grpc_port == gport) ||
                     (dev_avd[0] && slot->avd_name[0] && strcmp(slot->avd_name, dev_avd) == 0);
        if (!match) continue;
        if (force_kill) mcode_proc_kill(slot->proc);
        else mcode_proc_stop(slot->proc);
        signaled = true;
    }
    return signaled;
}

static void refresh_devices_and_avds(mcode_android_mgr *mgr) {
    char custom_sdk[1024] = "";
    mcode_mutex_lock(&mgr->mu);
    snprintf(custom_sdk, sizeof custom_sdk, "%s", mgr->custom_sdk_path);
    mcode_mutex_unlock(&mgr->mu);

    char adb_path[1024] = "";
    char emu_path[1024] = "";
    char sdk_root[1024] = "";
    bool has_adb = mcode_android_resolve_tools_ex(custom_sdk,
                                                  adb_path, sizeof adb_path,
                                                  emu_path, sizeof emu_path,
                                                  sdk_root, sizeof sdk_root);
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
    snprintf(mgr->sdk_root, sizeof mgr->sdk_root, "%s", sdk_root);
    memcpy(mgr->devices, devs, (size_t)dev_count * sizeof devs[0]);
    mgr->device_count = dev_count;
    memcpy(mgr->avds, avds, (size_t)avd_count * sizeof avds[0]);
    mgr->avd_count = avd_count;
    mgr->refreshing = false;
    mgr->last_discover_at = mcode_now_mono();
    mgr->discover_gen++;
    mcode_cond_broadcast(&mgr->cond);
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

    /* Record ADB serials for live Mcode-launched emulators so detached shutdown can use adb emu kill */
    for (int i = 0; i < ANDROID_MAX_LAUNCHED_EMUS; ++i) {
        launched_emu_slot *slot = mgr->launched[i];
        if (!slot || slot->exited || slot->serial[0] || !slot->avd_name[0]) continue;
        for (int j = 0; j < mgr->device_count; ++j) {
            const mcode_android_device *d = &mgr->devices[j];
            if (!d->is_emulator || !d->serial[0] || !d->avd_name[0]) continue;
            if (strcmp(d->avd_name, slot->avd_name) != 0) continue;
            bool claimed = false;
            for (int k = 0; k < ANDROID_MAX_LAUNCHED_EMUS; ++k) {
                if (mgr->launched[k] && strcmp(mgr->launched[k]->serial, d->serial) == 0) {
                    claimed = true;
                    break;
                }
            }
            if (!claimed) {
                snprintf(slot->serial, sizeof slot->serial, "%s", d->serial);
                break;
            }
        }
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

    /* Clear stopping state once the target emulator disconnects, or escalate if stalled */
    if (mgr->stopping) {
        bool still_present = false;
        for (int i = 0; i < mgr->device_count; ++i) {
            if (strcmp(mgr->devices[i].serial, mgr->stopping_serial) == 0) {
                still_present = true;
                break;
            }
        }
        if (!still_present) {
            mgr->stopping = false;
            mgr->stopping_serial[0] = '\0';
            mgr->stop_stage = 0;
            mgr->stop_used_grpc = false;
        } else {
            double elapsed = mcode_now_mono() - mgr->stop_started_at;
            if (mgr->stop_stage < 1 && elapsed >= (double)ANDROID_STOP_FALLBACK_SEC) {
                mgr->stop_stage = 1;
                push_stop_cmd_locked(mgr, mgr->stopping_serial, 1);
                mcode_cond_broadcast(&mgr->input_cond);
            } else if (mgr->stop_stage < 2 && elapsed >= (double)ANDROID_STOP_FORCE_SEC) {
                mgr->stop_stage = 2;
                push_stop_cmd_locked(mgr, mgr->stopping_serial, 2);
                mcode_cond_broadcast(&mgr->input_cond);
            } else if (elapsed > (double)ANDROID_STOP_TIMEOUT_SEC) {
                mgr->stopping = false;
                mgr->stopping_serial[0] = '\0';
                mgr->stop_stage = 0;
                mgr->stop_used_grpc = false;
                snprintf(mgr->error, sizeof mgr->error,
                         "Timed out waiting for emulator to stop.");
            }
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
    if (mgr->logcat_enabled) mgr->logcat_dirty = true;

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

/* ---- Live Logcat Streaming ---- */

static void push_logcat_line_locked(mcode_android_mgr *mgr, const char *line) {
    if (!mgr->logcat_ring || mgr->logcat_paused) return;
    mcode_android_log_entry ent;
    if (!mcode_android_parse_logcat_line(line, &ent)) return;
    ent.seq = ++mgr->logcat_next_seq;
    if (mgr->logcat_count < MCODE_ANDROID_LOGCAT_CAP) {
        int idx = (mgr->logcat_head + mgr->logcat_count) % MCODE_ANDROID_LOGCAT_CAP;
        mgr->logcat_ring[idx] = ent;
        mgr->logcat_count++;
    } else {
        mgr->logcat_ring[mgr->logcat_head] = ent;
        mgr->logcat_head = (mgr->logcat_head + 1) % MCODE_ANDROID_LOGCAT_CAP;
    }
    mgr->logcat_gen++;
}

static void logcat_on_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    (void)is_stderr;
    mcode_android_mgr *mgr = (mcode_android_mgr *)user;
    if (!mgr || !data || len == 0) return;

    bool should_wake = false;
    mcode_mutex_lock(&mgr->mu);
    if (!mgr->shutdown && mgr->logcat_enabled && mgr->logcat_ring) {
        uint64_t before_gen = mgr->logcat_gen;
        const char *p = data;
        const char *end = data + len;
        while (p < end) {
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            if (!nl) {
                /* Cap partial line buffer so a malformed binary chunk cannot grow unbounded */
                if (mgr->logcat_partial.len < 4096) {
                    size_t rem = (size_t)(end - p);
                    if (rem > 4096 - mgr->logcat_partial.len) rem = 4096 - mgr->logcat_partial.len;
                    mcode_str_append(&mgr->logcat_partial, p, rem);
                }
                break;
            }
            size_t seg = (size_t)(nl - p);
            if (mgr->logcat_partial.len > 0) {
                if (seg > 0 && mgr->logcat_partial.len < 4096) {
                    size_t take = seg;
                    if (take > 4096 - mgr->logcat_partial.len) take = 4096 - mgr->logcat_partial.len;
                    mcode_str_append(&mgr->logcat_partial, p, take);
                }
                if (mgr->logcat_partial.data) {
                    push_logcat_line_locked(mgr, mgr->logcat_partial.data);
                }
                mgr->logcat_partial.len = 0;
                if (mgr->logcat_partial.data) mgr->logcat_partial.data[0] = '\0';
            } else if (seg > 0) {
                char line[512];
                size_t take = seg < sizeof(line) - 1 ? seg : sizeof(line) - 1;
                memcpy(line, p, take);
                line[take] = '\0';
                push_logcat_line_locked(mgr, line);
            }
            p = nl + 1;
        }
        if (mgr->logcat_gen != before_gen) {
            double now = mcode_now_mono();
            if (now - mgr->logcat_last_wake >= 0.05) {
                mgr->logcat_last_wake = now;
                should_wake = true;
            }
        }
    }
    mcode_mutex_unlock(&mgr->mu);
    if (should_wake) wake_ui(mgr);
}

static void logcat_on_exit(int exit_code, bool killed, void *user) {
    (void)exit_code;
    mcode_android_mgr *mgr = (mcode_android_mgr *)user;
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->logcat_exited = true;
    mgr->logcat_dirty = true;
    if (!killed) {
        mgr->logcat_restart_after = mcode_now_mono() + 2.0;
    }
    mcode_cond_broadcast(&mgr->cond);
    mcode_mutex_unlock(&mgr->mu);
}

static int query_logcat_app_pid(mcode_android_mgr *mgr, const char *adb_path,
                                const char *serial, const char *app_id) {
    if (!mgr || !adb_path || !adb_path[0] || !serial || !serial[0] || !app_id || !app_id[0]) {
        return 0;
    }
    const char *argv[] = { adb_path, "-s", serial, "shell", "pidof", app_id, NULL };
    int ec = -1;
    char *out = NULL;
    bool ok = run_proc_cancellable(mgr, true, argv, true, 512, 1500, &ec, &out, NULL);
    int pid = (ok && ec == 0 && out) ? mcode_android_parse_pid_list(out) : 0;
    free(out);
    return pid;
}

static bool logcat_pid_poll_due_locked(const mcode_android_mgr *mgr, double now) {
    if (!mgr || !mgr->logcat_enabled || !mgr->connected || !mgr->logcat_app_id[0]) return false;
    double interval = (mgr->logcat_app_pid > 0) ? 2.0 : 1.0;
    return mgr->logcat_pid_checked_at <= 0.0 || (now - mgr->logcat_pid_checked_at) >= interval;
}

static void sync_logcat_stream(mcode_android_mgr *mgr) {
    /* Resolve running app PID outside mgr->mu when app-filtered logcat is enabled. */
    char q_adb[1024] = "";
    char q_serial[MCODE_ANDROID_SERIAL_MAX] = "";
    char q_app[192] = "";
    bool do_pid_query = false;
    mcode_mutex_lock(&mgr->mu);
    double now = mcode_now_mono();
    if (!mgr->shutdown && mgr->active && mgr->logcat_enabled &&
        mgr->has_adb && mgr->connected && mgr->selected_serial[0] != '\0' &&
        mgr->logcat_app_id[0] != '\0' && logcat_pid_poll_due_locked(mgr, now)) {
        do_pid_query = true;
        snprintf(q_adb, sizeof q_adb, "%s", mgr->adb_path);
        snprintf(q_serial, sizeof q_serial, "%s", mgr->selected_serial);
        snprintf(q_app, sizeof q_app, "%s", mgr->logcat_app_id);
    }
    mcode_mutex_unlock(&mgr->mu);

    if (do_pid_query) {
        int resolved_pid = query_logcat_app_pid(mgr, q_adb, q_serial, q_app);
        bool pid_changed = false;
        mcode_mutex_lock(&mgr->mu);
        if (!mgr->shutdown && strcmp(mgr->selected_serial, q_serial) == 0 &&
            strcmp(mgr->logcat_app_id, q_app) == 0) {
            mgr->logcat_pid_checked_at = mcode_now_mono();
            if (resolved_pid != mgr->logcat_app_pid) {
                mgr->logcat_app_pid = resolved_pid;
                pid_changed = true;
            }
        }
        mcode_mutex_unlock(&mgr->mu);
        if (pid_changed) wake_ui(mgr);
    }

    mcode_proc *to_destroy = NULL;
    bool need_spawn = false;
    char adb_path[1024] = "";
    char serial[MCODE_ANDROID_SERIAL_MAX] = "";
    char app_id[192] = "";
    int app_pid = 0;

    mcode_mutex_lock(&mgr->mu);
    bool want = !mgr->shutdown && mgr->active && mgr->logcat_enabled &&
                mgr->has_adb && mgr->connected && mgr->selected_serial[0] != '\0';
    bool serial_changed = (mgr->logcat_serial[0] != '\0' &&
                           strcmp(mgr->logcat_serial, mgr->selected_serial) != 0);
    if (serial_changed) {
        mgr->logcat_app_pid = 0;
        mgr->logcat_pid_checked_at = 0.0;
    }
    bool has_app_filter = (mgr->logcat_app_id[0] != '\0');
    bool target_changed = (strcmp(mgr->logcat_stream_app_id, mgr->logcat_app_id) != 0) ||
                          (has_app_filter && mgr->logcat_stream_pid != mgr->logcat_app_pid);
    bool waiting_for_pid = want && has_app_filter && mgr->logcat_app_pid <= 0;

    if (mgr->logcat_proc && (!want || mgr->logcat_exited || serial_changed ||
                             target_changed || waiting_for_pid)) {
        mcode_proc_kill(mgr->logcat_proc);
        to_destroy = mgr->logcat_proc;
        mgr->logcat_proc = NULL;
        mgr->logcat_exited = false;
        mgr->logcat_stream_app_id[0] = '\0';
        mgr->logcat_stream_pid = 0;
        mgr->logcat_partial.len = 0;
        if (mgr->logcat_partial.data) mgr->logcat_partial.data[0] = '\0';
    }
    now = mcode_now_mono();
    if (want && !waiting_for_pid && !mgr->logcat_proc &&
        (serial_changed || target_changed || now >= mgr->logcat_restart_after)) {
        if (!mgr->logcat_ring) {
            mgr->logcat_ring = (mcode_android_log_entry *)calloc(
                MCODE_ANDROID_LOGCAT_CAP, sizeof *mgr->logcat_ring);
        }
        if (serial_changed) {
            mgr->logcat_head = 0;
            mgr->logcat_count = 0;
            mgr->logcat_gen++;
            mgr->logcat_restart_after = 0.0;
        }
        if (mgr->logcat_ring) {
            need_spawn = true;
            snprintf(adb_path, sizeof adb_path, "%s", mgr->adb_path);
            snprintf(serial, sizeof serial, "%s", mgr->selected_serial);
            snprintf(app_id, sizeof app_id, "%s", mgr->logcat_app_id);
            app_pid = mgr->logcat_app_pid;
            snprintf(mgr->logcat_serial, sizeof mgr->logcat_serial, "%s", serial);
            mgr->logcat_exited = false;
        }
    }
    mgr->logcat_dirty = false;
    mcode_mutex_unlock(&mgr->mu);

    /* Never destroy mcode_proc while holding mgr->mu (its reader thread locks mgr->mu) */
    if (to_destroy) {
        mcode_proc_destroy_timeout(to_destroy, 400);
    }

    if (need_spawn && adb_path[0] && serial[0]) {
        char pid_arg[32] = "";
        const char *argv[10];
        int ai = 0;
        argv[ai++] = adb_path;
        argv[ai++] = "-s";
        argv[ai++] = serial;
        argv[ai++] = "logcat";
        argv[ai++] = "-v";
        argv[ai++] = "time";
        if (app_id[0] && app_pid > 0) {
            snprintf(pid_arg, sizeof pid_arg, "--pid=%d", app_pid);
            argv[ai++] = pid_arg;
        }
        argv[ai++] = "-T";
        argv[ai++] = "150";
        argv[ai] = NULL;

        mcode_proc *p = mcode_proc_spawn(&(mcode_proc_desc){
            .argv = argv,
            .merge_stderr = true,
            .on_bytes = logcat_on_bytes,
            .on_exit = logcat_on_exit,
            .user = mgr,
        });
        if (p) {
            bool abort_now = false;
            mcode_mutex_lock(&mgr->mu);
            if (mgr->shutdown || !mgr->active || !mgr->logcat_enabled ||
                strcmp(mgr->selected_serial, serial) != 0 ||
                strcmp(mgr->logcat_app_id, app_id) != 0 ||
                (app_id[0] && mgr->logcat_app_pid != app_pid)) {
                mcode_proc_kill(p);
                abort_now = true;
            } else {
                mgr->logcat_proc = p;
                snprintf(mgr->logcat_stream_app_id, sizeof mgr->logcat_stream_app_id, "%s", app_id);
                mgr->logcat_stream_pid = app_pid;
            }
            mcode_mutex_unlock(&mgr->mu);
            if (abort_now) {
                mcode_proc_destroy_timeout(p, 400);
            } else {
                wake_ui(mgr);
            }
        }
    }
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
        strcmp(mgr->selected_serial, serial) != 0 ||
        (mgr->stopping && strcmp(mgr->stopping_serial, serial) == 0)) {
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
                    mgr->device_switched || strcmp(mgr->selected_serial, serial) != 0 ||
                    (mgr->stopping && strcmp(mgr->stopping_serial, serial) == 0);
        bool need_lc = mgr->logcat_dirty || mgr->logcat_exited ||
                       logcat_pid_poll_due_locked(mgr, mcode_now_mono());
        int cur_hw = mgr->viewport_hint_w;
        int cur_hh = mgr->viewport_hint_h;
        mcode_mutex_unlock(&mgr->mu);
        if (stop) break;
        if (need_lc) sync_logcat_stream(mgr);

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
        while (!mgr->shutdown && !mgr->active && !mgr->refresh_requested &&
               !mgr->logcat_dirty && !mgr->stopping) {
            (void)mcode_cond_timedwait_ms(&mgr->cond, &mgr->mu, 500);
        }
        if (mgr->shutdown) {
            mcode_mutex_unlock(&mgr->mu);
            break;
        }
        bool need_lc_pre = mgr->logcat_dirty || mgr->logcat_exited ||
                           logcat_pid_poll_due_locked(mgr, mcode_now_mono());
        if (!mgr->active && !mgr->refresh_requested && !mgr->stopping) {
            mcode_mutex_unlock(&mgr->mu);
            if (need_lc_pre) sync_logcat_stream(mgr);
            continue;
        }

        double now = mcode_now_mono();
        double discover_interval = mgr->stopping ? 0.5
                                                 : (mgr->launching ? 1.0
                                                                   : (mgr->connected ? 4.0 : 2.5));
        bool need_discover = mgr->refresh_requested ||
                             mgr->last_discover_at <= 0.0 ||
                             (now - mgr->last_discover_at) >= discover_interval;
        if (need_discover) {
            mgr->refresh_requested = false;
            mgr->refreshing = true;
        }

        bool stopping_sel = mgr->stopping && mgr->selected_serial[0] != '\0' &&
                            strcmp(mgr->stopping_serial, mgr->selected_serial) == 0;
        bool can_capture = mgr->active && !mgr->paused && mgr->has_adb && mgr->connected &&
                           mgr->selected_serial[0] != '\0' && !stopping_sel;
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
            bool stopping_now = mgr->stopping && mgr->selected_serial[0] != '\0' &&
                                strcmp(mgr->stopping_serial, mgr->selected_serial) == 0;
            can_capture = !mgr->shutdown && mgr->active && !mgr->paused &&
                          mgr->has_adb && mgr->connected && mgr->selected_serial[0] != '\0' &&
                          !stopping_now;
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
        if (need_lc_pre || need_discover) {
            sync_logcat_stream(mgr);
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
            sleep_ms = (mgr->launching || mgr->stopping) ? 350 : 500;
            mcode_mutex_unlock(&mgr->mu);
        }

        mcode_mutex_lock(&mgr->mu);
        if (!mgr->shutdown && !mgr->refresh_requested && !mgr->device_switched &&
            !mgr->logcat_dirty) {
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
        bool is_sel = (cmd.serial[0] && strcmp(mgr->selected_serial, cmd.serial) == 0);
        int gport = is_sel ? mgr->grpc_port : 0;
        char gtoken[256] = "";
        if (is_sel) snprintf(gtoken, sizeof gtoken, "%s", mgr->grpc_token);
        mcode_mutex_unlock(&mgr->mu);

        if (!cmd.serial[0]) continue;

        if (cmd.kind == ANDROID_CMD_STOP_EMU) {
            if (is_sel) drop_grpc_input_conn(mgr, &in_conn, &in_port, in_token);
            if (cmd.arg > 0) {
                mcode_mutex_lock(&mgr->mu);
                bool still_stopping = !mgr->shutdown && mgr->stopping &&
                                      strcmp(mgr->stopping_serial, cmd.serial) == 0;
                mcode_mutex_unlock(&mgr->mu);
                if (!still_stopping) continue;
            }
            if (gport <= 0) {
                mcode_android_grpc_endpoint ep;
                if (mcode_android_grpc_find_endpoint(cmd.serial, &ep)) {
                    gport = ep.port;
                    snprintf(gtoken, sizeof gtoken, "%s", ep.token);
                } else {
                    mcode_mutex_lock(&mgr->mu);
                    gport = find_launched_grpc_port_locked(mgr, cmd.serial);
                    mcode_mutex_unlock(&mgr->mu);
                }
            }
            if (cmd.arg == 0) {
                bool ok = false;
                if (gport > 0) {
                    ok = mcode_android_grpc_shutdown_vm(gport, gtoken);
                    if (ok) {
                        mcode_mutex_lock(&mgr->mu);
                        if (mgr->stopping && strcmp(mgr->stopping_serial, cmd.serial) == 0) {
                            mgr->stop_used_grpc = true;
                        }
                        mcode_mutex_unlock(&mgr->mu);
                    }
                }
                if (!ok && adb_path[0]) {
                    int ec = -1;
                    const char *argv[] = { adb_path, "-s", cmd.serial, "emu", "kill", NULL };
                    (void)run_proc_cancellable(mgr, false, argv, false, 4096, 4000, &ec, NULL, NULL);
                }
            } else if (cmd.arg == 1) {
                /* Headless emulator gRPC shutdown can stall in sigsuspend; fall back to adb + SIGTERM. */
                mcode_mutex_lock(&mgr->mu);
                bool try_adb = mgr->stopping && strcmp(mgr->stopping_serial, cmd.serial) == 0 &&
                               mgr->stop_used_grpc;
#ifndef _WIN32
                (void)signal_launched_slot_for_serial_locked(mgr, cmd.serial, gport, false);
#endif
                mcode_mutex_unlock(&mgr->mu);
                if (try_adb && adb_path[0]) {
                    int ec = -1;
                    const char *argv[] = { adb_path, "-s", cmd.serial, "emu", "kill", NULL };
                    (void)run_proc_cancellable(mgr, false, argv, false, 4096, 4000, &ec, NULL, NULL);
                }
            } else {
                /* Final escalation: force-kill stalled emulator process / VM. */
                mcode_mutex_lock(&mgr->mu);
                bool killed_launched = signal_launched_slot_for_serial_locked(
                    mgr, cmd.serial, gport, true);
                mcode_mutex_unlock(&mgr->mu);
                if (!killed_launched && gport > 0) {
                    (void)mcode_android_grpc_terminate_vm(gport, gtoken);
                }
            }
            mcode_mutex_lock(&mgr->mu);
            mgr->refresh_requested = true;
            mcode_cond_broadcast(&mgr->cond);
            mcode_mutex_unlock(&mgr->mu);
            continue;
        }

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

/* ---- Async APK / XAPK Install Worker ---- */

static const char *path_basename(const char *path) {
    if (!path) return "";
    const char *s1 = strrchr(path, '/');
    const char *s2 = strrchr(path, '\\');
    const char *s = (s2 && (!s1 || s2 > s1)) ? s2 : s1;
    return s ? (s + 1) : path;
}

static bool path_has_ext_icase(const char *path, const char *ext) {
    if (!path || !ext) return false;
    const char *base = path_basename(path);
    const char *dot = strrchr(base, '.');
    if (!dot || dot == base) return false;
    dot++;
    while (*dot && *ext) {
        if (tolower((unsigned char)*dot) != tolower((unsigned char)*ext)) return false;
        dot++;
        ext++;
    }
    return *dot == '\0' && *ext == '\0';
}

static bool join_root_rel(const char *root, size_t root_len, const char *rel,
                          char *out, size_t cap) {
    int n = snprintf(out, cap, "%.*s/%s", (int)root_len, root, rel);
    return n > 0 && (size_t)n < cap;
}

static bool file_contains_android_gradle_marker(const char *path) {
    enum { MAX_PROBE_BYTES = 65536 };
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char *buf = (char *)malloc(MAX_PROBE_BYTES + 1);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t n = fread(buf, 1, MAX_PROBE_BYTES, f);
    fclose(f);
    buf[n] = '\0';

    static const char *const k_markers[] = {
        "com.android.application",
        "com.android.library",
        "com.android.dynamic-feature",
        "com.android.test",
        "com.android.kotlin.multiplatform.library",
        "com.android.tools.build",
    };
    bool found = false;
    for (size_t i = 0; i < sizeof k_markers / sizeof k_markers[0]; ++i) {
        if (strstr(buf, k_markers[i]) != NULL) {
            found = true;
            break;
        }
    }
    free(buf);
    return found;
}

static mcode_android_project_kind package_json_android_kind(const char *path) {
    enum { MAX_PKG_BYTES = 262144 };
    FILE *f = fopen(path, "rb");
    if (!f) return MCODE_ANDROID_PROJ_NONE;
    char *buf = (char *)malloc(MAX_PKG_BYTES + 1);
    if (!buf) {
        fclose(f);
        return MCODE_ANDROID_PROJ_NONE;
    }
    size_t n = fread(buf, 1, MAX_PKG_BYTES, f);
    fclose(f);
    buf[n] = '\0';

    yyjson_doc *doc = yyjson_read(buf, n, 0);
    free(buf);
    if (!doc) return MCODE_ANDROID_PROJ_NONE;

    yyjson_val *root = yyjson_doc_get_root(doc);
    bool has_expo = false, has_rn = false, has_cap = false;
    if (yyjson_is_obj(root)) {
        static const char *const k_dep_sections[] = { "dependencies", "devDependencies" };
        for (size_t si = 0; si < sizeof k_dep_sections / sizeof k_dep_sections[0]; ++si) {
            yyjson_val *deps = yyjson_obj_get(root, k_dep_sections[si]);
            if (!yyjson_is_obj(deps)) continue;
            if (yyjson_obj_get(deps, "expo") != NULL) has_expo = true;
            if (yyjson_obj_get(deps, "react-native") != NULL) has_rn = true;
            if (yyjson_obj_get(deps, "@capacitor/android") != NULL) has_cap = true;
        }
    }
    yyjson_doc_free(doc);
    if (has_expo) return MCODE_ANDROID_PROJ_EXPO;
    if (has_rn) return MCODE_ANDROID_PROJ_REACT_NATIVE;
    if (has_cap) return MCODE_ANDROID_PROJ_CAPACITOR;
    return MCODE_ANDROID_PROJ_NONE;
}

static size_t trim_root_len(const char *root) {
    size_t len = strlen(root);
    while (len > 1 && (root[len - 1] == '/' || root[len - 1] == '\\')) {
        --len;
    }
    return len;
}

mcode_android_project_kind mcode_android_detect_project(const char *root) {
    if (!root || !root[0] || !path_is_dir(root)) return MCODE_ANDROID_PROJ_NONE;

    size_t root_len = trim_root_len(root);
    char probe[2048];

    /* 1. Framework wrappers first so Flutter / Expo / RN / Capacitor aren't misclassified as plain Gradle */
    if (join_root_rel(root, root_len, "pubspec.yaml", probe, sizeof probe) &&
        path_is_file(probe)) {
        static const char *const k_flutter_android[] = {
            "android/app/src/main/AndroidManifest.xml",
            "android/src/main/AndroidManifest.xml",
            "android/AndroidManifest.xml",
            "android/build.gradle",
            "android/build.gradle.kts",
            "android/settings.gradle",
            "android/settings.gradle.kts",
        };
        for (size_t i = 0; i < sizeof k_flutter_android / sizeof k_flutter_android[0]; ++i) {
            if (join_root_rel(root, root_len, k_flutter_android[i], probe, sizeof probe) &&
                path_is_file(probe)) {
                return MCODE_ANDROID_PROJ_FLUTTER;
            }
        }
    }

    if (join_root_rel(root, root_len, "package.json", probe, sizeof probe) &&
        path_is_file(probe)) {
        mcode_android_project_kind pkg_kind = package_json_android_kind(probe);
        if (pkg_kind != MCODE_ANDROID_PROJ_NONE) return pkg_kind;
    }

    /* 2. Native Android / KMP / CMP / generic Gradle probes */
    static const char *const k_direct_files[] = {
        "AndroidManifest.xml",
        "src/main/AndroidManifest.xml",
        "src/androidMain/AndroidManifest.xml",
        "app/src/main/AndroidManifest.xml",
        "android/app/src/main/AndroidManifest.xml",
        "android/src/main/AndroidManifest.xml",
        "android/AndroidManifest.xml",
        "android/build.gradle",
        "android/build.gradle.kts",
        "android/settings.gradle",
        "android/settings.gradle.kts",
        "androidApp/src/main/AndroidManifest.xml",
        "composeApp/src/androidMain/AndroidManifest.xml",
        "src-tauri/gen/android/app/src/main/AndroidManifest.xml",
    };
    for (size_t i = 0; i < sizeof k_direct_files / sizeof k_direct_files[0]; ++i) {
        if (join_root_rel(root, root_len, k_direct_files[i], probe, sizeof probe) &&
            path_is_file(probe)) {
            return MCODE_ANDROID_PROJ_GRADLE;
        }
    }

    static const char *const k_gradle_files[] = {
        "build.gradle",
        "build.gradle.kts",
        "app/build.gradle",
        "app/build.gradle.kts",
        "gradle/libs.versions.toml",
    };
    for (size_t i = 0; i < sizeof k_gradle_files / sizeof k_gradle_files[0]; ++i) {
        if (join_root_rel(root, root_len, k_gradle_files[i], probe, sizeof probe) &&
            path_is_file(probe) &&
            file_contains_android_gradle_marker(probe)) {
            return MCODE_ANDROID_PROJ_GRADLE;
        }
    }

    /* Multi-module Gradle roots with custom module names (e.g. mobile/, wear/, tv/) */
    static const char *const k_gradle_roots[] = {
        "settings.gradle",
        "settings.gradle.kts",
        "build.gradle",
        "build.gradle.kts",
    };
    bool is_gradle_root = false;
    for (size_t i = 0; i < sizeof k_gradle_roots / sizeof k_gradle_roots[0]; ++i) {
        if (join_root_rel(root, root_len, k_gradle_roots[i], probe, sizeof probe) &&
            path_is_file(probe)) {
            is_gradle_root = true;
            break;
        }
    }
    if (is_gradle_root) {
        char base_dir[2048];
        if (root_len < sizeof base_dir) {
            memcpy(base_dir, root, root_len);
            base_dir[root_len] = '\0';
            char subdirs[64][64];
            int nsub = list_subdirs(base_dir, subdirs, 64);
            static const char *const k_sub_manifests[] = {
                "src/main/AndroidManifest.xml",
                "src/androidMain/AndroidManifest.xml",
                "AndroidManifest.xml",
            };
            for (int i = 0; i < nsub; ++i) {
                const char *sd = subdirs[i];
                if (strcmp(sd, "build") == 0 || strcmp(sd, "gradle") == 0 ||
                    strcmp(sd, "node_modules") == 0 || strcmp(sd, "dist") == 0 ||
                    strcmp(sd, "target") == 0 || strcmp(sd, "out") == 0) {
                    continue;
                }
                for (size_t mi = 0; mi < sizeof k_sub_manifests / sizeof k_sub_manifests[0]; ++mi) {
                    int n = snprintf(probe, sizeof probe, "%s/%s/%s",
                                     base_dir, sd, k_sub_manifests[mi]);
                    if (n > 0 && (size_t)n < sizeof probe && path_is_file(probe)) {
                        return MCODE_ANDROID_PROJ_GRADLE;
                    }
                }
            }
        }
    }

    return MCODE_ANDROID_PROJ_NONE;
}

bool mcode_android_is_project_dir(const char *root) {
    return mcode_android_detect_project(root) != MCODE_ANDROID_PROJ_NONE;
}

static bool is_ident_char(unsigned char c) {
    return isalnum(c) || c == '_';
}

static bool is_valid_android_app_id(const char *s) {
    if (!s || !s[0]) return false;
    size_t len = strlen(s);
    if (len >= 256) return false;
    if (!isalpha((unsigned char)s[0]) && s[0] != '_') return false;
    if (s[len - 1] == '.') return false;
    bool has_dot = false;
    bool prev_dot = false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c == '.') {
            if (prev_dot) return false;
            has_dot = true;
            prev_dot = true;
        } else if (isalnum(c) || c == '_') {
            prev_dot = false;
        } else {
            return false;
        }
    }
    return has_dot;
}

static bool is_valid_app_id_suffix(const char *s) {
    if (!s || !s[0]) return false;
    size_t len = strlen(s);
    if (len >= 96 || s[len - 1] == '.') return false;
    bool prev_dot = false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c == '.') {
            if (prev_dot) return false;
            prev_dot = true;
        } else if (isalnum(c) || c == '_') {
            prev_dot = false;
        } else {
            return false;
        }
    }
    return true;
}

static bool read_output_metadata_app_id(const char *path, char *out, size_t cap) {
    enum { MAX_META_BYTES = 65536 };
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char *buf = (char *)malloc(MAX_META_BYTES + 1);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t n = fread(buf, 1, MAX_META_BYTES, f);
    fclose(f);
    buf[n] = '\0';

    yyjson_doc *doc = yyjson_read(buf, n, 0);
    free(buf);
    if (!doc) return false;

    bool ok = false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *aid = yyjson_is_obj(root) ? yyjson_obj_get(root, "applicationId") : NULL;
    const char *s = yyjson_is_str(aid) ? yyjson_get_str(aid) : NULL;
    if (s && is_valid_android_app_id(s)) {
        snprintf(out, cap, "%s", s);
        ok = true;
    }
    yyjson_doc_free(doc);
    return ok;
}

static bool extract_gradle_quoted_prop(const char *text, const char *end, const char *key,
                                       bool skip_c_comments, char *out, size_t cap) {
    size_t klen = strlen(key);
    const char *p = text;
    while (p < end) {
        if (skip_c_comments && p + 1 < end && p[0] == '/' && p[1] == '/') {
            while (p < end && *p != '\n') ++p;
            continue;
        }
        if (skip_c_comments && p + 1 < end && p[0] == '/' && p[1] == '*') {
            p += 2;
            while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) ++p;
            if (p + 1 < end) p += 2;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            char quote = *p++;
            while (p < end && *p != quote && *p != '\n' && *p != '\r') {
                if (*p == '\\' && p + 1 < end) ++p;
                ++p;
            }
            if (p < end && *p == quote) ++p;
            continue;
        }
        if ((size_t)(end - p) >= klen && memcmp(p, key, klen) == 0 &&
            (p == text || !is_ident_char((unsigned char)p[-1])) &&
            (p + klen == end || !is_ident_char((unsigned char)p[klen]))) {
            const char *q = p + klen;
            while (q < end && (*q == ' ' || *q == '\t')) ++q;
            if (q < end && *q == '=') {
                ++q;
                while (q < end && (*q == ' ' || *q == '\t')) ++q;
            }
            if (q < end && (*q == '"' || *q == '\'')) {
                char quote = *q++;
                const char *val_start = q;
                while (q < end && *q != quote && *q != '\n' && *q != '\r') ++q;
                if (q < end && *q == quote) {
                    size_t vlen = (size_t)(q - val_start);
                    if (vlen > 0 && vlen < cap) {
                        memcpy(out, val_start, vlen);
                        out[vlen] = '\0';
                        return true;
                    }
                }
            }
            p += klen;
            continue;
        }
        ++p;
    }
    return false;
}

static bool extract_gradle_debug_suffix(const char *text, const char *end,
                                        char *out, size_t cap) {
    const char *p = text;
    while (p < end) {
        if (p + 1 < end && p[0] == '/' && p[1] == '/') {
            while (p < end && *p != '\n') ++p;
            continue;
        }
        if (p + 1 < end && p[0] == '/' && p[1] == '*') {
            p += 2;
            while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) ++p;
            if (p + 1 < end) p += 2;
            continue;
        }
        const char *brace = NULL;
        size_t rem = (size_t)(end - p);
        if (rem >= 5 && memcmp(p, "debug", 5) == 0 &&
            (p == text || !is_ident_char((unsigned char)p[-1])) &&
            (p + 5 == end || !is_ident_char((unsigned char)p[5]))) {
            const char *q = p + 5;
            while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) ++q;
            if (q < end && *q == '{') brace = q;
        } else if ((rem >= 18 && (memcmp(p, "getByName(\"debug\")", 18) == 0 ||
                                  memcmp(p, "getByName('debug')", 18) == 0)) ||
                   (rem >= 14 && (memcmp(p, "named(\"debug\")", 14) == 0 ||
                                  memcmp(p, "named('debug')", 14) == 0))) {
            const char *q = p;
            while (q < end && *q != '{' && *q != '\n') ++q;
            if (q < end && *q == '{') brace = q;
        }
        if (brace) {
            int depth = 1;
            const char *q = brace + 1;
            while (q < end && depth > 0) {
                if (*q == '{') depth++;
                else if (*q == '}') depth--;
                ++q;
            }
            if (extract_gradle_quoted_prop(brace + 1, q, "applicationIdSuffix", true, out, cap) &&
                is_valid_app_id_suffix(out)) {
                return true;
            }
            p = q;
            continue;
        }
        ++p;
    }
    return false;
}

static bool read_gradle_app_id(const char *path, char *out, size_t cap) {
    enum { MAX_GRADLE_BYTES = 65536 };
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char *buf = (char *)malloc(MAX_GRADLE_BYTES + 1);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t n = fread(buf, 1, MAX_GRADLE_BYTES, f);
    fclose(f);
    buf[n] = '\0';

    char base_id[256] = "";
    bool found = extract_gradle_quoted_prop(buf, buf + n, "applicationId", true, base_id, sizeof base_id) &&
                 is_valid_android_app_id(base_id);
    if (!found) {
        found = extract_gradle_quoted_prop(buf, buf + n, "namespace", true, base_id, sizeof base_id) &&
                is_valid_android_app_id(base_id);
    }
    if (found) {
        char suffix[96] = "";
        if (extract_gradle_debug_suffix(buf, buf + n, suffix, sizeof suffix)) {
            char combined[360];
            snprintf(combined, sizeof combined, "%s%s", base_id, suffix);
            if (is_valid_android_app_id(combined)) {
                snprintf(out, cap, "%s", combined);
                free(buf);
                return true;
            }
        }
        snprintf(out, cap, "%s", base_id);
    }
    free(buf);
    return found;
}

static bool read_manifest_package_id(const char *path, char *out, size_t cap) {
    enum { MAX_XML_BYTES = 32768 };
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char *buf = (char *)malloc(MAX_XML_BYTES + 1);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t n = fread(buf, 1, MAX_XML_BYTES, f);
    fclose(f);
    buf[n] = '\0';

    bool found = false;
    const char *m = strstr(buf, "<manifest");
    if (m) {
        const char *tag_end = strchr(m, '>');
        if (!tag_end) tag_end = buf + n;
        char pkg[256] = "";
        if (extract_gradle_quoted_prop(m, tag_end, "package", false, pkg, sizeof pkg) &&
            is_valid_android_app_id(pkg)) {
            snprintf(out, cap, "%s", pkg);
            found = true;
        }
    }
    free(buf);
    return found;
}

bool mcode_android_detect_app_id(const char *root, char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!root || !root[0] || !out || cap < 8 || !path_is_dir(root)) return false;

    size_t root_len = trim_root_len(root);
    char probe[2048];

    /* 1. Exact resolved debug applicationId from AGP output-metadata.json if present */
    static const char *const k_meta_paths[] = {
        "app/build/outputs/apk/debug/output-metadata.json",
        "androidApp/build/outputs/apk/debug/output-metadata.json",
        "composeApp/build/outputs/apk/debug/output-metadata.json",
        "android/app/build/outputs/apk/debug/output-metadata.json",
        "build/outputs/apk/debug/output-metadata.json",
    };
    for (size_t i = 0; i < sizeof k_meta_paths / sizeof k_meta_paths[0]; ++i) {
        if (join_root_rel(root, root_len, k_meta_paths[i], probe, sizeof probe) &&
            path_is_file(probe) &&
            read_output_metadata_app_id(probe, out, cap)) {
            return true;
        }
    }

    /* 2. Module Gradle build files (applicationId / namespace + debug applicationIdSuffix) */
    static const char *const k_gradle_paths[] = {
        "app/build.gradle.kts",
        "app/build.gradle",
        "androidApp/build.gradle.kts",
        "androidApp/build.gradle",
        "composeApp/build.gradle.kts",
        "composeApp/build.gradle",
        "android/app/build.gradle.kts",
        "android/app/build.gradle",
        "build.gradle.kts",
        "build.gradle",
    };
    for (size_t i = 0; i < sizeof k_gradle_paths / sizeof k_gradle_paths[0]; ++i) {
        if (join_root_rel(root, root_len, k_gradle_paths[i], probe, sizeof probe) &&
            path_is_file(probe) &&
            read_gradle_app_id(probe, out, cap)) {
            return true;
        }
    }

    /* 3. Legacy AndroidManifest.xml package attribute */
    static const char *const k_manifest_paths[] = {
        "app/src/main/AndroidManifest.xml",
        "androidApp/src/main/AndroidManifest.xml",
        "composeApp/src/androidMain/AndroidManifest.xml",
        "android/app/src/main/AndroidManifest.xml",
        "src/main/AndroidManifest.xml",
        "AndroidManifest.xml",
    };
    for (size_t i = 0; i < sizeof k_manifest_paths / sizeof k_manifest_paths[0]; ++i) {
        if (join_root_rel(root, root_len, k_manifest_paths[i], probe, sizeof probe) &&
            path_is_file(probe) &&
            read_manifest_package_id(probe, out, cap)) {
            return true;
        }
    }

    return false;
}

static bool str_needs_shell_quotes(const char *s, mcode_android_shell_kind shell) {
    if (!s || !s[0]) return true;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        unsigned char c = *p;
        if (isalnum(c) || c == '_' || c == '.' || c == '/' || c == ':' || c == '-') continue;
        if (shell != MCODE_ANDROID_SHELL_POSIX && c == '\\') continue;
        return true;
    }
    return false;
}

static void append_android_shell_arg(mcode_str *out, const char *s,
                                     mcode_android_shell_kind shell, bool force_quote) {
    if (!out || !s) return;
    if (!force_quote && !str_needs_shell_quotes(s, shell)) {
        mcode_str_append_cstr(out, s);
        return;
    }
    if (shell == MCODE_ANDROID_SHELL_CMD) {
        mcode_str_append(out, "\"", 1);
        for (const char *p = s; *p; ++p) {
            if (*p == '"') mcode_str_append(out, "\"\"", 2);
            else if (*p != '\r' && *p != '\n') mcode_str_append(out, p, 1);
        }
        mcode_str_append(out, "\"", 1);
    } else if (shell == MCODE_ANDROID_SHELL_POWERSHELL) {
        mcode_str_append(out, "'", 1);
        for (const char *p = s; *p; ++p) {
            if (*p == '\'') mcode_str_append(out, "''", 2);
            else if (*p != '\r' && *p != '\n') mcode_str_append(out, p, 1);
        }
        mcode_str_append(out, "'", 1);
    } else {
        mcode_str_append(out, "'", 1);
        for (const char *p = s; *p; ++p) {
            if (*p == '\'') mcode_str_append(out, "'\\''", 4);
            else if (*p != '\r' && *p != '\n') mcode_str_append(out, p, 1);
        }
        mcode_str_append(out, "'", 1);
    }
}

static void append_env_prefix(mcode_str *cmd, const char *key, const char *val,
                              mcode_android_shell_kind shell) {
    if (!cmd || !key || !val || !val[0]) return;
    if (shell == MCODE_ANDROID_SHELL_POWERSHELL) {
        mcode_str_append_cstr(cmd, "$env:");
        mcode_str_append_cstr(cmd, key);
        mcode_str_append_cstr(cmd, "=");
        append_android_shell_arg(cmd, val, shell, true);
        mcode_str_append_cstr(cmd, "; ");
    } else if (shell == MCODE_ANDROID_SHELL_CMD) {
        mcode_str_append_cstr(cmd, "set \"");
        mcode_str_append_cstr(cmd, key);
        mcode_str_append_cstr(cmd, "=");
        for (const char *p = val; *p; ++p) {
            if (*p != '"' && *p != '\r' && *p != '\n') mcode_str_append(cmd, p, 1);
        }
        mcode_str_append_cstr(cmd, "\" && ");
    } else {
        mcode_str_append_cstr(cmd, key);
        mcode_str_append_cstr(cmd, "=");
        append_android_shell_arg(cmd, val, shell, false);
        mcode_str_append_cstr(cmd, " ");
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool mcode_android_read_local_sdk_dir(const char *gradle_root, char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!gradle_root || !gradle_root[0] || !out || cap < 4) return false;
    size_t root_len = trim_root_len(gradle_root);
    char props_path[2048];
    if (!join_root_rel(gradle_root, root_len, "local.properties", props_path, sizeof props_path)) {
        return false;
    }
    FILE *f = fopen(props_path, "rb");
    if (!f) return false;
    char line[2048];
    bool found = false;
    while (fgets(line, sizeof line, f)) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#' || *p == '!' || *p == '\0' || *p == '\r' || *p == '\n') continue;
        if (strncmp(p, "sdk.dir", 7) != 0) continue;
        p += 7;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p != '=' && *p != ':') continue;
        ++p;
        while (*p == ' ' || *p == '\t') ++p;
        size_t len = strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == '\n' ||
                           p[len - 1] == ' ' || p[len - 1] == '\t')) {
            --len;
        }
        size_t o = 0;
        for (size_t i = 0; i < len && o + 1 < cap; ++i) {
            if (p[i] == '\\' && i + 1 < len) {
                if (p[i + 1] == 'u' && i + 5 < len) {
                    int h0 = hex_val(p[i + 2]), h1 = hex_val(p[i + 3]),
                        h2 = hex_val(p[i + 4]), h3 = hex_val(p[i + 5]);
                    if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                        unsigned int cp = (unsigned int)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                        if (cp < 0x80u) {
                            out[o++] = (char)cp;
                        } else if (cp < 0x800u && o + 2 < cap) {
                            out[o++] = (char)(0xC0u | (cp >> 6));
                            out[o++] = (char)(0x80u | (cp & 0x3Fu));
                        } else if (o + 3 < cap) {
                            out[o++] = (char)(0xE0u | (cp >> 12));
                            out[o++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                            out[o++] = (char)(0x80u | (cp & 0x3Fu));
                        }
                        i += 5;
                        continue;
                    }
                }
                ++i;
                out[o++] = p[i];
            } else {
                out[o++] = p[i];
            }
        }
        out[o] = '\0';
        if (out[0]) {
            trim_sdk_path(out, out, cap);
            found = out[0] != '\0';
        }
        break;
    }
    fclose(f);
    return found;
}

static bool dir_has_java_bin(const char *dir) {
    if (!dir || !dir[0]) return false;
    char clean[1024];
    trim_sdk_path(dir, clean, sizeof clean);
    if (!clean[0]) return false;
    char cand[2048];
#ifdef _WIN32
    int n = snprintf(cand, sizeof cand, "%s\\bin\\java.exe", clean);
#else
    int n = snprintf(cand, sizeof cand, "%s/bin/java", clean);
#endif
    return n > 0 && (size_t)n < sizeof cand && path_is_file(cand);
}

bool mcode_android_resolve_java_home(char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!out || cap < 4) return false;

    const char *env_jh = getenv("JAVA_HOME");
    if (dir_has_java_bin(env_jh)) {
        trim_sdk_path(env_jh, out, cap);
        return true;
    }
#ifdef __APPLE__
    static const char *const k_cands[] = {
        "/Applications/Android Studio.app/Contents/jbr/Contents/Home",
    };
    for (size_t i = 0; i < sizeof k_cands / sizeof k_cands[0]; ++i) {
        if (dir_has_java_bin(k_cands[i])) {
            snprintf(out, cap, "%s", k_cands[i]);
            return true;
        }
    }
#elif defined(_WIN32)
    const char *pf = getenv("ProgramFiles");
    if (pf && pf[0]) {
        char cand[1024];
        snprintf(cand, sizeof cand, "%s\\Android\\Android Studio\\jbr", pf);
        if (dir_has_java_bin(cand)) {
            snprintf(out, cap, "%s", cand);
            return true;
        }
    }
    if (dir_has_java_bin("C:\\Program Files\\Android\\Android Studio\\jbr")) {
        snprintf(out, cap, "C:\\Program Files\\Android\\Android Studio\\jbr");
        return true;
    }
#else
    static const char *const k_cands[] = {
        "/opt/android-studio/jbr",
        "/usr/local/android-studio/jbr",
    };
    for (size_t i = 0; i < sizeof k_cands / sizeof k_cands[0]; ++i) {
        if (dir_has_java_bin(k_cands[i])) {
            snprintf(out, cap, "%s", k_cands[i]);
            return true;
        }
    }
#endif
    return false;
}

static bool ascii_ends_with_icase(const char *s, const char *suffix) {
    if (!s || !suffix) return false;
    size_t sl = strlen(s), xl = strlen(suffix);
    if (xl > sl) return false;
    for (size_t i = 0; i < xl; ++i) {
        if (tolower((unsigned char)s[sl - xl + i]) != tolower((unsigned char)suffix[i])) {
            return false;
        }
    }
    return true;
}

static bool ascii_eq_icase(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

typedef struct {
    const char *preferred_abi;
    int best_score;
    char best_apk[2048];
    char best_app_id[256];
} apk_search_state;

static void scan_output_metadata_file(const char *dir, const char *meta_path,
                                      apk_search_state *st) {
    enum { MAX_META_BYTES = 131072 };
    FILE *f = fopen(meta_path, "rb");
    if (!f) return;
    char *buf = (char *)malloc(MAX_META_BYTES + 1);
    if (!buf) {
        fclose(f);
        return;
    }
    size_t n = fread(buf, 1, MAX_META_BYTES, f);
    fclose(f);
    buf[n] = '\0';

    yyjson_doc *doc = yyjson_read(buf, n, 0);
    free(buf);
    if (!doc) return;

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (yyjson_is_obj(root)) {
        yyjson_val *vn = yyjson_obj_get(root, "variantName");
        const char *vname = yyjson_is_str(vn) ? yyjson_get_str(vn) : NULL;
        int var_rank = 0;
        if (vname) {
            if (ascii_eq_icase(vname, "debug")) var_rank = 2;
            else if (ascii_ends_with_icase(vname, "debug")) var_rank = 1;
        }
        if (var_rank > 0) {
            yyjson_val *aid_v = yyjson_obj_get(root, "applicationId");
            const char *aid = yyjson_is_str(aid_v) ? yyjson_get_str(aid_v) : "";
            yyjson_val *elems = yyjson_obj_get(root, "elements");
            if (yyjson_is_arr(elems)) {
                size_t idx = 0, max = 0;
                yyjson_val *el = NULL;
                yyjson_arr_foreach(elems, idx, max, el) {
                    if (!yyjson_is_obj(el)) continue;
                    yyjson_val *of = yyjson_obj_get(el, "outputFile");
                    const char *outfile = yyjson_is_str(of) ? yyjson_get_str(of) : NULL;
                    if (!outfile || !outfile[0] || !ascii_ends_with_icase(outfile, ".apk")) continue;
                    if (strstr(outfile, "..") != NULL) continue;
                    char cand[2048];
                    int cn = snprintf(cand, sizeof cand, "%s/%s", dir, outfile);
                    if (cn <= 0 || (size_t)cn >= sizeof cand || !path_is_file(cand)) continue;

                    int abi_rank = 2; /* universal / no ABI filter */
                    yyjson_val *filters = yyjson_obj_get(el, "filters");
                    if (yyjson_is_arr(filters)) {
                        size_t fi = 0, fm = 0;
                        yyjson_val *flt = NULL;
                        bool has_abi = false;
                        bool matched_abi = false;
                        yyjson_arr_foreach(filters, fi, fm, flt) {
                            if (!yyjson_is_obj(flt)) continue;
                            yyjson_val *ft = yyjson_obj_get(flt, "filterType");
                            yyjson_val *fv = yyjson_obj_get(flt, "value");
                            const char *ft_s = yyjson_is_str(ft) ? yyjson_get_str(ft) : "";
                            const char *fv_s = yyjson_is_str(fv) ? yyjson_get_str(fv) : "";
                            if (ascii_eq_icase(ft_s, "ABI")) {
                                has_abi = true;
                                if (st->preferred_abi && st->preferred_abi[0] &&
                                    ascii_eq_icase(fv_s, st->preferred_abi)) {
                                    matched_abi = true;
                                }
                            }
                        }
                        if (has_abi) abi_rank = matched_abi ? 3 : 1;
                    }

                    int score = var_rank * 10 + abi_rank;
                    if (score > st->best_score) {
                        st->best_score = score;
                        snprintf(st->best_apk, sizeof st->best_apk, "%s", cand);
                        st->best_app_id[0] = '\0';
                        if (aid && is_valid_android_app_id(aid)) {
                            snprintf(st->best_app_id, sizeof st->best_app_id, "%s", aid);
                        }
                    }
                }
            }
        }
    }
    yyjson_doc_free(doc);
}

static void walk_apk_dir(const char *dir, int depth, apk_search_state *st) {
    if (!dir || !dir[0] || depth > 6 || !path_is_dir(dir)) return;

    /* Check output-metadata.json in this directory first */
    {
        char meta[2048];
        int n = snprintf(meta, sizeof meta, "%s/output-metadata.json", dir);
        if (n > 0 && (size_t)n < sizeof meta && path_is_file(meta)) {
            scan_output_metadata_file(dir, meta, st);
        }
    }

#ifdef _WIN32
    char pattern[2048];
    int pn = snprintf(pattern, sizeof pattern, "%s\\*", dir);
    if (pn <= 0 || (size_t)pn >= sizeof pattern) return;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char *name = fd.cFileName;
        if (name[0] == '.') continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if (ascii_eq_icase(name, "androidTest")) continue;
            char *sub = (char *)malloc(2048);
            if (sub) {
                int sn = snprintf(sub, 2048, "%s/%s", dir, name);
                if (sn > 0 && sn < 2048) walk_apk_dir(sub, depth + 1, st);
                free(sub);
            }
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.') continue;
        if (ascii_eq_icase(name, "androidTest")) continue;
        char *sub = (char *)malloc(2048);
        if (!sub) continue;
        int sn = snprintf(sub, 2048, "%s/%s", dir, name);
        if (sn > 0 && sn < 2048 && path_is_dir(sub)) {
            walk_apk_dir(sub, depth + 1, st);
        }
        free(sub);
    }
    closedir(d);
#endif
}

bool mcode_android_find_debug_apk(const char *gradle_root, const char *module,
                                  const char *preferred_abi,
                                  char *apk_out, size_t apk_cap,
                                  char *app_id_out, size_t app_id_cap) {
    if (apk_out && apk_cap > 0) apk_out[0] = '\0';
    if (app_id_out && app_id_cap > 0) app_id_out[0] = '\0';
    if (!gradle_root || !gradle_root[0] || !apk_out || apk_cap < 8 || !path_is_dir(gradle_root)) {
        return false;
    }

    size_t root_len = trim_root_len(gradle_root);
    apk_search_state *st = (apk_search_state *)calloc(1, sizeof *st);
    if (!st) return false;
    st->preferred_abi = preferred_abi;

    char apk_dir[2048];
    if (module && module[0]) {
        /* Convert Gradle module path like ":features:mobile" -> "features/mobile" */
        char mod_rel[512];
        size_t o = 0;
        const char *p = module;
        while (*p == ':') ++p;
        for (; *p && o + 1 < sizeof mod_rel; ++p) {
            mod_rel[o++] = (*p == ':') ? '/' : *p;
        }
        mod_rel[o] = '\0';
        int n = snprintf(apk_dir, sizeof apk_dir, "%.*s/%s/build/outputs/apk",
                         (int)root_len, gradle_root, mod_rel);
        if (n > 0 && (size_t)n < sizeof apk_dir) walk_apk_dir(apk_dir, 0, st);
    } else {
        static const char *const k_mod_apk_dirs[] = {
            "app/build/outputs/apk",
            "androidApp/build/outputs/apk",
            "composeApp/build/outputs/apk",
            "build/outputs/apk",
        };
        for (size_t i = 0; i < sizeof k_mod_apk_dirs / sizeof k_mod_apk_dirs[0]; ++i) {
            if (join_root_rel(gradle_root, root_len, k_mod_apk_dirs[i], apk_dir, sizeof apk_dir)) {
                walk_apk_dir(apk_dir, 0, st);
                if (st->best_score > 0) break;
            }
        }
    }

    bool found = (st->best_score > 0 && st->best_apk[0] != '\0');
    if (found) {
        snprintf(apk_out, apk_cap, "%s", st->best_apk);
        if (app_id_out && app_id_cap > 0 && st->best_app_id[0]) {
            snprintf(app_id_out, app_id_cap, "%s", st->best_app_id);
        }
    }
    free(st);
    return found;
}

bool mcode_android_parse_resolved_activity(const char *output, const char *app_id,
                                           char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!output || !app_id || !app_id[0] || !out || cap < 8) return false;
    size_t aid_len = strlen(app_id);

    const char *p = output;
    while (*p) {
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') ++eol;
        const char *s = p;
        const char *e = eol;
        while (s < e && (*s == ' ' || *s == '\t')) ++s;
        while (e > s && (e[-1] == ' ' || e[-1] == '\t')) --e;

        size_t len = (size_t)(e - s);
        if (len > aid_len + 1 && len < cap &&
            memcmp(s, app_id, aid_len) == 0 && s[aid_len] == '/') {
            const char *act = s + aid_len + 1;
            bool ok = true;
            for (const char *c = act; c < e; ++c) {
                unsigned char ch = (unsigned char)*c;
                if (!isalnum(ch) && ch != '_' && ch != '.' && ch != '$') {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                memcpy(out, s, len);
                out[len] = '\0';
                return true;
            }
        }
        p = (*eol) ? (eol + 1) : eol;
    }
    return false;
}

bool mcode_android_install_output_ok(const char *output) {
    if (!output || !output[0]) return false;
    /* Reject Failure [...] */
    const char *f = output;
    while ((f = strstr(f, "Failure")) != NULL) {
        const char *q = f + 7;
        while (*q == ' ' || *q == '\t') ++q;
        if (*q == '[') return false;
        f += 7;
    }
    /* Require word boundary around Success */
    const char *s = output;
    while ((s = strstr(s, "Success")) != NULL) {
        bool left_ok = (s == output) || !is_ident_char((unsigned char)s[-1]);
        bool right_ok = !is_ident_char((unsigned char)s[7]);
        if (left_ok && right_ok) return true;
        s += 7;
    }
    return false;
}

static bool str_contains_icase(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nl && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nl) return true;
    }
    return false;
}

bool mcode_android_launch_output_ok(const char *output) {
    if (!output) return false;
    if (str_contains_icase(output, "Error:") ||
        str_contains_icase(output, "Error type") ||
        str_contains_icase(output, "Exception")) {
        return false;
    }
    /* Check any "Status: <word>" line — only "ok" is acceptable */
    const char *p = output;
    while (*p) {
        if (tolower((unsigned char)p[0]) == 's' &&
            tolower((unsigned char)p[1]) == 't' &&
            tolower((unsigned char)p[2]) == 'a' &&
            tolower((unsigned char)p[3]) == 't' &&
            tolower((unsigned char)p[4]) == 'u' &&
            tolower((unsigned char)p[5]) == 's' &&
            p[6] == ':') {
            const char *q = p + 7;
            while (*q == ' ' || *q == '\t') ++q;
            const char *w = q;
            while (*q && !isspace((unsigned char)*q)) ++q;
            size_t wl = (size_t)(q - w);
            if (wl > 0 && !(wl == 2 && tolower((unsigned char)w[0]) == 'o' &&
                            tolower((unsigned char)w[1]) == 'k')) {
                return false;
            }
        }
        ++p;
    }
    return true;
}

bool mcode_android_build_run_cmd(const char *root, mcode_android_project_kind kind,
                                 const char *serial, const char *adb_path,
                                 const char *sdk_root, mcode_android_shell_kind shell,
                                 char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!root || !root[0] || kind == MCODE_ANDROID_PROJ_NONE || !out || cap < 32) return false;

    size_t root_len = trim_root_len(root);
    char probe[2048];
    mcode_str cmd;
    mcode_str_init(&cmd);

    append_env_prefix(&cmd, "ANDROID_HOME", sdk_root, shell);
    append_env_prefix(&cmd, "ANDROID_SDK_ROOT", sdk_root, shell);
    append_env_prefix(&cmd, "ANDROID_SERIAL", serial, shell);

    if (kind == MCODE_ANDROID_PROJ_FLUTTER) {
        mcode_str_append_cstr(&cmd, "flutter run");
        if (serial && serial[0]) {
            mcode_str_append_cstr(&cmd, " -d ");
            append_android_shell_arg(&cmd, serial, shell, false);
        }
    } else if (kind == MCODE_ANDROID_PROJ_REACT_NATIVE) {
        mcode_str_append_cstr(&cmd, "npx react-native run-android");
    } else if (kind == MCODE_ANDROID_PROJ_EXPO) {
        bool has_native_android = join_root_rel(root, root_len, "android", probe, sizeof probe) &&
                                  path_is_dir(probe);
        mcode_str_append_cstr(&cmd, has_native_android ? "npx expo run:android"
                                                       : "npx expo start --android");
    } else if (kind == MCODE_ANDROID_PROJ_CAPACITOR) {
        mcode_str_append_cstr(&cmd, "npx cap run android");
    } else {
        /* MCODE_ANDROID_PROJ_GRADLE */
        bool win_shell = (shell != MCODE_ANDROID_SHELL_POSIX);
        const char *wrap_rel = win_shell ? "gradlew.bat" : "gradlew";
        const char *sub_wrap_rel = win_shell ? "android/gradlew.bat" : "android/gradlew";
        bool has_root_wrap = join_root_rel(root, root_len, wrap_rel, probe, sizeof probe) &&
                             path_is_file(probe);
        bool has_root_gradle =
            (join_root_rel(root, root_len, "build.gradle", probe, sizeof probe) && path_is_file(probe)) ||
            (join_root_rel(root, root_len, "build.gradle.kts", probe, sizeof probe) && path_is_file(probe)) ||
            (join_root_rel(root, root_len, "settings.gradle", probe, sizeof probe) && path_is_file(probe)) ||
            (join_root_rel(root, root_len, "settings.gradle.kts", probe, sizeof probe) && path_is_file(probe));
        bool has_sub_wrap = !has_root_wrap && !has_root_gradle &&
                            join_root_rel(root, root_len, sub_wrap_rel, probe, sizeof probe) &&
                            path_is_file(probe);
        bool has_sub_gradle = !has_root_wrap && !has_root_gradle && !has_sub_wrap &&
                              ((join_root_rel(root, root_len, "android/build.gradle", probe, sizeof probe) && path_is_file(probe)) ||
                               (join_root_rel(root, root_len, "android/build.gradle.kts", probe, sizeof probe) && path_is_file(probe)) ||
                               (join_root_rel(root, root_len, "android/settings.gradle", probe, sizeof probe) && path_is_file(probe)) ||
                               (join_root_rel(root, root_len, "android/settings.gradle.kts", probe, sizeof probe) && path_is_file(probe)));

        if (has_root_wrap) {
            mcode_str_append_cstr(&cmd, shell == MCODE_ANDROID_SHELL_POWERSHELL
                                            ? ".\\gradlew.bat installDebug"
                                            : (shell == MCODE_ANDROID_SHELL_CMD
                                                   ? "gradlew.bat installDebug"
                                                   : "./gradlew installDebug"));
        } else if (has_sub_wrap) {
            mcode_str_append_cstr(&cmd, shell == MCODE_ANDROID_SHELL_POWERSHELL
                                            ? ".\\android\\gradlew.bat -p android installDebug"
                                            : (shell == MCODE_ANDROID_SHELL_CMD
                                                   ? "android\\gradlew.bat -p android installDebug"
                                                   : "./android/gradlew -p android installDebug"));
        } else if (has_sub_gradle) {
            mcode_str_append_cstr(&cmd, "gradle -p android installDebug");
        } else {
            mcode_str_append_cstr(&cmd, "gradle installDebug");
        }

        char app_id[256] = "";
        if (mcode_android_detect_app_id(root, app_id, sizeof app_id)) {
            const char *adb = (adb_path && adb_path[0]) ? adb_path : "adb";
            if (shell == MCODE_ANDROID_SHELL_POWERSHELL) {
                mcode_str_append_cstr(&cmd, "; if ($LASTEXITCODE -eq 0) { & ");
                append_android_shell_arg(&cmd, adb, shell, true);
            } else {
                mcode_str_append_cstr(&cmd, " && ");
                append_android_shell_arg(&cmd, adb, shell, false);
            }
            if (serial && serial[0]) {
                mcode_str_append_cstr(&cmd, " -s ");
                append_android_shell_arg(&cmd, serial, shell, false);
            }
            mcode_str_append_cstr(&cmd, " shell monkey -p ");
            mcode_str_append_cstr(&cmd, app_id);
            mcode_str_append_cstr(&cmd, " -c android.intent.category.LAUNCHER 1");
            if (shell == MCODE_ANDROID_SHELL_POWERSHELL) {
                mcode_str_append_cstr(&cmd, " }");
            }
        }
    }

    bool ok = cmd.len > 0 && cmd.len < cap;
    if (ok) {
        memcpy(out, cmd.data, cmd.len + 1);
    }
    mcode_str_free(&cmd);
    return ok;
}

static void detect_gradle_module_in(const char *gradle_root,
                                    char *module_out, size_t mod_cap) {
    if (!module_out || mod_cap == 0) return;
    module_out[0] = '\0';
    if (!gradle_root || !gradle_root[0]) return;

    size_t glen = trim_root_len(gradle_root);
    char probe[2048];
    static const char *const k_common_mods[] = { "app", "androidApp", "composeApp" };
    for (size_t i = 0; i < sizeof k_common_mods / sizeof k_common_mods[0]; ++i) {
        const char *m = k_common_mods[i];
        int n1 = snprintf(probe, sizeof probe, "%.*s/%s/build.gradle.kts", (int)glen, gradle_root, m);
        if (n1 > 0 && (size_t)n1 < sizeof probe && path_is_file(probe)) {
            snprintf(module_out, mod_cap, "%s", m);
            return;
        }
        int n2 = snprintf(probe, sizeof probe, "%.*s/%s/build.gradle", (int)glen, gradle_root, m);
        if (n2 > 0 && (size_t)n2 < sizeof probe && path_is_file(probe)) {
            snprintf(module_out, mod_cap, "%s", m);
            return;
        }
    }
    /* Custom single app module subdir (e.g. mobile/src/main/AndroidManifest.xml) */
    char subdirs[64][64];
    int nsub = list_subdirs(gradle_root, subdirs, 64);
    for (int i = 0; i < nsub; ++i) {
        const char *sd = subdirs[i];
        if (strcmp(sd, "build") == 0 || strcmp(sd, "gradle") == 0 ||
            strcmp(sd, "src") == 0 || strcmp(sd, "node_modules") == 0) {
            continue;
        }
        int n1 = snprintf(probe, sizeof probe, "%.*s/%s/src/main/AndroidManifest.xml",
                          (int)glen, gradle_root, sd);
        if (n1 > 0 && (size_t)n1 < sizeof probe && path_is_file(probe)) {
            snprintf(module_out, mod_cap, "%s", sd);
            return;
        }
        int n2 = snprintf(probe, sizeof probe, "%.*s/%s/src/androidMain/AndroidManifest.xml",
                          (int)glen, gradle_root, sd);
        if (n2 > 0 && (size_t)n2 < sizeof probe && path_is_file(probe)) {
            snprintf(module_out, mod_cap, "%s", sd);
            return;
        }
    }
}

static void detect_gradle_root_and_module(const char *project_root,
                                          char *gradle_root_out, size_t gr_cap,
                                          char *module_out, size_t mod_cap) {
    gradle_root_out[0] = '\0';
    module_out[0] = '\0';
    size_t plen = trim_root_len(project_root);
    char probe[2048];

    static const char *const k_root_markers[] = {
        "gradlew", "gradlew.bat", "build.gradle", "build.gradle.kts",
        "settings.gradle", "settings.gradle.kts"
    };
    bool root_is_gradle = false;
    for (size_t i = 0; i < sizeof k_root_markers / sizeof k_root_markers[0]; ++i) {
        if (join_root_rel(project_root, plen, k_root_markers[i], probe, sizeof probe) &&
            path_is_file(probe)) {
            root_is_gradle = true;
            break;
        }
    }
    if (!root_is_gradle &&
        join_root_rel(project_root, plen, "android", probe, sizeof probe) &&
        path_is_dir(probe)) {
        snprintf(gradle_root_out, gr_cap, "%s", probe);
    } else {
        snprintf(gradle_root_out, gr_cap, "%.*s", (int)plen, project_root);
    }

    detect_gradle_module_in(gradle_root_out, module_out, mod_cap);
}

static void append_gradle_release_aab_cmd(mcode_str *cmd, const char *gradle_dir,
                                          bool in_android_subdir, const char *module,
                                          const char *sdk_root, const char *java_home,
                                          mcode_android_shell_kind shell,
                                          bool env_already_emitted) {
    char task[192];
    if (module && module[0]) {
        snprintf(task, sizeof task, ":%s:bundleRelease", module);
    } else {
        snprintf(task, sizeof task, "bundleRelease");
    }

    bool win_shell = (shell != MCODE_ANDROID_SHELL_POSIX);
    char probe[2048];
    size_t glen = trim_root_len(gradle_dir);
    bool has_wrap = join_root_rel(gradle_dir, glen,
                                  win_shell ? "gradlew.bat" : "gradlew",
                                  probe, sizeof probe) &&
                    path_is_file(probe);
    const char *inv = has_wrap
        ? (shell == MCODE_ANDROID_SHELL_POWERSHELL
               ? ".\\gradlew.bat "
               : (shell == MCODE_ANDROID_SHELL_CMD
                      ? "gradlew.bat "
                      : "sh ./gradlew "))
        : "gradle ";

    if (!in_android_subdir) {
        if (!env_already_emitted) {
            append_env_prefix(cmd, "ANDROID_HOME", sdk_root, shell);
            append_env_prefix(cmd, "ANDROID_SDK_ROOT", sdk_root, shell);
            append_env_prefix(cmd, "JAVA_HOME", java_home, shell);
        }
        mcode_str_append_cstr(cmd, inv);
        mcode_str_append_cstr(cmd, task);
        return;
    }

    if (shell == MCODE_ANDROID_SHELL_POWERSHELL) {
        if (!env_already_emitted) {
            append_env_prefix(cmd, "ANDROID_HOME", sdk_root, shell);
            append_env_prefix(cmd, "ANDROID_SDK_ROOT", sdk_root, shell);
            append_env_prefix(cmd, "JAVA_HOME", java_home, shell);
        }
        mcode_str_append_cstr(cmd, "Push-Location android; try { ");
        mcode_str_append_cstr(cmd, inv);
        mcode_str_append_cstr(cmd, task);
        mcode_str_append_cstr(cmd, " } finally { Pop-Location }");
    } else if (shell == MCODE_ANDROID_SHELL_CMD) {
        if (!env_already_emitted) {
            append_env_prefix(cmd, "ANDROID_HOME", sdk_root, shell);
            append_env_prefix(cmd, "ANDROID_SDK_ROOT", sdk_root, shell);
            append_env_prefix(cmd, "JAVA_HOME", java_home, shell);
        }
        mcode_str_append_cstr(cmd, "cmd /c \"cd /d android && ");
        mcode_str_append_cstr(cmd, inv);
        mcode_str_append_cstr(cmd, task);
        mcode_str_append_cstr(cmd, "\"");
    } else {
        /* Subshell keeps interactive shell cwd unchanged and places env prefix on the inner command. */
        mcode_str_append_cstr(cmd, "(cd android && ");
        append_env_prefix(cmd, "ANDROID_HOME", sdk_root, shell);
        append_env_prefix(cmd, "ANDROID_SDK_ROOT", sdk_root, shell);
        append_env_prefix(cmd, "JAVA_HOME", java_home, shell);
        mcode_str_append_cstr(cmd, inv);
        mcode_str_append_cstr(cmd, task);
        mcode_str_append_cstr(cmd, ")");
    }
}

bool mcode_android_build_aab_cmd(const char *root, mcode_android_project_kind kind,
                                 const char *sdk_root, const char *java_home,
                                 mcode_android_shell_kind shell,
                                 char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!root || !root[0] || kind == MCODE_ANDROID_PROJ_NONE || !out || cap < 32) return false;

    size_t root_len = trim_root_len(root);
    char android_dir[2048];
    bool has_android_dir = join_root_rel(root, root_len, "android",
                                         android_dir, sizeof android_dir) &&
                           path_is_dir(android_dir);

    mcode_str cmd;
    mcode_str_init(&cmd);

    if (kind == MCODE_ANDROID_PROJ_FLUTTER) {
        append_env_prefix(&cmd, "ANDROID_HOME", sdk_root, shell);
        append_env_prefix(&cmd, "ANDROID_SDK_ROOT", sdk_root, shell);
        append_env_prefix(&cmd, "JAVA_HOME", java_home, shell);
        mcode_str_append_cstr(&cmd, "flutter build appbundle --release");
    } else if (kind == MCODE_ANDROID_PROJ_REACT_NATIVE) {
        if (has_android_dir) {
            char module[128] = "";
            detect_gradle_module_in(android_dir, module, sizeof module);
            append_gradle_release_aab_cmd(&cmd, android_dir, true, module,
                                          sdk_root, java_home, shell, false);
        } else {
            append_env_prefix(&cmd, "ANDROID_HOME", sdk_root, shell);
            append_env_prefix(&cmd, "ANDROID_SDK_ROOT", sdk_root, shell);
            append_env_prefix(&cmd, "JAVA_HOME", java_home, shell);
            mcode_str_append_cstr(&cmd, "npx react-native build-android --mode=release");
        }
    } else if (kind == MCODE_ANDROID_PROJ_EXPO) {
        if (has_android_dir) {
            char module[128] = "";
            detect_gradle_module_in(android_dir, module, sizeof module);
            append_gradle_release_aab_cmd(&cmd, android_dir, true, module,
                                          sdk_root, java_home, shell, false);
        } else {
            append_env_prefix(&cmd, "ANDROID_HOME", sdk_root, shell);
            append_env_prefix(&cmd, "ANDROID_SDK_ROOT", sdk_root, shell);
            append_env_prefix(&cmd, "JAVA_HOME", java_home, shell);
            mcode_str_append_cstr(&cmd, "npx eas build --platform android");
        }
    } else if (kind == MCODE_ANDROID_PROJ_CAPACITOR) {
        char module[128] = "";
        if (has_android_dir) {
            detect_gradle_module_in(android_dir, module, sizeof module);
        }
        if (shell == MCODE_ANDROID_SHELL_POWERSHELL) {
            append_env_prefix(&cmd, "ANDROID_HOME", sdk_root, shell);
            append_env_prefix(&cmd, "ANDROID_SDK_ROOT", sdk_root, shell);
            append_env_prefix(&cmd, "JAVA_HOME", java_home, shell);
            mcode_str_append_cstr(&cmd, "npx cap sync android; if ($LASTEXITCODE -eq 0) { ");
            append_gradle_release_aab_cmd(&cmd, android_dir, true, module,
                                          sdk_root, java_home, shell, true);
            mcode_str_append_cstr(&cmd, " }");
        } else if (shell == MCODE_ANDROID_SHELL_CMD) {
            append_env_prefix(&cmd, "ANDROID_HOME", sdk_root, shell);
            append_env_prefix(&cmd, "ANDROID_SDK_ROOT", sdk_root, shell);
            append_env_prefix(&cmd, "JAVA_HOME", java_home, shell);
            mcode_str_append_cstr(&cmd, "npx cap sync android && ");
            append_gradle_release_aab_cmd(&cmd, android_dir, true, module,
                                          sdk_root, java_home, shell, true);
        } else {
            mcode_str_append_cstr(&cmd, "npx cap sync android && ");
            append_gradle_release_aab_cmd(&cmd, android_dir, true, module,
                                          sdk_root, java_home, shell, false);
        }
    } else {
        char gradle_root[2048] = "";
        char module[128] = "";
        detect_gradle_root_and_module(root, gradle_root, sizeof gradle_root,
                                      module, sizeof module);
        bool in_sub = (strlen(gradle_root) > root_len);
        append_gradle_release_aab_cmd(&cmd, gradle_root, in_sub, module,
                                      sdk_root, java_home, shell, false);
    }

    bool ok = cmd.len > 0 && cmd.len < cap;
    if (ok) {
        memcpy(out, cmd.data, cmd.len + 1);
    }
    mcode_str_free(&cmd);
    return ok;
}

typedef struct {
    int best_tier;
    int64_t best_mtime;
    char best_aab[2048];
} aab_search_state;

static void walk_aab_dir(const char *dir, const char *parent_name, int depth,
                         aab_search_state *st) {
    if (!dir || !dir[0] || depth > 4 || !path_is_dir(dir)) return;

#ifdef _WIN32
    char pattern[2048];
    int pn = snprintf(pattern, sizeof pattern, "%s\\*", dir);
    if (pn <= 0 || (size_t)pn >= sizeof pattern) return;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char *name = fd.cFileName;
        if (name[0] == '.') continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if (ascii_eq_icase(name, "androidTest") ||
                ascii_eq_icase(name, "debug") ||
                ascii_ends_with_icase(name, "debug")) {
                continue;
            }
            char *sub = (char *)malloc(2048);
            if (sub) {
                int sn = snprintf(sub, 2048, "%s/%s", dir, name);
                if (sn > 0 && sn < 2048) walk_aab_dir(sub, name, depth + 1, st);
                free(sub);
            }
        } else if (ascii_ends_with_icase(name, ".aab") &&
                   !str_contains_icase(name, "debug")) {
            int tier = 1;
            if (parent_name && ascii_eq_icase(parent_name, "release")) tier = 3;
            else if ((parent_name && str_contains_icase(parent_name, "release")) ||
                     str_contains_icase(name, "release")) tier = 2;
            int64_t mt = ((int64_t)fd.ftLastWriteTime.dwHighDateTime << 32) |
                         (int64_t)fd.ftLastWriteTime.dwLowDateTime;
            if (tier > st->best_tier || (tier == st->best_tier && mt > st->best_mtime)) {
                int fn = snprintf(st->best_aab, sizeof st->best_aab, "%s/%s", dir, name);
                if (fn > 0 && (size_t)fn < sizeof st->best_aab) {
                    st->best_tier = tier;
                    st->best_mtime = mt;
                }
            }
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.') continue;
        char *full = (char *)malloc(2048);
        if (!full) continue;
        int sn = snprintf(full, 2048, "%s/%s", dir, name);
        if (sn > 0 && sn < 2048) {
            struct stat sbuf;
            if (stat(full, &sbuf) == 0) {
                if (S_ISDIR(sbuf.st_mode)) {
                    if (!ascii_eq_icase(name, "androidTest") &&
                        !ascii_eq_icase(name, "debug") &&
                        !ascii_ends_with_icase(name, "debug")) {
                        walk_aab_dir(full, name, depth + 1, st);
                    }
                } else if (S_ISREG(sbuf.st_mode) &&
                           ascii_ends_with_icase(name, ".aab") &&
                           !str_contains_icase(name, "debug")) {
                    int tier = 1;
                    if (parent_name && ascii_eq_icase(parent_name, "release")) tier = 3;
                    else if ((parent_name && str_contains_icase(parent_name, "release")) ||
                             str_contains_icase(name, "release")) tier = 2;
#ifdef __APPLE__
                    int64_t mt = (int64_t)sbuf.st_mtimespec.tv_sec * 1000000000LL +
                                 (int64_t)sbuf.st_mtimespec.tv_nsec;
#else
                    int64_t mt = (int64_t)sbuf.st_mtim.tv_sec * 1000000000LL +
                                 (int64_t)sbuf.st_mtim.tv_nsec;
#endif
                    if (tier > st->best_tier || (tier == st->best_tier && mt > st->best_mtime)) {
                        snprintf(st->best_aab, sizeof st->best_aab, "%s", full);
                        st->best_tier = tier;
                        st->best_mtime = mt;
                    }
                }
            }
        }
        free(full);
    }
    closedir(d);
#endif
}

bool mcode_android_find_release_aab(const char *project_root,
                                    char *aab_out, size_t aab_cap) {
    if (aab_out && aab_cap > 0) aab_out[0] = '\0';
    if (!project_root || !project_root[0] || !aab_out || aab_cap < 8 ||
        !path_is_dir(project_root)) {
        return false;
    }

    aab_search_state *st = (aab_search_state *)calloc(1, sizeof *st);
    if (!st) return false;

    size_t root_len = trim_root_len(project_root);
    char bundle_dir[2048];
    /* Flutter release bundle output location */
    if (join_root_rel(project_root, root_len, "build/app/outputs/bundle",
                      bundle_dir, sizeof bundle_dir)) {
        walk_aab_dir(bundle_dir, "", 0, st);
    }

    /* Native Gradle / RN / Expo / Capacitor bundle output locations */
    char gradle_root[2048] = "";
    char module[128] = "";
    detect_gradle_root_and_module(project_root, gradle_root, sizeof gradle_root,
                                  module, sizeof module);
    size_t glen = trim_root_len(gradle_root);
    if (module[0]) {
        int n = snprintf(bundle_dir, sizeof bundle_dir, "%.*s/%s/build/outputs/bundle",
                         (int)glen, gradle_root, module);
        if (n > 0 && (size_t)n < sizeof bundle_dir) {
            walk_aab_dir(bundle_dir, "", 0, st);
        }
    }
    static const char *const k_mod_bundle_dirs[] = {
        "app/build/outputs/bundle",
        "androidApp/build/outputs/bundle",
        "composeApp/build/outputs/bundle",
        "build/outputs/bundle",
    };
    for (size_t i = 0; i < sizeof k_mod_bundle_dirs / sizeof k_mod_bundle_dirs[0]; ++i) {
        if (join_root_rel(gradle_root, glen, k_mod_bundle_dirs[i],
                          bundle_dir, sizeof bundle_dir)) {
            walk_aab_dir(bundle_dir, "", 0, st);
        }
    }

    bool found = (st->best_tier > 0 && st->best_aab[0] != '\0');
    if (found) {
        snprintf(aab_out, aab_cap, "%s", st->best_aab);
    }
    free(st);
    return found;
}

bool mcode_android_is_package_path(const char *path) {
    return path_has_ext_icase(path, "apk") || path_has_ext_icase(path, "xapk");
}

mcode_android_media_kind mcode_android_media_kind_for_path(const char *path) {
    if (!path || !path[0]) return MCODE_ANDROID_MEDIA_NONE;
    static const char *const k_img_exts[] = {
        "png", "jpg", "jpeg", "webp", "gif", "bmp", "heic", "heif",
        "avif", "svg", "dng", "tif", "tiff"
    };
    static const char *const k_vid_exts[] = {
        "mp4", "mov", "mkv", "webm", "avi", "3gp", "m4v", "ts", "flv", "wmv"
    };
    static const char *const k_aud_exts[] = {
        "mp3", "wav", "m4a", "aac", "ogg", "opus", "flac", "amr", "mid", "midi", "wma"
    };
    for (size_t i = 0; i < sizeof k_img_exts / sizeof k_img_exts[0]; ++i) {
        if (path_has_ext_icase(path, k_img_exts[i])) return MCODE_ANDROID_MEDIA_IMAGE;
    }
    for (size_t i = 0; i < sizeof k_vid_exts / sizeof k_vid_exts[0]; ++i) {
        if (path_has_ext_icase(path, k_vid_exts[i])) return MCODE_ANDROID_MEDIA_VIDEO;
    }
    for (size_t i = 0; i < sizeof k_aud_exts / sizeof k_aud_exts[0]; ++i) {
        if (path_has_ext_icase(path, k_aud_exts[i])) return MCODE_ANDROID_MEDIA_AUDIO;
    }
    return MCODE_ANDROID_MEDIA_NONE;
}

const char *mcode_android_media_target_dir(mcode_android_media_kind kind) {
    switch (kind) {
        case MCODE_ANDROID_MEDIA_IMAGE: return "/sdcard/Pictures";
        case MCODE_ANDROID_MEDIA_VIDEO: return "/sdcard/Movies";
        case MCODE_ANDROID_MEDIA_AUDIO: return "/sdcard/Music";
        default: return NULL;
    }
}

static void free_media_list(char **paths, int count) {
    if (!paths) return;
    for (int i = 0; i < count; ++i) free(paths[i]);
    free(paths);
}

enum {
    XAPK_MAX_APKS = 64,
    XAPK_MAX_OBBS = 16,
};

typedef struct {
    char path[1024];
    char split_id[128];
    bool is_base;
} xapk_apk_entry;

typedef struct {
    char local_path[1024];
    char remote_rel[512];
} xapk_obb_entry;

typedef struct {
    xapk_apk_entry apks[XAPK_MAX_APKS];
    int apk_count;
    xapk_obb_entry obbs[XAPK_MAX_OBBS];
    int obb_count;
} xapk_bundle;

static bool xapk_resolve_safe_file(const char *tmp_dir, const char *rel,
                                   char *out, size_t out_cap) {
    if (!tmp_dir || !tmp_dir[0] || !mcode_rel_path_is_safe(rel)) return false;
    char norm[512];
    size_t rlen = strlen(rel);
    if (rlen == 0 || rlen >= sizeof norm) return false;
    for (size_t i = 0; i <= rlen; ++i) {
        norm[i] = (rel[i] == '\\') ? '/' : rel[i];
    }
    int n = snprintf(out, out_cap, "%s/%s", tmp_dir, norm);
    if (n <= 0 || (size_t)n >= out_cap) return false;

    size_t base_len = strlen(tmp_dir);
    char probe[1024];
    if ((size_t)n >= sizeof probe) return false;
    memcpy(probe, out, (size_t)n + 1);
    for (size_t i = base_len + 1; ; ++i) {
        if (probe[i] == '/' || probe[i] == '\0') {
            char saved = probe[i];
            probe[i] = '\0';
            if (mcode_file_is_symlink(probe)) return false;
            probe[i] = saved;
            if (saved == '\0') break;
        }
    }
    return path_exists(out) && !path_is_dir(out);
}

static bool xapk_sanitize_remote_obb_path(const char *raw, char *out, size_t cap) {
    if (!raw || !out || cap == 0) return false;
    while (*raw == '/') ++raw;
    if (!mcode_rel_path_is_safe(raw)) return false;
    if (strncmp(raw, "Android/obb/", 12) != 0) return false;
    if (!path_has_ext_icase(raw, "obb")) return false;
    size_t len = strlen(raw);
    if (len >= cap) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)raw[i];
        bool ok = isalnum(c) || c == '.' || c == '_' || c == '-' || c == '/';
        if (!ok) return false;
    }
    memcpy(out, raw, len + 1);
    return true;
}

static void xapk_add_apk(xapk_bundle *b, const char *full_path,
                         const char *split_id, bool is_base) {
    if (!b || !full_path || !full_path[0] || b->apk_count >= XAPK_MAX_APKS) return;
    for (int i = 0; i < b->apk_count; ++i) {
        if (strcmp(b->apks[i].path, full_path) == 0) {
            if (is_base) b->apks[i].is_base = true;
            return;
        }
    }
    xapk_apk_entry *e = &b->apks[b->apk_count++];
    snprintf(e->path, sizeof e->path, "%s", full_path);
    snprintf(e->split_id, sizeof e->split_id, "%s", split_id ? split_id : "");
    e->is_base = is_base;
}

static void xapk_add_obb(xapk_bundle *b, const char *local_path, const char *remote_rel) {
    if (!b || !local_path || !remote_rel || b->obb_count >= XAPK_MAX_OBBS) return;
    for (int i = 0; i < b->obb_count; ++i) {
        if (strcmp(b->obbs[i].local_path, local_path) == 0 ||
            strcmp(b->obbs[i].remote_rel, remote_rel) == 0) {
            return;
        }
    }
    xapk_obb_entry *e = &b->obbs[b->obb_count++];
    snprintf(e->local_path, sizeof e->local_path, "%s", local_path);
    snprintf(e->remote_rel, sizeof e->remote_rel, "%s", remote_rel);
}

static void xapk_scan_dir_rec(const char *root, const char *rel_prefix, int depth,
                              bool collect_apks, bool collect_obbs,
                              const char *pkg_apk_name, xapk_bundle *b) {
    if (!root || depth > 4 || !b) return;
    char dir_path[1024];
    int dn = (rel_prefix && rel_prefix[0])
        ? snprintf(dir_path, sizeof dir_path, "%s/%s", root, rel_prefix)
        : snprintf(dir_path, sizeof dir_path, "%s", root);
    if (dn <= 0 || (size_t)dn >= sizeof dir_path) return;
    if (depth > 0 && mcode_file_is_symlink(dir_path)) return;

#ifdef _WIN32
    char pattern[1050];
    int pn = snprintf(pattern, sizeof pattern, "%s\\*", dir_path);
    if (pn <= 0 || (size_t)pn >= sizeof pattern) return;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char *name = fd.cFileName;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        char child_rel[512];
        int rn = (rel_prefix && rel_prefix[0])
            ? snprintf(child_rel, sizeof child_rel, "%s/%s", rel_prefix, name)
            : snprintf(child_rel, sizeof child_rel, "%s", name);
        if (rn <= 0 || (size_t)rn >= sizeof child_rel) continue;
        char full[1024];
        int fn = snprintf(full, sizeof full, "%s/%s", root, child_rel);
        if (fn <= 0 || (size_t)fn >= sizeof full) continue;
        if (mcode_file_is_symlink(full)) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            xapk_scan_dir_rec(root, child_rel, depth + 1, collect_apks, collect_obbs,
                              pkg_apk_name, b);
        } else {
            if (collect_apks && path_has_ext_icase(name, "apk")) {
                bool is_base = (strcmp(name, "base.apk") == 0) ||
                               (pkg_apk_name && pkg_apk_name[0] &&
                                strcmp(name, pkg_apk_name) == 0);
                xapk_add_apk(b, full, name, is_base);
            } else if (collect_obbs && path_has_ext_icase(name, "obb")) {
                char remote_rel[512];
                if (xapk_sanitize_remote_obb_path(child_rel, remote_rel, sizeof remote_rel)) {
                    xapk_add_obb(b, full, remote_rel);
                }
            }
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        char child_rel[512];
        int rn = (rel_prefix && rel_prefix[0])
            ? snprintf(child_rel, sizeof child_rel, "%s/%s", rel_prefix, name)
            : snprintf(child_rel, sizeof child_rel, "%s", name);
        if (rn <= 0 || (size_t)rn >= sizeof child_rel) continue;
        char full[1024];
        int fn = snprintf(full, sizeof full, "%s/%s", root, child_rel);
        if (fn <= 0 || (size_t)fn >= sizeof full) continue;
        if (mcode_file_is_symlink(full)) continue;
        if (path_is_dir(full)) {
            xapk_scan_dir_rec(root, child_rel, depth + 1, collect_apks, collect_obbs,
                              pkg_apk_name, b);
        } else {
            if (collect_apks && path_has_ext_icase(name, "apk")) {
                bool is_base = (strcmp(name, "base.apk") == 0) ||
                               (pkg_apk_name && pkg_apk_name[0] &&
                                strcmp(name, pkg_apk_name) == 0);
                xapk_add_apk(b, full, name, is_base);
            } else if (collect_obbs && path_has_ext_icase(name, "obb")) {
                char remote_rel[512];
                if (xapk_sanitize_remote_obb_path(child_rel, remote_rel, sizeof remote_rel)) {
                    xapk_add_obb(b, full, remote_rel);
                }
            }
        }
    }
    closedir(d);
#endif
}

static bool has_abi_token(const char *s, const char *tok) {
    if (!s || !tok || !tok[0]) return false;
    size_t tlen = strlen(tok);
    for (const char *p = s; *p; ++p) {
        bool left_ok = (p == s || p[-1] == '.' || p[-1] == '_' || p[-1] == '-');
        if (!left_ok) continue;
        size_t k = 0;
        while (k < tlen && p[k] && tolower((unsigned char)p[k]) == tok[k]) ++k;
        if (k == tlen) {
            char nxt = p[tlen];
            if (nxt == '\0' || nxt == '.' || nxt == '_' || nxt == '-') return true;
        }
    }
    return false;
}

static const char *detect_apk_abi(const xapk_apk_entry *e) {
    if (!e || e->is_base) return NULL;
    const char *src = e->split_id[0] ? e->split_id : path_basename(e->path);
    if (has_abi_token(src, "arm64_v8a") || has_abi_token(src, "arm64-v8a")) return "arm64-v8a";
    if (has_abi_token(src, "armeabi_v7a") || has_abi_token(src, "armeabi-v7a")) return "armeabi-v7a";
    if (has_abi_token(src, "x86_64") || has_abi_token(src, "x86-64")) return "x86_64";
    if (has_abi_token(src, "armeabi")) return "armeabi";
    if (has_abi_token(src, "x86")) return "x86";
    return NULL;
}

static void filter_xapk_abi_splits(mcode_android_mgr *mgr, const char *adb_path,
                                   const char *serial, xapk_bundle *b) {
    if (!mgr || !b || b->apk_count <= 1) return;
    const char *abis[8];
    int abi_count = 0;
    for (int i = 0; i < b->apk_count; ++i) {
        const char *abi = detect_apk_abi(&b->apks[i]);
        if (!abi) continue;
        bool seen = false;
        for (int j = 0; j < abi_count; ++j) {
            if (strcmp(abis[j], abi) == 0) { seen = true; break; }
        }
        if (!seen && abi_count < 8) abis[abi_count++] = abi;
    }
    if (abi_count < 2) return;

    const char *argv[] = {
        adb_path, "-s", serial, "shell", "getprop", "ro.product.cpu.abilist", NULL
    };
    int ec = -1;
    char *buf = NULL;
    size_t len = 0;
    bool ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, false, 4096,
                                         ANDROID_ADB_TIMEOUT_MS, &ec, &buf, &len);
    if (!ran || ec != 0 || !buf || !buf[0]) {
        free(buf);
        return;
    }

    const char *chosen = NULL;
    const char *p = buf;
    while (*p && !chosen) {
        while (*p && (*p == ',' || isspace((unsigned char)*p))) ++p;
        const char *start = p;
        while (*p && *p != ',' && !isspace((unsigned char)*p)) ++p;
        size_t tlen = (size_t)(p - start);
        if (tlen == 0) continue;
        for (int j = 0; j < abi_count; ++j) {
            if (strlen(abis[j]) == tlen && strncmp(start, abis[j], tlen) == 0) {
                chosen = abis[j];
                break;
            }
        }
    }
    free(buf);
    if (!chosen) return;

    int w = 0;
    for (int i = 0; i < b->apk_count; ++i) {
        const char *abi = detect_apk_abi(&b->apks[i]);
        if (!abi || strcmp(abi, chosen) == 0) {
            if (w != i) b->apks[w] = b->apks[i];
            w++;
        }
    }
    b->apk_count = w;
}

static uint16_t read_le16(const unsigned char *p) {
    return (uint16_t)((unsigned int)p[0] | ((unsigned int)p[1] << 8));
}

static uint64_t read_le64(const unsigned char *p) {
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

static bool xapk_zip_entry_name_is_safe(const char *name, size_t len) {
    if (!name || len == 0) return false;
    if (name[0] == '/' || name[0] == '\\') return false;
    if (len >= 2 && isalpha((unsigned char)name[0]) && name[1] == ':') return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20u || c == 0x7fu) return false;
    }
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && name[i] != '/' && name[i] != '\\') ++i;
        size_t slen = i - start;
        if (slen == 2 && name[start] == '.' && name[start + 1] == '.') return false;
        if (i < len) ++i;
    }
    return true;
}

static int64_t xapk_fseek_tell_size(FILE *f) {
#ifdef _WIN32
    if (_fseeki64(f, 0, SEEK_END) != 0) return -1;
    return (int64_t)_ftelli64(f);
#else
    if (fseeko(f, 0, SEEK_END) != 0) return -1;
    return (int64_t)ftello(f);
#endif
}

static bool xapk_fseek_abs(FILE *f, uint64_t off) {
    if (off > (uint64_t)INT64_MAX) return false;
#ifdef _WIN32
    return _fseeki64(f, (__int64)off, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t)off, SEEK_SET) == 0;
#endif
}

/* Validate ZIP central directory and local headers before spawning tar/unzip:
 * Info-ZIP unzip strips "../" and exits 0, so extraction tools cannot be trusted alone. */
static bool xapk_validate_zip_archive(const char *xapk_path, char *err, size_t err_cap) {
    FILE *f = fopen(xapk_path, "rb");
    if (!f) {
        snprintf(err, err_cap, "Could not open XAPK archive.");
        return false;
    }
    int64_t fsz = xapk_fseek_tell_size(f);
    if (fsz < 22) {
        fclose(f);
        snprintf(err, err_cap, "Invalid XAPK archive.");
        return false;
    }
    uint64_t file_size = (uint64_t)fsz;
    size_t tail_len = (file_size > 65557u) ? 65557u : (size_t)file_size;
    uint64_t tail_off = file_size - (uint64_t)tail_len;
    unsigned char *tail = (unsigned char *)malloc(tail_len);
    if (!tail) {
        fclose(f);
        snprintf(err, err_cap, "Out of memory while validating XAPK.");
        return false;
    }
    if (!xapk_fseek_abs(f, tail_off) || fread(tail, 1, tail_len, f) != tail_len) {
        free(tail);
        fclose(f);
        snprintf(err, err_cap, "Could not read XAPK archive.");
        return false;
    }

    size_t eocd_pos = SIZE_MAX;
    for (size_t i = tail_len - 22u; ; --i) {
        if (read_le32(tail + i) == 0x06054b50u) {
            uint16_t clen = read_le16(tail + i + 20u);
            if (i + 22u + (size_t)clen == tail_len) {
                eocd_pos = i;
                break;
            }
        }
        if (i == 0) break;
    }
    if (eocd_pos == SIZE_MAX) {
        free(tail);
        fclose(f);
        snprintf(err, err_cap, "Invalid XAPK archive.");
        return false;
    }

    const unsigned char *eocd = tail + eocd_pos;
    uint64_t cd_entries = read_le16(eocd + 10u);
    uint64_t cd_size = read_le32(eocd + 12u);
    uint64_t cd_offset = read_le32(eocd + 16u);
    uint64_t eocd_file_off = tail_off + (uint64_t)eocd_pos;
    free(tail);

    if (cd_entries == 0xFFFFu || cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu) {
        if (eocd_file_off < 20u) {
            fclose(f);
            snprintf(err, err_cap, "Invalid XAPK archive.");
            return false;
        }
        unsigned char loc[20];
        if (!xapk_fseek_abs(f, eocd_file_off - 20u) || fread(loc, 1, sizeof loc, f) != sizeof loc ||
            read_le32(loc) != 0x07064b50u) {
            fclose(f);
            snprintf(err, err_cap, "Invalid XAPK archive.");
            return false;
        }
        uint64_t z64_off = read_le64(loc + 8u);
        unsigned char z64[56];
        if (z64_off > file_size || file_size - z64_off < sizeof z64 ||
            !xapk_fseek_abs(f, z64_off) || fread(z64, 1, sizeof z64, f) != sizeof z64 ||
            read_le32(z64) != 0x06064b50u) {
            fclose(f);
            snprintf(err, err_cap, "Invalid XAPK archive.");
            return false;
        }
        cd_entries = read_le64(z64 + 32u);
        cd_size = read_le64(z64 + 40u);
        cd_offset = read_le64(z64 + 48u);
    }

    if (cd_offset > file_size || cd_size > file_size - cd_offset || cd_size > (64u * 1024u * 1024u)) {
        fclose(f);
        snprintf(err, err_cap, "Invalid XAPK archive.");
        return false;
    }

    unsigned char *cd = cd_size > 0 ? (unsigned char *)malloc((size_t)cd_size) : NULL;
    if (cd_size > 0 && !cd) {
        fclose(f);
        snprintf(err, err_cap, "Out of memory while validating XAPK.");
        return false;
    }
    if (cd_size > 0 && (!xapk_fseek_abs(f, cd_offset) || fread(cd, 1, (size_t)cd_size, f) != (size_t)cd_size)) {
        free(cd);
        fclose(f);
        snprintf(err, err_cap, "Could not read XAPK central directory.");
        return false;
    }

    bool ok = true;
    size_t off = 0;
    char *lh_name_buf = NULL;
    size_t lh_name_cap = 0;
    for (uint64_t idx = 0; idx < cd_entries; ++idx) {
        if ((uint64_t)off + 46u > cd_size || read_le32(cd + off) != 0x02014b50u) {
            snprintf(err, err_cap, "Invalid XAPK archive.");
            ok = false;
            break;
        }
        uint16_t ver_made = read_le16(cd + off + 4u);
        uint16_t name_len = read_le16(cd + off + 28u);
        uint16_t extra_len = read_le16(cd + off + 30u);
        uint16_t comment_len = read_le16(cd + off + 32u);
        uint32_t ext_attr = read_le32(cd + off + 38u);
        uint32_t local_off = read_le32(cd + off + 42u);
        size_t rec_len = 46u + (size_t)name_len + (size_t)extra_len + (size_t)comment_len;
        if ((uint64_t)off + (uint64_t)rec_len > cd_size) {
            snprintf(err, err_cap, "Invalid XAPK archive.");
            ok = false;
            break;
        }
        const char *entry_name = (const char *)(cd + off + 46u);
        if (((ver_made >> 8) == 3u) && (((ext_attr >> 16) & 0170000u) == 0120000u)) {
            snprintf(err, err_cap, "XAPK archive contains an unsafe symlink entry.");
            ok = false;
            break;
        }
        if (!xapk_zip_entry_name_is_safe(entry_name, name_len)) {
            snprintf(err, err_cap, "XAPK archive contains an unsafe path.");
            ok = false;
            break;
        }
        if (local_off != 0xFFFFFFFFu) {
            unsigned char lh[30];
            if ((uint64_t)local_off + (uint64_t)sizeof lh > file_size ||
                !xapk_fseek_abs(f, local_off) || fread(lh, 1, sizeof lh, f) != sizeof lh ||
                read_le32(lh) != 0x04034b50u) {
                snprintf(err, err_cap, "Invalid XAPK archive.");
                ok = false;
                break;
            }
            uint16_t lh_nlen = read_le16(lh + 26u);
            if (lh_nlen != name_len ||
                (uint64_t)local_off + (uint64_t)sizeof lh + (uint64_t)lh_nlen > file_size) {
                snprintf(err, err_cap, "XAPK archive contains an unsafe path.");
                ok = false;
                break;
            }
            if (lh_nlen > lh_name_cap) {
                char *nb = (char *)realloc(lh_name_buf, lh_nlen);
                if (!nb) {
                    snprintf(err, err_cap, "Out of memory while validating XAPK.");
                    ok = false;
                    break;
                }
                lh_name_buf = nb;
                lh_name_cap = lh_nlen;
            }
            if (lh_nlen > 0 && (fread(lh_name_buf, 1, lh_nlen, f) != lh_nlen ||
                                memcmp(lh_name_buf, entry_name, lh_nlen) != 0)) {
                snprintf(err, err_cap, "XAPK archive contains an unsafe path.");
                ok = false;
                break;
            }
        }
        off += rec_len;
    }

    free(lh_name_buf);
    free(cd);
    fclose(f);
    return ok;
}

static bool extract_xapk_archive(mcode_android_mgr *mgr, const char *xapk_path,
                                 const char *tmp_dir, char *err, size_t err_cap) {
    if (!xapk_validate_zip_archive(xapk_path, err, err_cap)) return false;

    int ec = -1;
    char *buf = NULL;
    size_t len = 0;
    bool ran = false;

#if defined(__APPLE__)
    const char *argv[] = { "/usr/bin/tar", "-xf", xapk_path, "-C", tmp_dir, NULL };
    ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, true, 32 * 1024,
                                    ANDROID_APK_TIMEOUT_MS, &ec, &buf, &len);
#elif defined(_WIN32)
    char tool[1024] = "";
    char sysdir[MAX_PATH] = "";
    UINT sn = GetSystemDirectoryA(sysdir, (UINT)sizeof sysdir);
    if (sn > 0 && sn < sizeof sysdir) {
        char cand[1024];
        int cn = snprintf(cand, sizeof cand, "%s\\tar.exe", sysdir);
        if (cn > 0 && (size_t)cn < sizeof cand && path_exists(cand)) {
            snprintf(tool, sizeof tool, "%s", cand);
        }
    }
    if (!tool[0]) (void)mcode_find_executable("tar.exe", tool, sizeof tool);
    if (!tool[0]) {
        snprintf(err, err_cap, "XAPK extraction requires tar.exe.");
        return false;
    }
    const char *argv[] = { tool, "-xf", xapk_path, "-C", tmp_dir, NULL };
    ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, true, 32 * 1024,
                                    ANDROID_APK_TIMEOUT_MS, &ec, &buf, &len);
#else
    char tool[1024] = "";
    if (mcode_find_executable("bsdtar", tool, sizeof tool)) {
        const char *argv[] = { tool, "-xf", xapk_path, "-C", tmp_dir, NULL };
        ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, true, 32 * 1024,
                                        ANDROID_APK_TIMEOUT_MS, &ec, &buf, &len);
    } else if (mcode_find_executable("unzip", tool, sizeof tool)) {
        const char *argv[] = { tool, "-o", "-q", xapk_path, "-d", tmp_dir, NULL };
        ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, true, 32 * 1024,
                                        ANDROID_APK_TIMEOUT_MS, &ec, &buf, &len);
    } else if (mcode_find_executable("python3", tool, sizeof tool)) {
        static const char k_py_extract[] =
            "import os,sys,zipfile\n"
            "dst=os.path.realpath(sys.argv[2])\n"
            "with zipfile.ZipFile(sys.argv[1]) as z:\n"
            "  for info in z.infolist():\n"
            "    if info.is_dir(): continue\n"
            "    if ((info.external_attr>>16)&0o170000)==0o120000: continue\n"
            "    rel=info.filename.replace('\\\\','/')\n"
            "    if rel.startswith('/') or '..' in rel.split('/'): sys.exit(2)\n"
            "    out=os.path.realpath(os.path.join(dst,rel))\n"
            "    if not out.startswith(dst+os.sep): sys.exit(2)\n"
            "    os.makedirs(os.path.dirname(out),exist_ok=True)\n"
            "    with z.open(info) as s, open(out,'wb') as d:\n"
            "      while True:\n"
            "        b=s.read(65536)\n"
            "        if not b: break\n"
            "        d.write(b)\n";
        const char *argv[] = { tool, "-c", k_py_extract, xapk_path, tmp_dir, NULL };
        ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, true, 32 * 1024,
                                        ANDROID_APK_TIMEOUT_MS, &ec, &buf, &len);
    } else {
        snprintf(err, err_cap, "XAPK extraction requires unzip, bsdtar, or python3.");
        return false;
    }
#endif

    if (ran && ec == 0) {
        free(buf);
        return true;
    }
    if (!ran) {
        snprintf(err, err_cap, "XAPK extraction timed out or was cancelled.");
    } else if (buf && buf[0]) {
        const char *s = buf;
        while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
        const char *eol = strpbrk(s, "\r\n");
        size_t flen = eol ? (size_t)(eol - s) : strlen(s);
        if (flen > 160) flen = 160;
        snprintf(err, err_cap, "XAPK extraction failed: %.*s", (int)flen, s);
    } else {
        snprintf(err, err_cap, "XAPK extraction failed (exit code %d).", ec);
    }
    free(buf);
    return false;
}

static void format_adb_install_err(bool ran, int ec, const char *buf,
                                   char *status, size_t cap) {
    const char *fail_tok = buf ? strstr(buf, "Failure [") : NULL;
    if (fail_tok) {
        const char *eol = strpbrk(fail_tok, "\r\n");
        size_t flen = eol ? (size_t)(eol - fail_tok) : strlen(fail_tok);
        if (flen > 180) flen = 180;
        snprintf(status, cap, "APK install failed: %.*s", (int)flen, fail_tok);
    } else if (!ran) {
        snprintf(status, cap, "APK install timed out or was cancelled.");
    } else if (buf && buf[0]) {
        const char *s = buf;
        while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
        const char *eol = strpbrk(s, "\r\n");
        size_t flen = eol ? (size_t)(eol - s) : strlen(s);
        if (flen > 180) flen = 180;
        snprintf(status, cap, "APK install failed: %.*s", (int)flen, s);
    } else {
        snprintf(status, cap, "APK install failed (exit code %d).", ec);
    }
}

static bool install_xapk_file(mcode_android_mgr *mgr, const char *adb_path,
                              const char *serial, const char *xapk_path,
                              const char *base, char *status, size_t status_cap) {
    char tmp_root[512] = "";
#ifdef _WIN32
    DWORD tn = GetTempPathA((DWORD)sizeof tmp_root, tmp_root);
    if (tn == 0 || tn >= sizeof tmp_root) {
        snprintf(status, status_cap, "Could not resolve temporary directory for XAPK.");
        return false;
    }
#else
    const char *env_tmp = getenv("TMPDIR");
    snprintf(tmp_root, sizeof tmp_root, "%s", (env_tmp && env_tmp[0]) ? env_tmp : "/tmp");
#endif
    size_t trlen = strlen(tmp_root);
    while (trlen > 1 && (tmp_root[trlen - 1] == '/' || tmp_root[trlen - 1] == '\\')) {
        if (trlen == 3 && tmp_root[1] == ':') break;
        tmp_root[--trlen] = '\0';
    }

    char raw_id[MCODE_ID_MAX];
    mcode_gen_id(raw_id, sizeof raw_id, "xp");
    char tmp_name[40];
    snprintf(tmp_name, sizeof tmp_name, "%.24s", raw_id);

    char tmp_dir[640];
    int dn = snprintf(tmp_dir, sizeof tmp_dir, "%s/%s", tmp_root, tmp_name);
    if (dn <= 0 || (size_t)dn >= sizeof tmp_dir || !mcode_mkdir_p(tmp_dir)) {
        snprintf(status, status_cap, "Could not create temporary directory for XAPK.");
        return false;
    }

    xapk_bundle *bundle = (xapk_bundle *)calloc(1, sizeof *bundle);
    if (!bundle) {
        (void)mcode_file_delete(tmp_root, tmp_name, NULL, 0);
        snprintf(status, status_cap, "Out of memory while extracting XAPK.");
        return false;
    }

    bool ok = false;
    do {
        if (!extract_xapk_archive(mgr, xapk_path, tmp_dir, status, status_cap)) break;

        char pkg_apk_name[192] = "";
        char manifest_path[1024];
        if (xapk_resolve_safe_file(tmp_dir, "manifest.json", manifest_path, sizeof manifest_path)) {
            yyjson_doc *doc = yyjson_read_file(manifest_path, 0, NULL, NULL);
            if (doc) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                if (yyjson_is_obj(root)) {
                    const char *pkg = yyjson_get_str(yyjson_obj_get(root, "package_name"));
                    if (pkg && pkg[0]) {
                        snprintf(pkg_apk_name, sizeof pkg_apk_name, "%s.apk", pkg);
                    }
                    yyjson_val *splits = yyjson_obj_get(root, "split_apks");
                    if (yyjson_is_arr(splits)) {
                        size_t idx, max;
                        yyjson_val *item;
                        yyjson_arr_foreach(splits, idx, max, item) {
                            if (!yyjson_is_obj(item)) continue;
                            const char *rel = yyjson_get_str(yyjson_obj_get(item, "file"));
                            const char *sid = yyjson_get_str(yyjson_obj_get(item, "id"));
                            char full[1024];
                            if (rel && path_has_ext_icase(rel, "apk") &&
                                xapk_resolve_safe_file(tmp_dir, rel, full, sizeof full)) {
                                bool is_base = (sid && strcmp(sid, "base") == 0) ||
                                               (pkg_apk_name[0] &&
                                                strcmp(path_basename(full), pkg_apk_name) == 0);
                                xapk_add_apk(bundle, full, sid ? sid : path_basename(full), is_base);
                            }
                        }
                    }
                    yyjson_val *exps = yyjson_obj_get(root, "expansions");
                    if (yyjson_is_arr(exps)) {
                        size_t idx, max;
                        yyjson_val *item;
                        yyjson_arr_foreach(exps, idx, max, item) {
                            if (!yyjson_is_obj(item)) continue;
                            const char *rel = yyjson_get_str(yyjson_obj_get(item, "file"));
                            const char *inst = yyjson_get_str(yyjson_obj_get(item, "install_path"));
                            char full[1024], remote_rel[512];
                            if (rel && inst &&
                                xapk_resolve_safe_file(tmp_dir, rel, full, sizeof full) &&
                                xapk_sanitize_remote_obb_path(inst, remote_rel, sizeof remote_rel)) {
                                xapk_add_obb(bundle, full, remote_rel);
                            }
                        }
                    }
                }
                yyjson_doc_free(doc);
            }
        }

        if (bundle->apk_count == 0 || bundle->obb_count == 0) {
            xapk_scan_dir_rec(tmp_dir, "", 0, bundle->apk_count == 0,
                              bundle->obb_count == 0, pkg_apk_name, bundle);
        }

        if (bundle->apk_count == 0) {
            snprintf(status, status_cap, "No APK files found in %.160s.", base);
            break;
        }

        /* Place base APK first for adb install-multiple */
        int base_idx = -1;
        for (int i = 0; i < bundle->apk_count; ++i) {
            if (bundle->apks[i].is_base) { base_idx = i; break; }
        }
        if (base_idx > 0) {
            xapk_apk_entry tmp = bundle->apks[base_idx];
            memmove(&bundle->apks[1], &bundle->apks[0], (size_t)base_idx * sizeof tmp);
            bundle->apks[0] = tmp;
        }

        filter_xapk_abi_splits(mgr, adb_path, serial, bundle);

        const char *argv[XAPK_MAX_APKS + 8];
        int argc = 0;
        argv[argc++] = adb_path;
        argv[argc++] = "-s";
        argv[argc++] = serial;
        argv[argc++] = (bundle->apk_count > 1) ? "install-multiple" : "install";
        argv[argc++] = "-r";
        for (int i = 0; i < bundle->apk_count; ++i) {
            argv[argc++] = bundle->apks[i].path;
        }
        argv[argc] = NULL;

        int ec = -1;
        char *buf = NULL;
        size_t len = 0;
        bool ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, true, 64 * 1024,
                                             ANDROID_APK_TIMEOUT_MS, &ec, &buf, &len);
        const char *fail_tok = buf ? strstr(buf, "Failure [") : NULL;
        if (!ran || ec != 0 || fail_tok) {
            format_adb_install_err(ran, ec, buf, status, status_cap);
            free(buf);
            break;
        }
        free(buf);

        /* Push any bundled OBB expansion files into /sdcard/Android/obb/... */
        bool obb_ok = true;
        for (int i = 0; i < bundle->obb_count; ++i) {
            char remote_full[540];
            char remote_dir[540];
            snprintf(remote_full, sizeof remote_full, "/sdcard/%s", bundle->obbs[i].remote_rel);
            snprintf(remote_dir, sizeof remote_dir, "%s", remote_full);
            char *slash = strrchr(remote_dir, '/');
            if (slash) *slash = '\0';

            const char *mk_argv[] = {
                adb_path, "-s", serial, "shell", "mkdir", "-p", remote_dir, NULL
            };
            int mk_ec = -1;
            char *mk_buf = NULL;
            size_t mk_len = 0;
            bool mk_ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, mk_argv, true, 8192,
                                                    ANDROID_ADB_TIMEOUT_MS, &mk_ec, &mk_buf, &mk_len);
            free(mk_buf);
            if (!mk_ran || mk_ec != 0) {
                snprintf(status, status_cap, "Installed APK, but failed to prepare OBB directory.");
                obb_ok = false;
                break;
            }

            const char *push_argv[] = {
                adb_path, "-s", serial, "push", bundle->obbs[i].local_path, remote_full, NULL
            };
            int p_ec = -1;
            char *p_buf = NULL;
            size_t p_len = 0;
            bool p_ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, push_argv, true, 32 * 1024,
                                                   ANDROID_APK_TIMEOUT_MS, &p_ec, &p_buf, &p_len);
            free(p_buf);
            if (!p_ran || p_ec != 0) {
                snprintf(status, status_cap, "Installed APK, but failed to push OBB %.120s.",
                         path_basename(bundle->obbs[i].local_path));
                obb_ok = false;
                break;
            }
        }
        if (!obb_ok) break;

        ok = true;
        snprintf(status, status_cap, "Installed %.180s.", base);
    } while (0);

    free(bundle);
    (void)mcode_file_delete(tmp_root, tmp_name, NULL, 0);
    return ok;
}

static bool push_media_files(mcode_android_mgr *mgr, const char *adb_path,
                             const char *serial, char **paths, int count,
                             char *status, size_t status_cap) {
    if (!paths || count <= 0) {
        snprintf(status, status_cap, "No media files to copy.");
        return false;
    }

    bool dir_prepared[4] = { false, false, false, false };
    int copied = 0;
    int failed = 0;
    bool cancelled = false;
    const char *single_folder = NULL;
    char single_base[192] = "";
    char first_err[192] = "";

    for (int i = 0; i < count; ++i) {
        mcode_mutex_lock(&mgr->mu);
        bool quitting = mgr->shutdown;
        mcode_mutex_unlock(&mgr->mu);
        if (quitting) {
            cancelled = true;
            break;
        }

        const char *local_path = paths[i];
        mcode_android_media_kind kind = mcode_android_media_kind_for_path(local_path);
        const char *remote_dir = mcode_android_media_target_dir(kind);
        const char *base = path_basename(local_path);
        if (!remote_dir || !base || !base[0] ||
            strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
            failed++;
            if (!first_err[0]) snprintf(first_err, sizeof first_err, "Unsupported media file.");
            continue;
        }
        if (!path_exists(local_path) || path_is_dir(local_path)) {
            failed++;
            if (!first_err[0]) snprintf(first_err, sizeof first_err, "File not found: %.140s", base);
            continue;
        }

        /* remote_dir is a hardcoded constant path; safe for adb shell mkdir -p */
        if (!dir_prepared[kind]) {
            const char *mk_argv[] = {
                adb_path, "-s", serial, "shell", "mkdir", "-p", remote_dir, NULL
            };
            int mk_ec = -1;
            char *mk_buf = NULL;
            size_t mk_len = 0;
            bool mk_ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, mk_argv, true, 8192,
                                                    ANDROID_ADB_TIMEOUT_MS, &mk_ec, &mk_buf, &mk_len);
            free(mk_buf);
            if (!mk_ran || mk_ec != 0) {
                failed++;
                if (!first_err[0]) {
                    snprintf(first_err, sizeof first_err,
                             mk_ran ? "Could not prepare %s" : "Transfer timed out or was cancelled",
                             remote_dir);
                }
                if (!mk_ran) {
                    cancelled = true;
                    break;
                }
                continue;
            }
            dir_prepared[kind] = true;
        }

        char remote_full[1024];
        int rn = snprintf(remote_full, sizeof remote_full, "%s/%s", remote_dir, base);
        if (rn <= 0 || (size_t)rn >= sizeof remote_full) {
            failed++;
            if (!first_err[0]) snprintf(first_err, sizeof first_err, "Filename too long: %.120s", base);
            continue;
        }

        /* adb push uses ADB sync directly (no remote shell), so spaces/quotes in base are safe */
        const char *push_argv[] = {
            adb_path, "-s", serial, "push", local_path, remote_full, NULL
        };
        int p_ec = -1;
        char *p_buf = NULL;
        size_t p_len = 0;
        bool p_ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, push_argv, true, 32 * 1024,
                                               ANDROID_APK_TIMEOUT_MS, &p_ec, &p_buf, &p_len);
        if (p_ran && p_ec == 0) {
            copied++;
            if (copied == 1) {
                single_folder = path_basename(remote_dir);
                snprintf(single_base, sizeof single_base, "%s", base);
            }
        } else {
            failed++;
            if (!first_err[0]) {
                if (!p_ran) {
                    snprintf(first_err, sizeof first_err, "Transfer timed out or was cancelled");
                } else if (p_buf && p_buf[0]) {
                    const char *s = p_buf;
                    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
                    const char *eol = strpbrk(s, "\r\n");
                    size_t flen = eol ? (size_t)(eol - s) : strlen(s);
                    if (flen > 150) flen = 150;
                    snprintf(first_err, sizeof first_err, "%.*s", (int)flen, s);
                } else {
                    snprintf(first_err, sizeof first_err, "adb push failed (exit code %d)", p_ec);
                }
            }
            if (!p_ran) {
                free(p_buf);
                cancelled = true;
                break;
            }
        }
        free(p_buf);
    }

    /* Ask Android MediaStore to index newly copied files (best-effort, no untrusted args) */
    if (copied > 0 && !cancelled) {
        const char *scan_argv[] = {
            adb_path, "-s", serial, "shell", "content", "call",
            "--uri", "content://media", "--method", "scan_volume",
            "--arg", "external_primary", NULL
        };
        int s_ec = -1;
        char *s_buf = NULL;
        size_t s_len = 0;
        bool s_ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, scan_argv, true, 8192,
                                               ANDROID_ADB_TIMEOUT_MS, &s_ec, &s_buf, &s_len);
        bool scan_ok = s_ran && s_ec == 0 && !(s_buf && strstr(s_buf, "Unsupported"));
        free(s_buf);
        if (!scan_ok) {
            /* Legacy Android (<10) fallback on constant touched media folders */
            static const char *const k_scan_uris[4] = {
                NULL,
                "file:///sdcard/Pictures",
                "file:///sdcard/Movies",
                "file:///sdcard/Music",
            };
            for (int k = 1; k <= 3; ++k) {
                if (!dir_prepared[k]) continue;
                const char *bc_argv[] = {
                    adb_path, "-s", serial, "shell", "am", "broadcast",
                    "-a", "android.intent.action.MEDIA_SCANNER_SCAN_FILE",
                    "-d", k_scan_uris[k], NULL
                };
                int b_ec = -1;
                (void)run_proc_cancellable_slot(mgr, PROC_SLOT_APK, bc_argv, true, 4096,
                                                ANDROID_ADB_TIMEOUT_MS, &b_ec, NULL, NULL);
            }
        }
    }

    if (copied > 0 && failed == 0 && !cancelled) {
        int folders_used = (dir_prepared[MCODE_ANDROID_MEDIA_IMAGE] ? 1 : 0) +
                           (dir_prepared[MCODE_ANDROID_MEDIA_VIDEO] ? 1 : 0) +
                           (dir_prepared[MCODE_ANDROID_MEDIA_AUDIO] ? 1 : 0);
        if (copied == 1) {
            snprintf(status, status_cap, "Copied %.160s to %s.",
                     single_base, single_folder ? single_folder : "Android storage");
        } else if (folders_used == 1 && single_folder) {
            snprintf(status, status_cap, "Copied %d files to %s.", copied, single_folder);
        } else {
            snprintf(status, status_cap, "Copied %d files to Android storage.", copied);
        }
        return true;
    }

    if (copied > 0) {
        snprintf(status, status_cap, "Copied %d of %d files (%s).",
                 copied, count, first_err[0] ? first_err : "some transfers failed");
    } else {
        snprintf(status, status_cap, "Media copy failed: %s.",
                 first_err[0] ? first_err : "unknown error");
    }
    return false;
}

int mcode_android_parse_night_mode(const char *output) {
    if (!output || !output[0]) return -1;
    if (str_contains_icase(output, "night mode: yes")) return 1;
    if (str_contains_icase(output, "night mode: no")) return 0;
    return -1;
}

static void summarize_failure_output(const char *output, const char *fallback,
                                     char *out, size_t cap);

static bool run_adb_tool_work(mcode_android_mgr *mgr, const char *adb_path,
                              const char *serial, mcode_android_adb_tool tool,
                              const char *app_id, char *status, size_t status_cap) {
    if (status && status_cap > 0) status[0] = '\0';
    if (!mgr || !adb_path || !adb_path[0]) {
        snprintf(status, status_cap, "Android SDK (adb) not found.");
        return false;
    }

    int ec = -1;
    char *buf = NULL;
    size_t len = 0;

    if (tool == MCODE_ANDROID_TOOL_RESTART_ADB) {
        const char *kargv[] = { adb_path, "kill-server", NULL };
        (void)run_proc_cancellable_slot(mgr, PROC_SLOT_APK, kargv, true, 16384,
                                        10000, &ec, NULL, NULL);
        const char *sargv[] = { adb_path, "start-server", NULL };
        bool ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, sargv, true, 16384,
                                             15000, &ec, &buf, &len);
        bool ok = ran && ec == 0;
        if (ok) {
            snprintf(status, status_cap, "Restarted ADB server.");
        } else {
            char summary[192];
            summarize_failure_output(buf, "Could not restart ADB server.", summary, sizeof summary);
            snprintf(status, status_cap, "ADB restart failed: %s", summary);
        }
        free(buf);
        mcode_mutex_lock(&mgr->mu);
        if (mgr->active_grpc_stream) mcode_android_grpc_abort(mgr->active_grpc_stream);
        mgr->refresh_requested = true;
        mcode_cond_broadcast(&mgr->cond);
        mcode_mutex_unlock(&mgr->mu);
        return ok;
    }

    if (!serial || !serial[0]) {
        snprintf(status, status_cap, "Connect an Android device first.");
        return false;
    }

    bool ok = false;
    if (tool == MCODE_ANDROID_TOOL_TOGGLE_DARK_MODE) {
        const char *qargv[] = { adb_path, "-s", serial, "shell", "cmd", "uimode", "night", NULL };
        bool qran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, qargv, true, 8192,
                                              10000, &ec, &buf, &len);
        int cur = (qran && ec == 0) ? mcode_android_parse_night_mode(buf) : -1;
        free(buf);
        buf = NULL;
        bool want_dark = (cur != 1);
        const char *sargv[] = { adb_path, "-s", serial, "shell", "cmd", "uimode", "night",
                                want_dark ? "yes" : "no", NULL };
        bool ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, sargv, true, 8192,
                                             10000, &ec, &buf, &len);
        if (ran && ec == 0 && !(buf && str_contains_icase(buf, "error"))) {
            ok = true;
            snprintf(status, status_cap,
                     want_dark ? "Switched Android to Dark mode."
                               : "Switched Android to Light mode.");
        } else {
            char summary[192];
            summarize_failure_output(buf, "Could not toggle Dark mode.", summary, sizeof summary);
            snprintf(status, status_cap, "Dark mode failed: %s", summary);
        }
        free(buf);
    } else {
        if (!is_valid_android_app_id(app_id)) {
            snprintf(status, status_cap, "Could not detect a valid Android package ID.");
            return false;
        }
        if (tool == MCODE_ANDROID_TOOL_FORCE_STOP) {
            const char *argv[] = { adb_path, "-s", serial, "shell", "am", "force-stop",
                                   app_id, NULL };
            bool ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, true, 8192,
                                                 15000, &ec, &buf, &len);
            if (ran && ec == 0 && !(buf && str_contains_icase(buf, "error"))) {
                ok = true;
                snprintf(status, status_cap, "Force stopped %.180s.", app_id);
            } else {
                char summary[192];
                summarize_failure_output(buf, "Could not force stop app.", summary, sizeof summary);
                snprintf(status, status_cap, "Force stop failed: %s", summary);
            }
            free(buf);
        } else if (tool == MCODE_ANDROID_TOOL_CLEAR_DATA) {
            const char *argv[] = { adb_path, "-s", serial, "shell", "pm", "clear",
                                   app_id, NULL };
            bool ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, true, 8192,
                                                 15000, &ec, &buf, &len);
            if (ran && ec == 0 && mcode_android_install_output_ok(buf)) {
                ok = true;
                snprintf(status, status_cap, "Cleared app data for %.170s.", app_id);
            } else if (buf && str_contains_icase(buf, "failed")) {
                snprintf(status, status_cap,
                         "Could not clear data for %.150s (is it installed?).", app_id);
            } else {
                char summary[192];
                summarize_failure_output(buf, "Could not clear app data.", summary, sizeof summary);
                snprintf(status, status_cap, "Clear data failed: %s", summary);
            }
            free(buf);
        } else if (tool == MCODE_ANDROID_TOOL_UNINSTALL) {
            const char *argv[] = { adb_path, "-s", serial, "uninstall", app_id, NULL };
            bool ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, true, 16384,
                                                 30000, &ec, &buf, &len);
            if (ran && ec == 0 && mcode_android_install_output_ok(buf)) {
                ok = true;
                snprintf(status, status_cap, "Uninstalled %.180s.", app_id);
            } else if (buf && (strstr(buf, "DELETE_FAILED_INTERNAL_ERROR") != NULL ||
                               str_contains_icase(buf, "Unknown package"))) {
                snprintf(status, status_cap,
                         "%.170s is not installed on this device.", app_id);
            } else {
                char summary[192];
                summarize_failure_output(buf, "Could not uninstall app.", summary, sizeof summary);
                snprintf(status, status_cap, "Uninstall failed: %s", summary);
            }
            free(buf);
        } else if (tool == MCODE_ANDROID_TOOL_APP_INFO) {
            char pkg_uri[300];
            snprintf(pkg_uri, sizeof pkg_uri, "package:%s", app_id);
            const char *argv[] = { adb_path, "-s", serial, "shell", "am", "start",
                                   "-a", "android.settings.APPLICATION_DETAILS_SETTINGS",
                                   "-d", pkg_uri, NULL };
            bool ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, true, 16384,
                                                 15000, &ec, &buf, &len);
            if (ran && ec == 0 && mcode_android_launch_output_ok(buf)) {
                ok = true;
                snprintf(status, status_cap, "Opened App Info for %.170s.", app_id);
            } else {
                char summary[192];
                summarize_failure_output(buf, "Could not open App Info.", summary, sizeof summary);
                snprintf(status, status_cap, "App Info failed: %s", summary);
            }
            free(buf);
        }
    }

    if (ok) {
        mcode_mutex_lock(&mgr->mu);
        mgr->boost_until = mcode_now_mono() + 2.5;
        mcode_cond_broadcast(&mgr->cond);
        mcode_mutex_unlock(&mgr->mu);
    }
    return ok;
}

static void *apk_thread_main(void *arg) {
    mcode_android_mgr *mgr = (mcode_android_mgr *)arg;
    char adb_path[1024] = "";
    char serial[MCODE_ANDROID_SERIAL_MAX] = "";
    char apk_path[1024] = "";
    char app_id[256] = "";
    apk_work_kind work_kind = APK_WORK_INSTALL;
    mcode_android_adb_tool tool = MCODE_ANDROID_TOOL_FORCE_STOP;
    char **media_paths = NULL;
    int media_count = 0;

    mcode_mutex_lock(&mgr->mu);
    snprintf(adb_path, sizeof adb_path, "%s", mgr->apk_pending_adb);
    snprintf(serial, sizeof serial, "%s", mgr->apk_pending_serial);
    snprintf(apk_path, sizeof apk_path, "%s", mgr->apk_pending_path);
    snprintf(app_id, sizeof app_id, "%s", mgr->apk_pending_app_id);
    work_kind = mgr->apk_work_kind;
    tool = mgr->apk_pending_tool;
    media_paths = mgr->apk_pending_media;
    media_count = mgr->apk_pending_media_count;
    mgr->apk_pending_media = NULL;
    mgr->apk_pending_media_count = 0;
    mcode_mutex_unlock(&mgr->mu);

    char status[MCODE_ANDROID_ERR_MAX] = "";
    bool ok = false;

    if (work_kind == APK_WORK_MEDIA) {
        ok = push_media_files(mgr, adb_path, serial, media_paths, media_count,
                              status, sizeof status);
        free_media_list(media_paths, media_count);
    } else if (work_kind == APK_WORK_TOOL) {
        ok = run_adb_tool_work(mgr, adb_path, serial, tool, app_id, status, sizeof status);
    } else {
        const char *base = path_basename(apk_path);
        if (!path_exists(apk_path) || path_is_dir(apk_path)) {
            snprintf(status, sizeof status, "APK file not found: %.160s", base);
        } else if (path_has_ext_icase(apk_path, "xapk")) {
            ok = install_xapk_file(mgr, adb_path, serial, apk_path, base, status, sizeof status);
        } else {
            const char *argv[] = { adb_path, "-s", serial, "install", "-r", apk_path, NULL };
            int ec = -1;
            char *buf = NULL;
            size_t len = 0;
            bool ran = run_proc_cancellable_slot(mgr, PROC_SLOT_APK, argv, true, 64 * 1024,
                                                 ANDROID_APK_TIMEOUT_MS, &ec, &buf, &len);
            const char *fail_tok = buf ? strstr(buf, "Failure [") : NULL;
            if (ran && ec == 0 && !fail_tok) {
                ok = true;
                snprintf(status, sizeof status, "Installed %.180s.", base);
            } else {
                format_adb_install_err(ran, ec, buf, status, sizeof status);
            }
            free(buf);
        }
    }

    mcode_mutex_lock(&mgr->mu);
    mgr->apk_installing = false;
    mgr->apk_work_kind = APK_WORK_INSTALL;
    mgr->apk_thread_done = true;
    mgr->apk_status_ok = ok;
    snprintf(mgr->apk_status, sizeof mgr->apk_status, "%s", status);
    mgr->apk_status_seq++;
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
    return NULL;
}

/* ---- Public API ---- */

mcode_android_mgr *mcode_android_create(void) {
    mcode_android_mgr *mgr = (mcode_android_mgr *)calloc(1, sizeof *mgr);
    if (!mgr) return NULL;
    mcode_str_init(&mgr->logcat_partial);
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

/* Fire-and-forget teardown for emulators Mcode launched so Mcode exits immediately. */
static void android_stop_launched_slots(launched_emu_slot **slots, int count,
                                        const char *adb_path) {
    if (!slots || count <= 0) return;
    for (int i = 0; i < count; ++i) {
        launched_emu_slot *slot = slots[i];
        if (!slot) continue;
        slots[i] = NULL;
#ifndef _WIN32
        int64_t pid = slot->proc ? mcode_proc_detach(slot->proc) : 0;
        slot->proc = NULL;
        if (pid > 0) {
            char pid_str[32];
            snprintf(pid_str, sizeof pid_str, "%lld", (long long)pid);
            static const char *const k_stop_script =
                "pid=\"$1\"; adb=\"$2\"; ser=\"$3\"\n"
                "if [ -n \"$adb\" ] && [ -n \"$ser\" ]; then\n"
                "  \"$adb\" -s \"$ser\" emu kill >/dev/null 2>&1 || true\n"
                "fi\n"
                "if [ -n \"$pid\" ] && [ \"$pid\" -gt 0 ] 2>/dev/null; then\n"
                "  kill -s TERM -- \"-$pid\" \"$pid\" >/dev/null 2>&1 || true\n"
                "  i=0\n"
                "  while [ \"$i\" -lt 40 ]; do\n"
                "    kill -0 \"$pid\" >/dev/null 2>&1 || exit 0\n"
                "    sleep 0.2\n"
                "    i=$((i + 1))\n"
                "  done\n"
                "  kill -s KILL -- \"-$pid\" \"$pid\" >/dev/null 2>&1 || true\n"
                "fi\n";
            const char *argv[] = {
                "/bin/sh", "-c", k_stop_script, "mcode-emu-stop",
                pid_str, adb_path ? adb_path : "", slot->serial, NULL
            };
            if (!mcode_proc_launch_detached(argv, NULL, NULL, 0)) {
                kill(-(pid_t)pid, SIGTERM);
                kill((pid_t)pid, SIGTERM);
            }
        }
#else
        if (slot->proc) {
            mcode_proc_kill(slot->proc);
            mcode_proc_destroy_timeout(slot->proc, 0);
            slot->proc = NULL;
        }
#endif
        free(slot);
    }
}

static int android_take_launched_slots_locked(mcode_android_mgr *mgr,
                                              launched_emu_slot **out_slots) {
    int count = 0;
    for (int i = 0; i < ANDROID_MAX_LAUNCHED_EMUS; ++i) {
        launched_emu_slot *slot = mgr->launched[i];
        if (!slot) continue;
        mgr->launched[i] = NULL;
        if (!slot->serial[0] && slot->avd_name[0]) {
            for (int j = 0; j < mgr->device_count; ++j) {
                const mcode_android_device *d = &mgr->devices[j];
                if (d->is_emulator && d->serial[0] && d->avd_name[0] &&
                    strcmp(d->avd_name, slot->avd_name) == 0) {
                    snprintf(slot->serial, sizeof slot->serial, "%s", d->serial);
                    break;
                }
            }
        }
        out_slots[count++] = slot;
    }
    return count;
}

void mcode_android_begin_shutdown(mcode_android_mgr *mgr) {
    if (!mgr) return;
    launched_emu_slot *to_stop[ANDROID_MAX_LAUNCHED_EMUS];
    int stop_count = 0;
    char adb_path[1024] = "";

    mcode_mutex_lock(&mgr->mu);
    mgr->shutdown = true;
    mgr->active = false;
    mgr->run_cancel = true;
    mgr->aab_cancel = true;
    /* Kill in-flight subprocesses & abort gRPC sockets while holding mgr->mu so
     * worker threads cannot destroy them out from under us. */
    if (mgr->active_capture_proc) mcode_proc_kill(mgr->active_capture_proc);
    if (mgr->active_input_proc) mcode_proc_kill(mgr->active_input_proc);
    if (mgr->active_apk_proc) mcode_proc_kill(mgr->active_apk_proc);
    if (mgr->active_run_proc) mcode_proc_kill(mgr->active_run_proc);
    if (mgr->active_aab_proc) mcode_proc_kill(mgr->active_aab_proc);
    if (mgr->logcat_proc) mcode_proc_kill(mgr->logcat_proc);
    if (mgr->active_grpc_stream) mcode_android_grpc_abort(mgr->active_grpc_stream);
    if (mgr->active_grpc_input) mcode_android_grpc_abort(mgr->active_grpc_input);
    snprintf(adb_path, sizeof adb_path, "%s", mgr->adb_path);
    stop_count = android_take_launched_slots_locked(mgr, to_stop);
    mcode_cond_broadcast(&mgr->cond);
    mcode_cond_broadcast(&mgr->input_cond);
    mcode_mutex_unlock(&mgr->mu);

    android_stop_launched_slots(to_stop, stop_count, adb_path);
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
    if (mgr->apk_thread_valid) {
        mcode_thread_join(mgr->apk_thread);
        mgr->apk_thread_valid = false;
    }
    if (mgr->run_thread_valid) {
        mcode_thread_join(mgr->run_thread);
        mgr->run_thread_valid = false;
    }
    if (mgr->aab_thread_valid) {
        mcode_thread_join(mgr->aab_thread);
        mgr->aab_thread_valid = false;
    }
    memset(&mgr->aab_pending_signing, 0, sizeof mgr->aab_pending_signing);
    memset(&mgr->aab_result_signing, 0, sizeof mgr->aab_result_signing);
    free_media_list(mgr->apk_pending_media, mgr->apk_pending_media_count);
    mgr->apk_pending_media = NULL;
    mgr->apk_pending_media_count = 0;
    if (mgr->logcat_proc) {
        mcode_proc *lp = mgr->logcat_proc;
        mgr->logcat_proc = NULL;
        mcode_proc_destroy_timeout(lp, 0);
    }
    launched_emu_slot *leftover[ANDROID_MAX_LAUNCHED_EMUS];
    int leftover_count = android_take_launched_slots_locked(mgr, leftover);
    android_stop_launched_slots(leftover, leftover_count, mgr->adb_path);
    free(mgr->app_run_error_log);
    free(mgr->aab_error_log);
    free(mgr->logcat_ring);
    mcode_str_free(&mgr->logcat_partial);
    free(mgr->frame_rgba);
    mcode_cond_destroy(&mgr->input_cond);
    mcode_cond_destroy(&mgr->cond);
    mcode_mutex_destroy(&mgr->mu);
    free(mgr);
}

void mcode_android_set_sdk_path(mcode_android_mgr *mgr, const char *sdk_path) {
    if (!mgr) return;
    char clean[1024];
    trim_sdk_path(sdk_path ? sdk_path : "", clean, sizeof clean);
    mcode_mutex_lock(&mgr->mu);
    if (strcmp(mgr->custom_sdk_path, clean) != 0) {
        snprintf(mgr->custom_sdk_path, sizeof mgr->custom_sdk_path, "%s", clean);
        mgr->refresh_requested = true;
        mgr->error[0] = '\0';
        mcode_cond_broadcast(&mgr->cond);
    }
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_set_active(mcode_android_mgr *mgr, bool active) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    bool changed = (mgr->active != active);
    mgr->active = active;
    if (changed) {
        mgr->logcat_dirty = true;
        if (!active) {
            if (mgr->active_grpc_stream) mcode_android_grpc_abort(mgr->active_grpc_stream);
            if (mgr->logcat_proc) mcode_proc_kill(mgr->logcat_proc);
            mcode_cond_broadcast(&mgr->cond);
        } else {
            if (mgr->last_discover_at <= 0.0 || (mcode_now_mono() - mgr->last_discover_at) >= 1.0) {
                mgr->refresh_requested = true;
            }
            mgr->logcat_restart_after = 0.0;
            mgr->boost_until = mcode_now_mono() + 2.0;
            mcode_cond_broadcast(&mgr->cond);
        }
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
        if (mgr->logcat_enabled) {
            mgr->logcat_dirty = true;
            mgr->logcat_restart_after = 0.0;
            if (mgr->logcat_proc) mcode_proc_kill(mgr->logcat_proc);
        }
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
    if (mgr->shutdown) {
        mcode_mutex_unlock(&mgr->mu);
        return;
    }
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
    if (mgr->shutdown) {
        char adb_copy[1024];
        snprintf(adb_copy, sizeof adb_copy, "%s", mgr->adb_path);
        mcode_mutex_unlock(&mgr->mu);
        launched_emu_slot *one[1] = { slot };
        android_stop_launched_slots(one, 1, adb_copy);
        return;
    }
    /* Re-find free slot under lock in case another call raced while unlocked. */
    free_idx = -1;
    for (int i = 0; i < ANDROID_MAX_LAUNCHED_EMUS; ++i) {
        if (!mgr->launched[i]) { free_idx = i; break; }
    }
    if (free_idx < 0) {
        char adb_copy[1024];
        snprintf(adb_copy, sizeof adb_copy, "%s", mgr->adb_path);
        snprintf(mgr->error, sizeof mgr->error, "Too many emulators launched from Mcode.");
        mcode_mutex_unlock(&mgr->mu);
        launched_emu_slot *one[1] = { slot };
        android_stop_launched_slots(one, 1, adb_copy);
        wake_ui(mgr);
        return;
    }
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

static bool device_is_online_emu_locked(const mcode_android_mgr *mgr, const char *serial) {
    if (!mgr || !serial || !serial[0]) return false;
    for (int i = 0; i < mgr->device_count; ++i) {
        if (strcmp(mgr->devices[i].serial, serial) == 0) {
            return mgr->devices[i].is_emulator &&
                   mgr->devices[i].state == MCODE_ANDROID_DEV_ONLINE;
        }
    }
    return false;
}

static bool enqueue_stop_emu_locked(mcode_android_mgr *mgr, const char *serial,
                                    bool overwrite_stopping) {
    if (!mgr || !serial || !serial[0] || !mgr->has_adb) return false;
    if (mgr->stopping && strcmp(mgr->stopping_serial, serial) == 0) return false;
    if (!mgr->stopping || overwrite_stopping) {
        mgr->stopping = true;
        snprintf(mgr->stopping_serial, sizeof mgr->stopping_serial, "%s", serial);
        mgr->stop_started_at = mcode_now_mono();
        mgr->stop_stage = 0;
        mgr->stop_used_grpc = false;
        mgr->error[0] = '\0';
    }
    if (strcmp(mgr->selected_serial, serial) == 0) {
        if (mgr->active_grpc_stream) mcode_android_grpc_abort(mgr->active_grpc_stream);
        if (mgr->active_grpc_input) mcode_android_grpc_abort(mgr->active_grpc_input);
    }
    push_stop_cmd_locked(mgr, serial, 0);
    return true;
}

void mcode_android_stop_emulator(mcode_android_mgr *mgr, const char *serial) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || !mgr->has_adb) {
        mcode_mutex_unlock(&mgr->mu);
        return;
    }
    char target[MCODE_ANDROID_SERIAL_MAX] = "";
    if (serial && serial[0]) {
        snprintf(target, sizeof target, "%s", serial);
    } else if (mgr->connected && mgr->selected_serial[0]) {
        snprintf(target, sizeof target, "%s", mgr->selected_serial);
    }
    if (!enqueue_stop_emu_locked(mgr, target, true)) {
        mcode_mutex_unlock(&mgr->mu);
        return;
    }
    mcode_cond_broadcast(&mgr->input_cond);
    mcode_cond_broadcast(&mgr->cond);
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
}

void mcode_android_stop_emulators(mcode_android_mgr *mgr) {
    if (!mgr) return;
    launched_emu_slot *to_stop[ANDROID_MAX_LAUNCHED_EMUS];
    int stop_count = 0;
    char adb_path[1024] = "";
    bool changed = false;

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown) {
        mcode_mutex_unlock(&mgr->mu);
        return;
    }
    snprintf(adb_path, sizeof adb_path, "%s", mgr->adb_path);

    if (mgr->launching) {
        mgr->launching = false;
        mgr->launching_avd[0] = '\0';
        changed = true;
    }

    char serials[MCODE_ANDROID_MAX_DEVICES][MCODE_ANDROID_SERIAL_MAX];
    int serial_count = 0;

    if (device_is_online_emu_locked(mgr, mgr->selected_serial)) {
        snprintf(serials[serial_count++], MCODE_ANDROID_SERIAL_MAX, "%s", mgr->selected_serial);
    }

    for (int i = 0; i < ANDROID_MAX_LAUNCHED_EMUS; ++i) {
        launched_emu_slot *slot = mgr->launched[i];
        if (!slot || slot->exited) continue;
        if (!slot->serial[0] && slot->avd_name[0]) {
            for (int j = 0; j < mgr->device_count; ++j) {
                const mcode_android_device *d = &mgr->devices[j];
                if (d->is_emulator && d->serial[0] && d->avd_name[0] &&
                    strcmp(d->avd_name, slot->avd_name) == 0) {
                    snprintf(slot->serial, sizeof slot->serial, "%s", d->serial);
                    break;
                }
            }
        }
        if (device_is_online_emu_locked(mgr, slot->serial)) {
            bool dup = false;
            for (int k = 0; k < serial_count; ++k) {
                if (strcmp(serials[k], slot->serial) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup && serial_count < MCODE_ANDROID_MAX_DEVICES) {
                snprintf(serials[serial_count++], MCODE_ANDROID_SERIAL_MAX, "%s", slot->serial);
            }
        } else {
            /* Booting/offline Mcode-launched emulator cannot be stopped via ADB yet; detach and terminate it. */
            mgr->launched[i] = NULL;
            to_stop[stop_count++] = slot;
        }
    }

    for (int i = 0; i < serial_count; ++i) {
        if (enqueue_stop_emu_locked(mgr, serials[i], false)) {
            changed = true;
        }
    }
    if (stop_count > 0) {
        mgr->refresh_requested = true;
        changed = true;
    }
    if (changed) {
        mcode_cond_broadcast(&mgr->input_cond);
        mcode_cond_broadcast(&mgr->cond);
    }
    mcode_mutex_unlock(&mgr->mu);

    if (stop_count > 0) {
        android_stop_launched_slots(to_stop, stop_count, adb_path);
    }
    if (changed) wake_ui(mgr);
}

void mcode_android_clear_error(mcode_android_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->error[0] = '\0';
    mcode_mutex_unlock(&mgr->mu);
}

static bool start_apk_worker_locked(mcode_android_mgr *mgr, apk_work_kind work_kind,
                                    const char *apk_path, char **media_paths, int media_count,
                                    mcode_android_adb_tool tool, const char *app_id) {
    mgr->apk_installing = true;
    mgr->apk_work_kind = work_kind;
    mgr->apk_pending_tool = tool;
    mgr->apk_thread_done = false;
    mgr->apk_pending_path[0] = '\0';
    if (apk_path && apk_path[0]) {
        snprintf(mgr->apk_pending_path, sizeof mgr->apk_pending_path, "%s", apk_path);
    }
    mgr->apk_pending_app_id[0] = '\0';
    if (app_id && app_id[0]) {
        snprintf(mgr->apk_pending_app_id, sizeof mgr->apk_pending_app_id, "%s", app_id);
    }
    mgr->apk_pending_media = media_paths;
    mgr->apk_pending_media_count = media_count;
    snprintf(mgr->apk_pending_serial, sizeof mgr->apk_pending_serial, "%s", mgr->selected_serial);
    snprintf(mgr->apk_pending_adb, sizeof mgr->apk_pending_adb, "%s", mgr->adb_path);
    bool spawned = mcode_thread_create(&mgr->apk_thread, apk_thread_main, mgr);
    if (spawned) {
        mgr->apk_thread_valid = true;
    } else {
        mgr->apk_installing = false;
        mgr->apk_work_kind = APK_WORK_INSTALL;
        mgr->apk_pending_media = NULL;
        mgr->apk_pending_media_count = 0;
        mgr->apk_status_ok = false;
        snprintf(mgr->apk_status, sizeof mgr->apk_status,
                 work_kind == APK_WORK_MEDIA ? "Failed to start media transfer thread."
                 : (work_kind == APK_WORK_TOOL ? "Failed to start ADB command thread."
                                               : "Failed to start APK install thread."));
        mgr->apk_status_seq++;
    }
    return spawned;
}

static void reap_finished_apk_thread(mcode_android_mgr *mgr) {
    mcode_thread_handle old_th;
    bool join_old = false;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->apk_thread_valid && mgr->apk_thread_done) {
        old_th = mgr->apk_thread;
        mgr->apk_thread_valid = false;
        mgr->apk_thread_done = false;
        join_old = true;
    }
    mcode_mutex_unlock(&mgr->mu);
    if (join_old) mcode_thread_join(old_th);
}

bool mcode_android_install_apk(mcode_android_mgr *mgr, const char *apk_path) {
    if (!mgr || !apk_path || !apk_path[0]) return false;

    reap_finished_apk_thread(mgr);

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || mgr->apk_installing || !mgr->has_adb ||
        !mgr->connected || !mgr->selected_serial[0]) {
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    bool spawned = start_apk_worker_locked(mgr, APK_WORK_INSTALL, apk_path, NULL, 0,
                                           MCODE_ANDROID_TOOL_FORCE_STOP, NULL);
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
    return spawned;
}

bool mcode_android_push_media(mcode_android_mgr *mgr, const char *const *paths, int count) {
    if (!mgr || !paths || count <= 0) return false;

    int cap = count < ANDROID_MEDIA_MAX_BATCH ? count : ANDROID_MEDIA_MAX_BATCH;
    char **copies = (char **)calloc((size_t)cap, sizeof *copies);
    if (!copies) return false;
    int valid = 0;
    for (int i = 0; i < count && valid < cap; ++i) {
        if (!paths[i] || !paths[i][0]) continue;
        if (mcode_android_media_kind_for_path(paths[i]) == MCODE_ANDROID_MEDIA_NONE) continue;
        char *dup = strdup(paths[i]);
        if (!dup) {
            free_media_list(copies, valid);
            return false;
        }
        copies[valid++] = dup;
    }
    if (valid == 0) {
        free(copies);
        return false;
    }

    reap_finished_apk_thread(mgr);

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || mgr->apk_installing || !mgr->has_adb ||
        !mgr->connected || !mgr->selected_serial[0]) {
        mcode_mutex_unlock(&mgr->mu);
        free_media_list(copies, valid);
        return false;
    }
    bool spawned = start_apk_worker_locked(mgr, APK_WORK_MEDIA, NULL, copies, valid,
                                           MCODE_ANDROID_TOOL_FORCE_STOP, NULL);
    mcode_mutex_unlock(&mgr->mu);
    if (!spawned) {
        free_media_list(copies, valid);
    }
    wake_ui(mgr);
    return spawned;
}

bool mcode_android_run_adb_tool(mcode_android_mgr *mgr, mcode_android_adb_tool tool,
                                const char *app_id) {
    if (!mgr) return false;
    bool needs_app_id = (tool == MCODE_ANDROID_TOOL_FORCE_STOP ||
                         tool == MCODE_ANDROID_TOOL_CLEAR_DATA ||
                         tool == MCODE_ANDROID_TOOL_UNINSTALL ||
                         tool == MCODE_ANDROID_TOOL_APP_INFO);
    if (needs_app_id && !is_valid_android_app_id(app_id)) return false;

    reap_finished_apk_thread(mgr);

    mcode_mutex_lock(&mgr->mu);
    bool needs_device = (tool != MCODE_ANDROID_TOOL_RESTART_ADB);
    if (mgr->shutdown || mgr->apk_installing || !mgr->has_adb ||
        (needs_device && (!mgr->connected || !mgr->selected_serial[0]))) {
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    bool spawned = start_apk_worker_locked(mgr, APK_WORK_TOOL, NULL, NULL, 0, tool, app_id);
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
    return spawned;
}

/* ---- Native Gradle Debug Build / Install / Launch Runner ---- */

static void run_set_stage(mcode_android_mgr *mgr, const char *stage) {
    mcode_mutex_lock(&mgr->mu);
    snprintf(mgr->app_run_stage, sizeof mgr->app_run_stage, "%s", stage ? stage : "");
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
}

static bool run_is_cancelled(mcode_android_mgr *mgr) {
    mcode_mutex_lock(&mgr->mu);
    bool c = mgr->shutdown || mgr->run_cancel;
    mcode_mutex_unlock(&mgr->mu);
    return c;
}

static void run_sleep_cancellable_ms(mcode_android_mgr *mgr, int ms) {
    mcode_mutex_lock(&mgr->mu);
    if (!mgr->shutdown && !mgr->run_cancel) {
        (void)mcode_cond_timedwait_ms(&mgr->cond, &mgr->mu, ms);
    }
    mcode_mutex_unlock(&mgr->mu);
}

static void summarize_failure_output(const char *output, const char *fallback,
                                     char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (output && output[0]) {
        /* Prefer Gradle "> " cause lines, Kotlin "e: " errors, or ADB "Failure [" lines */
        const char *best = NULL;
        size_t best_len = 0;
        const char *last_nonempty = NULL;
        size_t last_len = 0;
        const char *p = output;
        while (*p) {
            const char *eol = p;
            while (*eol && *eol != '\n' && *eol != '\r') ++eol;
            const char *s = p, *e = eol;
            while (s < e && (*s == ' ' || *s == '\t')) ++s;
            while (e > s && (e[-1] == ' ' || e[-1] == '\t')) --e;
            size_t len = (size_t)(e - s);
            if (len > 0) {
                last_nonempty = s;
                last_len = len;
                if ((len > 2 && s[0] == '>' && s[1] == ' ') ||
                    (len > 3 && s[0] == 'e' && s[1] == ':' && s[2] == ' ') ||
                    strstr(s, "Failure [") != NULL ||
                    strstr(s, "Error:") != NULL) {
                    if (!best) {
                        best = s;
                        best_len = len;
                    }
                }
            }
            p = *eol ? (eol + 1) : eol;
        }
        const char *pick = best ? best : last_nonempty;
        size_t plen = best ? best_len : last_len;
        if (pick && plen > 0) {
            if (plen >= cap) plen = cap - 1;
            memcpy(out, pick, plen);
            out[plen] = '\0';
            return;
        }
    }
    snprintf(out, cap, "%s", fallback ? fallback : "Android run failed.");
}

static int compare_semver_desc(const void *a, const void *b) {
    const char *sa = (const char *)a;
    const char *sb = (const char *)b;
    while (*sa || *sb) {
        if (isdigit((unsigned char)*sa) && isdigit((unsigned char)*sb)) {
            unsigned long na = strtoul(sa, (char **)&sa, 10);
            unsigned long nb = strtoul(sb, (char **)&sb, 10);
            if (na != nb) return (nb > na) ? 1 : -1;
        } else {
            if (*sa != *sb) return ((unsigned char)*sb > (unsigned char)*sa) ? 1 : -1;
            if (*sa) ++sa;
            if (*sb) ++sb;
        }
    }
    return 0;
}

static bool extract_aapt_package_id(mcode_android_mgr *mgr, const char *sdk_root,
                                    const char *apk_path, const char *const *envp,
                                    char *out, size_t cap) {
    if (!sdk_root || !sdk_root[0] || !apk_path || !apk_path[0] || !out || cap < 8) return false;
    char bt_dir[2048];
    size_t slen = trim_root_len(sdk_root);
    if (!join_root_rel(sdk_root, slen, "build-tools", bt_dir, sizeof bt_dir) ||
        !path_is_dir(bt_dir)) {
        return false;
    }
    char vers[64][64];
    int nver = list_subdirs(bt_dir, vers, 64);
    if (nver <= 0) return false;
    qsort(vers, (size_t)nver, sizeof vers[0], compare_semver_desc);

    for (int i = 0; i < nver; ++i) {
        char aapt[2048];
#ifdef _WIN32
        int n = snprintf(aapt, sizeof aapt, "%s\\%s\\aapt.exe", bt_dir, vers[i]);
#else
        int n = snprintf(aapt, sizeof aapt, "%s/%s/aapt", bt_dir, vers[i]);
#endif
        if (n <= 0 || (size_t)n >= sizeof aapt || !path_is_file(aapt)) continue;
        const char *argv[] = { aapt, "dump", "badging", apk_path, NULL };
        int ec = -1;
        char *buf = NULL;
        size_t blen = 0;
        bool ok = run_proc_cancellable_ex(mgr, PROC_SLOT_RUN, argv, NULL, envp,
                                          true, 262144, 15000, &ec, &buf, &blen);
        if (ok && ec == 0 && buf) {
            const char *tag = strstr(buf, "package: name='");
            if (tag) {
                tag += 15;
                const char *q = strchr(tag, '\'');
                if (q && q > tag && (size_t)(q - tag) < cap) {
                    size_t l = (size_t)(q - tag);
                    memcpy(out, tag, l);
                    out[l] = '\0';
                    if (is_valid_android_app_id(out)) {
                        free(buf);
                        return true;
                    }
                    out[0] = '\0';
                }
            }
        }
        free(buf);
        return false;
    }
    return false;
}

static char *android_copy_error_log_trimmed(const char *raw, const char *fallback) {
    const char *src = (raw && raw[0]) ? raw : fallback;
    if (!src || !src[0]) return NULL;

    /* Strip ANSI CSI escapes and normalize \r\n so the popover shows clean error text. */
    size_t slen = strlen(src);
    char *clean = (char *)malloc(slen + 1);
    if (!clean) return NULL;
    size_t w = 0;
    for (size_t i = 0; i < slen; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == 0x1b && i + 1 < slen && src[i + 1] == '[') {
            i += 2;
            while (i < slen && !((unsigned char)src[i] >= 0x40 && (unsigned char)src[i] <= 0x7e)) {
                ++i;
            }
            continue;
        }
        if (c == '\r') {
            if (i + 1 < slen && src[i + 1] == '\n') continue;
            clean[w++] = '\n';
            continue;
        }
        clean[w++] = (char)c;
    }
    clean[w] = '\0';

    const char *s = clean;
    const char *e = clean + w;
    while (s < e && (*s == ' ' || *s == '\t' || *s == '\n')) ++s;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n')) --e;
    if (s == e) {
        free(clean);
        if (fallback && fallback[0] && src != fallback) {
            return android_copy_error_log_trimmed(fallback, NULL);
        }
        return NULL;
    }

    static const size_t k_max_log = 16384;
    size_t len = (size_t)(e - s);
    bool truncated = false;
    if (len > k_max_log) {
        s = e - k_max_log;
        const char *nl = (const char *)memchr(s, '\n', (size_t)(e - s));
        if (nl && nl + 1 < e) s = nl + 1;
        len = (size_t)(e - s);
        truncated = true;
    }

    static const char k_prefix[] = "... (truncated)\n";
    size_t plen = truncated ? (sizeof(k_prefix) - 1) : 0;
    char *out = (char *)malloc(plen + len + 1);
    if (!out) {
        free(clean);
        return NULL;
    }
    if (plen > 0) memcpy(out, k_prefix, plen);
    memcpy(out + plen, s, len);
    out[plen + len] = '\0';
    free(clean);
    return out;
}

static void run_finish(mcode_android_mgr *mgr, bool ok, bool cancelled,
                       const char *status, const char *full_log) {
    char *log_copy = (!ok && !cancelled) ? android_copy_error_log_trimmed(full_log, status) : NULL;
    mcode_mutex_lock(&mgr->mu);
    mgr->app_running = false;
    mgr->run_thread_done = true;
    mgr->app_run_stage[0] = '\0';
    mgr->app_run_status_ok = ok;
    mgr->app_run_cancelled = cancelled;
    snprintf(mgr->app_run_status, sizeof mgr->app_run_status, "%s", status ? status : "");
    free(mgr->app_run_error_log);
    mgr->app_run_error_log = log_copy;
    mgr->app_run_status_seq++;
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
}

typedef struct {
    char project_root[MCODE_PATH_MAX];
    char gradle_root[MCODE_PATH_MAX];
    char module[128];
    char task[192];
    char adb_path[1024];
    char sdk_root[1024];
    char java_home[1024];
    char serial[MCODE_ANDROID_SERIAL_MAX];
    char abi[64];
    char apk_path[2048];
    char app_id[256];
    char component[320];
    char wrapper_path[2048];
    char env_ah[1088];
    char env_asr[1088];
    char env_jh[1088];
    char *env_path;
} android_run_work;

static void *app_run_thread_main(void *arg) {
    mcode_android_mgr *mgr = (mcode_android_mgr *)arg;
    android_run_work *w = (android_run_work *)calloc(1, sizeof *w);
    if (!w) {
        run_finish(mgr, false, false, "Out of memory starting Android run.", NULL);
        return NULL;
    }

    mcode_mutex_lock(&mgr->mu);
    snprintf(w->project_root, sizeof w->project_root, "%s", mgr->run_pending_root);
    mgr->error[0] = '\0';
    mcode_mutex_unlock(&mgr->mu);

    detect_gradle_root_and_module(w->project_root, w->gradle_root, sizeof w->gradle_root,
                                  w->module, sizeof w->module);
    if (w->module[0]) {
        snprintf(w->task, sizeof w->task, ":%s:assembleDebug", w->module);
    } else {
        snprintf(w->task, sizeof w->task, "assembleDebug");
    }

    /* 1. Wait for initial SDK/device discovery if not completed yet */
    run_set_stage(mgr, "Checking Android device...");
    mcode_mutex_lock(&mgr->mu);
    if (mgr->discover_gen == 0) {
        mgr->refresh_requested = true;
        mcode_cond_broadcast(&mgr->cond);
    }
    double disc_deadline = mcode_now_mono() + 20.0;
    while (!mgr->shutdown && !mgr->run_cancel && mgr->discover_gen == 0 &&
           mcode_now_mono() < disc_deadline) {
        (void)mcode_cond_timedwait_ms(&mgr->cond, &mgr->mu, 100);
    }
    bool has_adb = mgr->has_adb;
    snprintf(w->adb_path, sizeof w->adb_path, "%s", mgr->adb_path);
    snprintf(w->sdk_root, sizeof w->sdk_root, "%s", mgr->sdk_root);
    bool connected = mgr->connected;
    snprintf(w->serial, sizeof w->serial, "%s", mgr->selected_serial);
    bool launching = mgr->launching;
    int avd_count = mgr->avd_count;
    char first_avd[MCODE_ANDROID_NAME_MAX] = "";
    char first_avd_disp[MCODE_ANDROID_NAME_MAX] = "";
    if (avd_count > 0) {
        snprintf(first_avd, sizeof first_avd, "%s", mgr->avds[0].name);
        snprintf(first_avd_disp, sizeof first_avd_disp, "%s",
                 mgr->avds[0].display_name[0] ? mgr->avds[0].display_name : mgr->avds[0].name);
    }
    mcode_mutex_unlock(&mgr->mu);

    if (run_is_cancelled(mgr)) {
        free(w);
        run_finish(mgr, false, true, "Run cancelled.", NULL);
        return NULL;
    }

    /* Fallback to project's local.properties sdk.dir when SDK wasn't found globally */
    if (!has_adb) {
        const char *ov = getenv("MCODE_ANDROID_ADB");
        bool test_disabled = ov && (strcmp(ov, "__disabled__") == 0 || strcmp(ov, "none") == 0);
        char local_sdk[1024] = "";
        if (!test_disabled &&
            mcode_android_read_local_sdk_dir(w->gradle_root, local_sdk, sizeof local_sdk) &&
            try_sdk_tool(local_sdk, "platform-tools/adb", "platform-tools\\adb.exe",
                         w->adb_path, sizeof w->adb_path)) {
            has_adb = true;
            snprintf(w->sdk_root, sizeof w->sdk_root, "%s", local_sdk);
        }
    }
    if (!has_adb || !w->adb_path[0]) {
        free(w);
        run_finish(mgr, false, false, "Android SDK not found. Configure SDK path in Settings.", NULL);
        return NULL;
    }

    /* Build toolchain environment: ANDROID_HOME, ANDROID_SDK_ROOT, JAVA_HOME (+ JBR bin in PATH) */
    const char *envp[6];
    int envc = 0;
    if (w->sdk_root[0]) {
        snprintf(w->env_ah, sizeof w->env_ah, "ANDROID_HOME=%s", w->sdk_root);
        snprintf(w->env_asr, sizeof w->env_asr, "ANDROID_SDK_ROOT=%s", w->sdk_root);
        envp[envc++] = w->env_ah;
        envp[envc++] = w->env_asr;
    }
    if (mcode_android_resolve_java_home(w->java_home, sizeof w->java_home)) {
        snprintf(w->env_jh, sizeof w->env_jh, "JAVA_HOME=%s", w->java_home);
        envp[envc++] = w->env_jh;
        const char *old_path = getenv("PATH");
        size_t need = strlen(w->java_home) + (old_path ? strlen(old_path) : 0) + 32;
        w->env_path = (char *)malloc(need);
        if (w->env_path) {
#ifdef _WIN32
            snprintf(w->env_path, need, "PATH=%s\\bin;%s", w->java_home, old_path ? old_path : "");
#else
            snprintf(w->env_path, need, "PATH=%s/bin:%s", w->java_home, old_path ? old_path : "");
#endif
            envp[envc++] = w->env_path;
        }
    }
    envp[envc] = NULL;

    /* 2. Ensure device / emulator is running & finished booting (boot_completed + pm path android) */
    bool launched_here = false;
    if (!connected || !w->serial[0]) {
        if (!launching && avd_count > 0 && first_avd[0]) {
            char msg[128];
            snprintf(msg, sizeof msg, "Starting %.96s...", first_avd_disp);
            run_set_stage(mgr, msg);
            mcode_android_launch_avd(mgr, first_avd);
            launched_here = true;
        } else if (!launching && avd_count == 0) {
            free(w->env_path);
            free(w);
            run_finish(mgr, false, false,
                       "No Android device or AVD found. Create an AVD or connect a device.",
                       NULL);
            return NULL;
        } else {
            run_set_stage(mgr, "Waiting for Android emulator...");
        }

        double connect_deadline = mcode_now_mono() + 180.0;
        while (!run_is_cancelled(mgr) && mcode_now_mono() < connect_deadline) {
            mcode_mutex_lock(&mgr->mu);
            connected = mgr->connected && mgr->selected_serial[0] != '\0';
            if (connected) {
                snprintf(w->serial, sizeof w->serial, "%s", mgr->selected_serial);
            }
            bool still_launching = mgr->launching;
            char launch_err[MCODE_ANDROID_ERR_MAX];
            snprintf(launch_err, sizeof launch_err, "%s", mgr->error);
            if (launched_here && !connected && !still_launching && launch_err[0]) {
                mgr->error[0] = '\0';
            }
            if (!connected && !mgr->shutdown && !mgr->run_cancel) {
                (void)mcode_cond_timedwait_ms(&mgr->cond, &mgr->mu, 300);
            }
            mcode_mutex_unlock(&mgr->mu);
            if (connected) break;
            if (launched_here && !still_launching && launch_err[0]) {
                free(w->env_path);
                free(w);
                run_finish(mgr, false, false, launch_err, NULL);
                return NULL;
            }
        }
        if (run_is_cancelled(mgr)) {
            free(w->env_path);
            free(w);
            run_finish(mgr, false, true, "Run cancelled.", NULL);
            return NULL;
        }
        if (!connected || !w->serial[0]) {
            free(w->env_path);
            free(w);
            run_finish(mgr, false, false, "Timed out waiting for Android emulator to start.", NULL);
            return NULL;
        }
    }

    /* Wait for Android boot_completed (emulators) and PackageManager readiness */
    bool is_emu = (strncmp(w->serial, "emulator-", 9) == 0);
    run_set_stage(mgr, is_emu ? "Waiting for Android to finish booting..."
                              : "Checking Android device...");
    double boot_deadline = mcode_now_mono() + 180.0;
    bool dev_ready = false;
    while (!run_is_cancelled(mgr) && mcode_now_mono() < boot_deadline) {
        bool boot_ok = !is_emu;
        if (is_emu) {
            const char *bargv[] = { w->adb_path, "-s", w->serial,
                                    "shell", "getprop", "sys.boot_completed", NULL };
            int ec = -1;
            char *buf = NULL;
            if (run_proc_cancellable_ex(mgr, PROC_SLOT_RUN, bargv, NULL, envp,
                                        true, 1024, 5000, &ec, &buf, NULL) &&
                ec == 0 && buf) {
                const char *p = buf;
                while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
                if (*p == '1' && (p[1] == '\0' || isspace((unsigned char)p[1]))) {
                    boot_ok = true;
                }
            }
            free(buf);
        }
        if (boot_ok) {
            const char *pargv[] = { w->adb_path, "-s", w->serial,
                                    "shell", "pm", "path", "android", NULL };
            int ec = -1;
            char *buf = NULL;
            if (run_proc_cancellable_ex(mgr, PROC_SLOT_RUN, pargv, NULL, envp,
                                        true, 4096, 10000, &ec, &buf, NULL) &&
                ec == 0 && buf && strstr(buf, "package:") != NULL) {
                dev_ready = true;
            }
            free(buf);
            if (dev_ready) break;
        }
        run_sleep_cancellable_ms(mgr, 1000);
    }
    if (run_is_cancelled(mgr)) {
        free(w->env_path);
        free(w);
        run_finish(mgr, false, true, "Run cancelled.", NULL);
        return NULL;
    }
    if (!dev_ready) {
        free(w->env_path);
        free(w);
        run_finish(mgr, false, false,
                   "Android package manager did not become ready. Wait for the device to finish starting.",
                   NULL);
        return NULL;
    }

    /* 3. Build debug APK via Gradle wrapper (/bin/sh on POSIX avoids chmod +x issues) */
    {
        char stage[128];
        snprintf(stage, sizeof stage, "Building %.96s...", w->task);
        run_set_stage(mgr, stage);
    }
    size_t glen = trim_root_len(w->gradle_root);
#ifdef _WIN32
    bool has_wrapper = join_root_rel(w->gradle_root, glen, "gradlew.bat",
                                     w->wrapper_path, sizeof w->wrapper_path) &&
                       path_is_file(w->wrapper_path);
    const char *gargv[5];
    int gargc = 0;
    if (has_wrapper) {
        gargv[gargc++] = w->wrapper_path;
    } else {
        gargv[gargc++] = "gradle";
    }
    gargv[gargc++] = w->task;
    gargv[gargc++] = "--console=plain";
    gargv[gargc] = NULL;
#else
    bool has_wrapper = join_root_rel(w->gradle_root, glen, "gradlew",
                                     w->wrapper_path, sizeof w->wrapper_path) &&
                       path_is_file(w->wrapper_path);
    const char *gargv[6];
    int gargc = 0;
    if (has_wrapper) {
        gargv[gargc++] = "/bin/sh";
        gargv[gargc++] = w->wrapper_path;
    } else {
        gargv[gargc++] = "gradle";
    }
    gargv[gargc++] = w->task;
    gargv[gargc++] = "--console=plain";
    gargv[gargc] = NULL;
#endif
    int gec = -1;
    char *gout = NULL;
    bool gok = run_proc_cancellable_ex(mgr, PROC_SLOT_RUN, gargv, w->gradle_root, envp,
                                       true, 2 * 1024 * 1024, 20 * 60 * 1000, &gec, &gout, NULL);
    if (run_is_cancelled(mgr)) {
        free(gout);
        free(w->env_path);
        free(w);
        run_finish(mgr, false, true, "Run cancelled.", NULL);
        return NULL;
    }
    if (!gok || gec != 0) {
        char err[MCODE_ANDROID_ERR_MAX];
        char summary[192];
        summarize_failure_output(gout, "Gradle build failed.", summary, sizeof summary);
        snprintf(err, sizeof err, "Build failed: %s", summary);
        run_finish(mgr, false, false, err, gout);
        free(gout);
        free(w->env_path);
        free(w);
        return NULL;
    }
    free(gout);

    /* 4. Locate debug APK (matching device ABI if split) and resolve applicationId */
    {
        const char *abi_argv[] = { w->adb_path, "-s", w->serial,
                                   "shell", "getprop", "ro.product.cpu.abi", NULL };
        int ec = -1;
        char *buf = NULL;
        if (run_proc_cancellable_ex(mgr, PROC_SLOT_RUN, abi_argv, NULL, envp,
                                    true, 256, 3000, &ec, &buf, NULL) &&
            ec == 0 && buf) {
            const char *s = buf;
            while (*s && isspace((unsigned char)*s)) ++s;
            size_t l = strlen(s);
            while (l > 0 && isspace((unsigned char)s[l - 1])) --l;
            if (l > 0 && l < sizeof w->abi) {
                memcpy(w->abi, s, l);
                w->abi[l] = '\0';
            }
        }
        free(buf);
    }

    bool found_apk = mcode_android_find_debug_apk(w->gradle_root, w->module, w->abi,
                                                  w->apk_path, sizeof w->apk_path,
                                                  w->app_id, sizeof w->app_id);
    if (!found_apk && w->module[0]) {
        found_apk = mcode_android_find_debug_apk(w->gradle_root, NULL, w->abi,
                                                 w->apk_path, sizeof w->apk_path,
                                                 w->app_id, sizeof w->app_id);
    }
    if (!found_apk) {
        free(w->env_path);
        free(w);
        run_finish(mgr, false, false,
                   "Build succeeded, but no debug APK metadata was found in build/outputs/apk.",
                   NULL);
        return NULL;
    }
    if (!w->app_id[0]) {
        (void)extract_aapt_package_id(mgr, w->sdk_root, w->apk_path, envp,
                                      w->app_id, sizeof w->app_id);
    }
    if (!w->app_id[0]) {
        (void)mcode_android_detect_app_id(w->project_root, w->app_id, sizeof w->app_id);
    }
    if (!is_valid_android_app_id(w->app_id)) {
        free(w->env_path);
        free(w);
        run_finish(mgr, false, false, "Could not determine application ID from built debug APK.", NULL);
        return NULL;
    }

    /* 5. Install APK with -r -t (allows debug/testOnly APKs) */
    {
        const char *s1 = strrchr(w->apk_path, '/');
        const char *s2 = strrchr(w->apk_path, '\\');
        const char *s = (s2 && (!s1 || s2 > s1)) ? s2 : s1;
        const char *base = s ? (s + 1) : w->apk_path;
        char stage[128];
        snprintf(stage, sizeof stage, "Installing %.96s...", base);
        run_set_stage(mgr, stage);
    }
    {
        const char *iargv[] = { w->adb_path, "-s", w->serial,
                                "install", "-r", "-t", w->apk_path, NULL };
        int ec = -1;
        char *out = NULL;
        bool ok = run_proc_cancellable_ex(mgr, PROC_SLOT_RUN, iargv, NULL, envp,
                                          true, 65536, ANDROID_APK_TIMEOUT_MS, &ec, &out, NULL);
        if (run_is_cancelled(mgr)) {
            free(out);
            free(w->env_path);
            free(w);
            run_finish(mgr, false, true, "Run cancelled.", NULL);
            return NULL;
        }
        if (!ok || ec != 0 || !mcode_android_install_output_ok(out)) {
            char err[MCODE_ANDROID_ERR_MAX];
            char summary[192];
            summarize_failure_output(out, "APK installation failed.", summary, sizeof summary);
            snprintf(err, sizeof err, "Install failed: %s", summary);
            run_finish(mgr, false, false, err, out);
            free(out);
            free(w->env_path);
            free(w);
            return NULL;
        }
        free(out);
    }

    /* 6. Resolve launcher activity, force-stop old instance, and launch with am start -W */
    {
        char stage[128];
        snprintf(stage, sizeof stage, "Launching %.96s...", w->app_id);
        run_set_stage(mgr, stage);
    }
    {
        const char *rargv[] = { w->adb_path, "-s", w->serial,
                                "shell", "cmd", "package", "resolve-activity", "--brief",
                                "-a", "android.intent.action.MAIN",
                                "-c", "android.intent.category.LAUNCHER",
                                w->app_id, NULL };
        int ec = -1;
        char *out = NULL;
        if (run_proc_cancellable_ex(mgr, PROC_SLOT_RUN, rargv, NULL, envp,
                                    true, 16384, 15000, &ec, &out, NULL) &&
            ec == 0 && out) {
            (void)mcode_android_parse_resolved_activity(out, w->app_id,
                                                        w->component, sizeof w->component);
        }
        free(out);
    }
    if (run_is_cancelled(mgr)) {
        free(w->env_path);
        free(w);
        run_finish(mgr, false, true, "Run cancelled.", NULL);
        return NULL;
    }

    {
        const char *fargv[] = { w->adb_path, "-s", w->serial,
                                "shell", "am", "force-stop", w->app_id, NULL };
        int ec = -1;
        (void)run_proc_cancellable_ex(mgr, PROC_SLOT_RUN, fargv, NULL, envp,
                                      true, 4096, 15000, &ec, NULL, NULL);
    }
    if (run_is_cancelled(mgr)) {
        free(w->env_path);
        free(w);
        run_finish(mgr, false, true, "Run cancelled.", NULL);
        return NULL;
    }

    if (w->component[0]) {
        const char *largv[] = { w->adb_path, "-s", w->serial,
                                "shell", "am", "start", "-W", "-n", w->component,
                                "-a", "android.intent.action.MAIN",
                                "-c", "android.intent.category.LAUNCHER", NULL };
        int ec = -1;
        char *out = NULL;
        bool ok = run_proc_cancellable_ex(mgr, PROC_SLOT_RUN, largv, NULL, envp,
                                          true, 16384, 30000, &ec, &out, NULL);
        if (run_is_cancelled(mgr)) {
            free(out);
            free(w->env_path);
            free(w);
            run_finish(mgr, false, true, "Run cancelled.", NULL);
            return NULL;
        }
        if (!ok || ec != 0 || !mcode_android_launch_output_ok(out)) {
            char err[MCODE_ANDROID_ERR_MAX];
            char summary[192];
            summarize_failure_output(out, "Could not launch app.", summary, sizeof summary);
            snprintf(err, sizeof err, "Launch failed: %s", summary);
            run_finish(mgr, false, false, err, out);
            free(out);
            free(w->env_path);
            free(w);
            return NULL;
        }
        free(out);
    } else {
        /* Fallback for older Android images where cmd package resolve-activity is unavailable */
        const char *margv[] = { w->adb_path, "-s", w->serial,
                                "shell", "monkey", "-p", w->app_id,
                                "-c", "android.intent.category.LAUNCHER", "1", NULL };
        int ec = -1;
        char *out = NULL;
        bool ok = run_proc_cancellable_ex(mgr, PROC_SLOT_RUN, margv, NULL, envp,
                                          true, 16384, 30000, &ec, &out, NULL);
        if (run_is_cancelled(mgr)) {
            free(out);
            free(w->env_path);
            free(w);
            run_finish(mgr, false, true, "Run cancelled.", NULL);
            return NULL;
        }
        if (!ok || ec != 0) {
            char err[MCODE_ANDROID_ERR_MAX];
            snprintf(err, sizeof err, "No valid launcher activity found for %s.", w->app_id);
            run_finish(mgr, false, false, err, out);
            free(out);
            free(w->env_path);
            free(w);
            return NULL;
        }
        free(out);
    }

    /* Filter Logcat to the launched app so only its process logs stream in */
    mcode_android_set_logcat_app(mgr, w->app_id);

    char done_msg[MCODE_ANDROID_ERR_MAX];
    snprintf(done_msg, sizeof done_msg, "Launched %.160s on %.48s", w->app_id, w->serial);
    free(w->env_path);
    free(w);
    run_finish(mgr, true, false, done_msg, NULL);
    return NULL;
}

static void reap_finished_run_thread(mcode_android_mgr *mgr) {
    mcode_thread_handle old_th;
    bool join_old = false;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->run_thread_valid && mgr->run_thread_done) {
        old_th = mgr->run_thread;
        mgr->run_thread_valid = false;
        mgr->run_thread_done = false;
        join_old = true;
    }
    mcode_mutex_unlock(&mgr->mu);
    if (join_old) mcode_thread_join(old_th);
}

bool mcode_android_run_debug(mcode_android_mgr *mgr, const char *project_root) {
    if (!mgr || !project_root || !project_root[0]) return false;
    reap_finished_run_thread(mgr);

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || mgr->app_running) {
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    mgr->app_running = true;
    mgr->run_cancel = false;
    mgr->run_thread_done = false;
    mgr->app_run_cancelled = false;
    free(mgr->app_run_error_log);
    mgr->app_run_error_log = NULL;
    snprintf(mgr->run_pending_root, sizeof mgr->run_pending_root, "%s", project_root);
    snprintf(mgr->app_run_stage, sizeof mgr->app_run_stage, "Starting Android run...");
    bool spawned = mcode_thread_create(&mgr->run_thread, app_run_thread_main, mgr);
    if (spawned) {
        mgr->run_thread_valid = true;
    } else {
        mgr->app_running = false;
        mgr->app_run_stage[0] = '\0';
        mgr->app_run_status_ok = false;
        snprintf(mgr->app_run_status, sizeof mgr->app_run_status,
                 "Failed to start Android run worker thread.");
        mgr->app_run_error_log = android_copy_error_log_trimmed(mgr->app_run_status, NULL);
        mgr->app_run_status_seq++;
    }
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
    return spawned;
}

char *mcode_android_copy_run_error_log(mcode_android_mgr *mgr) {
    if (!mgr) return NULL;
    char *copy = NULL;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->app_run_error_log && mgr->app_run_error_log[0]) {
        size_t len = strlen(mgr->app_run_error_log);
        copy = (char *)malloc(len + 1);
        if (copy) memcpy(copy, mgr->app_run_error_log, len + 1);
    }
    mcode_mutex_unlock(&mgr->mu);
    return copy;
}

void mcode_android_cancel_run(mcode_android_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->run_cancel = true;
    if (mgr->active_run_proc) mcode_proc_kill(mgr->active_run_proc);
    mcode_cond_broadcast(&mgr->cond);
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
}

/* ---- Keystore Resolution, Creation & Async Signed Release AAB Builder ---- */

static void expand_user_path(const char *raw, const char *base_dir, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!raw) return;
    while (*raw && isspace((unsigned char)*raw)) ++raw;
    size_t len = strlen(raw);
    while (len > 0 && isspace((unsigned char)raw[len - 1])) --len;
    if (len == 0) return;

    char expanded[2048];
    if (raw[0] == '~' && (len == 1 || raw[1] == '/' || raw[1] == '\\')) {
        const char *home = getenv("HOME");
#ifdef _WIN32
        if (!home || !home[0]) home = getenv("USERPROFILE");
#endif
        if (home && home[0]) {
            snprintf(expanded, sizeof expanded, "%s%.*s", home, (int)(len - 1), raw + 1);
        } else {
            snprintf(expanded, sizeof expanded, "%.*s", (int)len, raw);
        }
    } else {
        snprintf(expanded, sizeof expanded, "%.*s", (int)len, raw);
    }

    bool is_abs = (expanded[0] == '/' || expanded[0] == '\\' ||
                   (isalpha((unsigned char)expanded[0]) && expanded[1] == ':'));
    if (!is_abs && base_dir && base_dir[0]) {
        size_t blen = trim_root_len(base_dir);
        snprintf(out, cap, "%.*s/%s", (int)blen, base_dir, expanded);
    } else {
        snprintf(out, cap, "%s", expanded);
    }
}

bool mcode_android_resolve_keytool(char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!out || cap < 8) return false;

    const char *ov = getenv("MCODE_ANDROID_KEYTOOL");
    if (ov && ov[0]) {
        if (strcmp(ov, "__disabled__") == 0 || strcmp(ov, "none") == 0) return false;
        return mcode_find_executable(ov, out, cap);
    }

    char jh[1024] = "";
    if (mcode_android_resolve_java_home(jh, sizeof jh)) {
        char cand[2048];
#ifdef _WIN32
        int n = snprintf(cand, sizeof cand, "%s\\bin\\keytool.exe", jh);
#else
        int n = snprintf(cand, sizeof cand, "%s/bin/keytool", jh);
#endif
        if (n > 0 && (size_t)n < sizeof cand && path_is_file(cand)) {
            snprintf(out, cap, "%s", cand);
            return true;
        }
    }
    return mcode_find_executable("keytool", out, cap);
}

static void append_dname_val(mcode_str *out, const char *s) {
    if (!out || !s) return;
    while (*s == ' ' || *s == '\t') ++s;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) --len;
    for (size_t i = 0; i < len; ++i) {
        char c = s[i];
        if (c == '\r' || c == '\n') continue;
        if (c == ',' || c == '+' || c == '"' || c == '\\' ||
            c == '<' || c == '>' || c == ';' || c == '=' ||
            (i == 0 && c == '#')) {
            mcode_str_append(out, "\\", 1);
        }
        mcode_str_append(out, &c, 1);
    }
}

static bool str_has_ctrl_chars(const char *s) {
    if (!s) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p < 0x20 || *p == 0x7f) return true;
    }
    return false;
}

bool mcode_android_create_keystore(const char *store_path, const char *store_pass,
                                   const char *key_alias, const char *key_pass,
                                   const char *common_name, const char *org_name,
                                   int validity_years,
                                   char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';

    char resolved_path[1024] = "";
    expand_user_path(store_path, NULL, resolved_path, sizeof resolved_path);
    if (!resolved_path[0] || str_has_ctrl_chars(resolved_path)) {
        snprintf(err, err_cap, "Enter a valid destination path for the keystore file.");
        return false;
    }
    if (path_exists(resolved_path)) {
        snprintf(err, err_cap, "Keystore file already exists. Choose a different path.");
        return false;
    }
    if (!store_pass || strlen(store_pass) < 6 || str_has_ctrl_chars(store_pass)) {
        snprintf(err, err_cap, "Keystore password must be at least 6 characters.");
        return false;
    }
    const char *eff_key_pass = (key_pass && key_pass[0]) ? key_pass : store_pass;
    if (strlen(eff_key_pass) < 6 || str_has_ctrl_chars(eff_key_pass)) {
        snprintf(err, err_cap, "Key password must be at least 6 characters.");
        return false;
    }
    if (!key_alias || !key_alias[0] || str_has_ctrl_chars(key_alias)) {
        snprintf(err, err_cap, "Enter a key alias (for example: upload).");
        return false;
    }
    if (!common_name || !common_name[0]) {
        snprintf(err, err_cap, "Enter a certificate name (CN).");
        return false;
    }
    if (validity_years < 1) validity_years = 25;
    if (validity_years > 100) validity_years = 100;

    char keytool[1024] = "";
    if (!mcode_android_resolve_keytool(keytool, sizeof keytool)) {
        snprintf(err, err_cap, "Could not find keytool (install JDK or Android Studio).");
        return false;
    }

    /* Ensure parent directory exists */
    const char *s1 = strrchr(resolved_path, '/');
    const char *s2 = strrchr(resolved_path, '\\');
    const char *sep = (s2 && (!s1 || s2 > s1)) ? s2 : s1;
    if (sep && sep > resolved_path) {
        char parent[1024];
        size_t plen = (size_t)(sep - resolved_path);
        if (plen < sizeof parent) {
            memcpy(parent, resolved_path, plen);
            parent[plen] = '\0';
            if (plen > 0 && !(plen == 2 && parent[1] == ':') &&
                !path_is_dir(parent) && !mcode_mkdir_p(parent)) {
                snprintf(err, err_cap, "Could not create parent folder for keystore.");
                return false;
            }
        }
    }

    mcode_str dname;
    mcode_str_init(&dname);
    mcode_str_append_cstr(&dname, "CN=");
    append_dname_val(&dname, common_name);
    if (org_name && org_name[0]) {
        const char *o = org_name;
        while (*o == ' ' || *o == '\t') ++o;
        if (*o) {
            mcode_str_append_cstr(&dname, ", O=");
            append_dname_val(&dname, o);
        }
    }

    char days_str[24];
    snprintf(days_str, sizeof days_str, "%d", validity_years * 365);
    bool same_pass = (strcmp(store_pass, eff_key_pass) == 0);
    const char *storetype = same_pass ? "PKCS12" : "JKS";

    /* Pass passwords via environment variables so they never appear in process argv. */
    char env_sp[192], env_kp[192], env_jh[1088];
    snprintf(env_sp, sizeof env_sp, "MCODE_KS_STOREPASS=%s", store_pass);
    snprintf(env_kp, sizeof env_kp, "MCODE_KS_KEYPASS=%s", eff_key_pass);
    const char *envp[4];
    int envc = 0;
    envp[envc++] = env_sp;
    envp[envc++] = env_kp;
    char jh[1024] = "";
    if (mcode_android_resolve_java_home(jh, sizeof jh)) {
        snprintf(env_jh, sizeof env_jh, "JAVA_HOME=%s", jh);
        envp[envc++] = env_jh;
    }
    envp[envc] = NULL;

    const char *argv[] = {
        keytool, "-genkeypair", "-noprompt",
        "-keystore", resolved_path,
        "-storetype", storetype,
        "-keyalg", "RSA",
        "-keysize", "2048",
        "-validity", days_str,
        "-alias", key_alias,
        "-dname", mcode_str_cstr(&dname),
        "-storepass:env", "MCODE_KS_STOREPASS",
        "-keypass:env", "MCODE_KS_KEYPASS",
        NULL
    };

    int ec = -1;
    char *out = NULL;
    bool ran = mcode_proc_run_capture_env(argv, NULL, envp, true, &ec, &out, NULL);
    memset(env_sp, 0, sizeof env_sp);
    memset(env_kp, 0, sizeof env_kp);
    mcode_str_free(&dname);

    if (!ran || ec != 0 || !path_is_file(resolved_path)) {
        char summary[192];
        summarize_failure_output(out, "keytool failed to create keystore.", summary, sizeof summary);
        snprintf(err, err_cap, "%s", summary);
        free(out);
        return false;
    }
    free(out);
#ifndef _WIN32
    (void)chmod(resolved_path, 0600);
#endif
    return true;
}

static bool str_starts_with_icase(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
        s++;
        prefix++;
    }
    return true;
}

static void alias_list_add_unique(char (*out_aliases)[128], int max_aliases,
                                  int *count, const char *alias) {
    if (!out_aliases || !count || *count >= max_aliases || !alias || !alias[0]) return;
    for (int i = 0; i < *count; ++i) {
        if (strcmp(out_aliases[i], alias) == 0) return;
    }
    snprintf(out_aliases[*count], 128, "%s", alias);
    (*count)++;
}

int mcode_android_parse_keytool_aliases(const char *output,
                                        char (*out_aliases)[128], int max_aliases) {
    if (!output || !out_aliases || max_aliases <= 0) return 0;
    int count = 0;
    char pending[128] = "";
    const char *p = output;
    while (*p && count < max_aliases) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
        const char *s = p;
        while (len > 0 && (*s == ' ' || *s == '\t')) { s++; len--; }

        char line[512];
        size_t take = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
        memcpy(line, s, take);
        line[take] = '\0';

        if (str_starts_with_icase(line, "Alias name:")) {
            if (pending[0]) {
                alias_list_add_unique(out_aliases, max_aliases, &count, pending);
                pending[0] = '\0';
            }
            const char *val = line + strlen("Alias name:");
            while (*val == ' ' || *val == '\t') val++;
            snprintf(pending, sizeof pending, "%s", val);
        } else if (str_starts_with_icase(line, "Entry type:") && pending[0]) {
            if (!str_contains_icase(line, "trustedCertEntry")) {
                alias_list_add_unique(out_aliases, max_aliases, &count, pending);
            }
            pending[0] = '\0';
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (pending[0] && count < max_aliases) {
        alias_list_add_unique(out_aliases, max_aliases, &count, pending);
    }
    return count;
}

bool mcode_android_list_keystore_aliases(const char *store_path, const char *project_root,
                                         const char *store_pass,
                                         char (*out_aliases)[128], int max_aliases,
                                         int *out_count, char *err, size_t err_cap) {
    if (out_count) *out_count = 0;
    if (err && err_cap > 0) err[0] = '\0';
    if (!out_aliases || max_aliases <= 0) return false;

    char resolved_path[1024] = "";
    expand_user_path(store_path, project_root, resolved_path, sizeof resolved_path);
    if (!resolved_path[0] || !path_is_file(resolved_path)) {
        snprintf(err, err_cap, "Keystore file not found.");
        return false;
    }
    if (!store_pass || !store_pass[0] || str_has_ctrl_chars(store_pass)) {
        snprintf(err, err_cap, "Enter the keystore password first to list aliases.");
        return false;
    }
    char keytool[1024] = "";
    if (!mcode_android_resolve_keytool(keytool, sizeof keytool)) {
        snprintf(err, err_cap, "Could not find keytool (install JDK or Android Studio).");
        return false;
    }

    char env_sp[192], env_jh[1088];
    snprintf(env_sp, sizeof env_sp, "MCODE_KS_STOREPASS=%s", store_pass);
    const char *envp[3];
    int envc = 0;
    envp[envc++] = env_sp;
    char jh[1024] = "";
    if (mcode_android_resolve_java_home(jh, sizeof jh)) {
        snprintf(env_jh, sizeof env_jh, "JAVA_HOME=%s", jh);
        envp[envc++] = env_jh;
    }
    envp[envc] = NULL;

    const char *argv[] = {
        keytool, "-list", "-v",
        "-J-Duser.language=en",
        "-J-Duser.country=US",
        "-keystore", resolved_path,
        "-storepass:env", "MCODE_KS_STOREPASS",
        NULL
    };
    int ec = -1;
    char *out = NULL;
    bool ran = mcode_proc_run_capture_env(argv, NULL, envp, true, &ec, &out, NULL);
    memset(env_sp, 0, sizeof env_sp);

    if (!ran || ec != 0) {
        if (out && str_contains_icase(out, "unable to locate a java runtime")) {
            snprintf(err, err_cap, "Java runtime (keytool) not found. Install a JDK or Android Studio.");
        } else if (out && (str_contains_icase(out, "password was incorrect") ||
                           str_contains_icase(out, "mac verification failed"))) {
            snprintf(err, err_cap, "Incorrect keystore password.");
        } else {
            char summary[192];
            summarize_failure_output(out, "Could not read aliases from keystore.",
                                     summary, sizeof summary);
            snprintf(err, err_cap, "%s", summary);
        }
        free(out);
        return false;
    }

    int count = mcode_android_parse_keytool_aliases(out, out_aliases, max_aliases);
    free(out);
    if (out_count) *out_count = count;
    return true;
}

static bool classify_keytool_verify_result(bool ran, int ec, const char *out,
                                           const char *key_alias,
                                           bool *out_missing_java,
                                           char *err, size_t err_cap) {
    if (out_missing_java) *out_missing_java = false;
    if (out && str_contains_icase(out, "different store and key passwords not supported for pkcs12")) {
        snprintf(err, err_cap,
                 "For PKCS12 keystores, the key password must match the keystore password.");
        return false;
    }
    if (ran && ec == 0) return true;
    if (out && str_contains_icase(out, "unable to locate a java runtime")) {
        if (out_missing_java) *out_missing_java = true;
        snprintf(err, err_cap, "Java runtime (keytool) not found. Install a JDK or Android Studio.");
    } else if (out && (str_contains_icase(out, "cannot recover key") ||
                       str_contains_icase(out, "unrecoverablekeyexception"))) {
        snprintf(err, err_cap, "Incorrect key password.");
    } else if (out && (str_contains_icase(out, "password was incorrect") ||
                       str_contains_icase(out, "mac verification failed"))) {
        snprintf(err, err_cap, "Incorrect keystore password.");
    } else if (out && str_contains_icase(out, "does not exist")) {
        snprintf(err, err_cap, "Key alias \"%s\" was not found in this keystore.",
                 key_alias ? key_alias : "");
    } else if (out && str_contains_icase(out, "has no key")) {
        snprintf(err, err_cap, "Alias \"%s\" is not a private signing key.",
                 key_alias ? key_alias : "");
    } else {
        char summary[192];
        summarize_failure_output(out, "Could not verify keystore credentials.",
                                 summary, sizeof summary);
        snprintf(err, err_cap, "Keystore check failed: %s", summary);
    }
    return false;
}

bool mcode_android_verify_signing(const mcode_android_signing *signing,
                                  const char *project_root,
                                  char *resolved_path_out, size_t resolved_cap,
                                  bool *out_missing_java,
                                  char *err, size_t err_cap) {
    if (resolved_path_out && resolved_cap > 0) resolved_path_out[0] = '\0';
    if (out_missing_java) *out_missing_java = false;
    if (err && err_cap > 0) err[0] = '\0';
    if (!signing) return false;

    char resolved_path[1024] = "";
    expand_user_path(signing->store_path, project_root, resolved_path, sizeof resolved_path);
    if (!resolved_path[0] || !path_is_file(resolved_path)) {
        snprintf(err, err_cap, "Keystore file not found.");
        return false;
    }
    if (!signing->store_pass[0] || str_has_ctrl_chars(signing->store_pass)) {
        snprintf(err, err_cap, "Enter the keystore password.");
        return false;
    }
    if (!signing->key_alias[0] || str_has_ctrl_chars(signing->key_alias)) {
        snprintf(err, err_cap, "Enter the key alias.");
        return false;
    }
    if (!signing->key_pass[0] || str_has_ctrl_chars(signing->key_pass)) {
        snprintf(err, err_cap, "Enter the key password.");
        return false;
    }

    char keytool[1024] = "";
    if (!mcode_android_resolve_keytool(keytool, sizeof keytool)) {
        if (out_missing_java) *out_missing_java = true;
        snprintf(err, err_cap, "Could not find keytool (install JDK or Android Studio).");
        return false;
    }

    char env_sp[192], env_kp[192], env_jh[1088];
    snprintf(env_sp, sizeof env_sp, "MCODE_KS_STOREPASS=%s", signing->store_pass);
    snprintf(env_kp, sizeof env_kp, "MCODE_KS_KEYPASS=%s", signing->key_pass);
    const char *envp[4];
    int envc = 0;
    envp[envc++] = env_sp;
    envp[envc++] = env_kp;
    char jh[1024] = "";
    if (mcode_android_resolve_java_home(jh, sizeof jh)) {
        snprintf(env_jh, sizeof env_jh, "JAVA_HOME=%s", jh);
        envp[envc++] = env_jh;
    }
    envp[envc] = NULL;

    /* keytool -certreq is read-only and decrypts the private key, verifying storepass, alias, and keypass. */
    const char *argv[] = {
        keytool, "-certreq",
        "-J-Duser.language=en",
        "-J-Duser.country=US",
        "-keystore", resolved_path,
        "-alias", signing->key_alias,
        "-storepass:env", "MCODE_KS_STOREPASS",
        "-keypass:env", "MCODE_KS_KEYPASS",
        NULL
    };
    int ec = -1;
    char *out = NULL;
    bool ran = mcode_proc_run_capture_env(argv, NULL, envp, true, &ec, &out, NULL);
    memset(env_sp, 0, sizeof env_sp);
    memset(env_kp, 0, sizeof env_kp);

    bool ok = classify_keytool_verify_result(ran, ec, out, signing->key_alias,
                                             out_missing_java, err, err_cap);
    free(out);
    if (ok && resolved_path_out && resolved_cap > 0) {
        snprintf(resolved_path_out, resolved_cap, "%s", resolved_path);
    }
    return ok;
}

static void aab_set_stage(mcode_android_mgr *mgr, const char *stage) {
    mcode_mutex_lock(&mgr->mu);
    snprintf(mgr->aab_build_stage, sizeof mgr->aab_build_stage, "%s", stage ? stage : "");
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
}

static bool aab_is_cancelled(mcode_android_mgr *mgr) {
    mcode_mutex_lock(&mgr->mu);
    bool c = mgr->shutdown || mgr->aab_cancel;
    mcode_mutex_unlock(&mgr->mu);
    return c;
}

static void aab_finish(mcode_android_mgr *mgr, bool ok, bool signing_err, bool cancelled,
                       const char *project_id, const char *aab_path,
                       const char *status, const char *full_log,
                       const mcode_android_signing *signing) {
    char *log_copy = (!ok && !cancelled) ? android_copy_error_log_trimmed(full_log, status) : NULL;
    mcode_mutex_lock(&mgr->mu);
    mgr->aab_building = false;
    mgr->aab_thread_done = true;
    mgr->aab_build_stage[0] = '\0';
    mgr->aab_build_ok = ok;
    mgr->aab_build_signing_err = signing_err;
    mgr->aab_build_cancelled = cancelled;
    snprintf(mgr->aab_build_status, sizeof mgr->aab_build_status, "%s", status ? status : "");
    snprintf(mgr->aab_built_path, sizeof mgr->aab_built_path, "%s", aab_path ? aab_path : "");
    snprintf(mgr->aab_result_project_id, sizeof mgr->aab_result_project_id,
             "%s", project_id ? project_id : "");
    free(mgr->aab_error_log);
    mgr->aab_error_log = log_copy;
    memset(&mgr->aab_result_signing, 0, sizeof mgr->aab_result_signing);
    if (ok && signing) {
        mgr->aab_result_signing = *signing;
    }
    memset(&mgr->aab_pending_signing, 0, sizeof mgr->aab_pending_signing);
    mgr->aab_build_seq++;
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
}

typedef struct {
    char project_id[MCODE_ID_MAX];
    char project_root[MCODE_PATH_MAX];
    mcode_android_project_kind kind;
    mcode_android_signing signing;
    char abs_store_path[1024];
    char gradle_root[MCODE_PATH_MAX];
    char module[128];
    char task[192];
    char sdk_root[1024];
    char java_home[1024];
    char keytool_path[1024];
    char wrapper_path[2048];
    char aab_path[1024];
    char p_file[1152];
    char p_spass[256];
    char p_alias[256];
    char p_kpass[256];
    char env_ah[1088];
    char env_asr[1088];
    char env_jh[1088];
    char env_sp[192];
    char env_kp[192];
    char *env_path;
} android_aab_work;

static void free_aab_work(android_aab_work *w) {
    if (!w) return;
    free(w->env_path);
    memset(w, 0, sizeof *w);
    free(w);
}

static bool output_looks_like_signing_error(const char *out) {
    if (!out || !out[0]) return false;
    return str_contains_icase(out, "keystore") ||
           str_contains_icase(out, "key store") ||
           str_contains_icase(out, "signing") ||
           str_contains_icase(out, "failed to read key") ||
           str_contains_icase(out, "cannot recover key") ||
           str_contains_icase(out, "password was incorrect") ||
           str_contains_icase(out, "pkcs12");
}

static void *aab_build_thread_main(void *arg) {
    mcode_android_mgr *mgr = (mcode_android_mgr *)arg;
    android_aab_work *w = (android_aab_work *)calloc(1, sizeof *w);
    if (!w) {
        aab_finish(mgr, false, false, false, "", "", "Out of memory starting AAB build.", NULL, NULL);
        return NULL;
    }

    char custom_sdk[1024] = "";
    mcode_mutex_lock(&mgr->mu);
    snprintf(w->project_id, sizeof w->project_id, "%s", mgr->aab_pending_project_id);
    snprintf(w->project_root, sizeof w->project_root, "%s", mgr->aab_pending_root);
    w->kind = mgr->aab_pending_kind;
    w->signing = mgr->aab_pending_signing;
    snprintf(w->sdk_root, sizeof w->sdk_root, "%s", mgr->sdk_root);
    snprintf(custom_sdk, sizeof custom_sdk, "%s", mgr->custom_sdk_path);
    mcode_mutex_unlock(&mgr->mu);

    expand_user_path(w->signing.store_path, w->project_root,
                     w->abs_store_path, sizeof w->abs_store_path);
    snprintf(w->signing.store_path, sizeof w->signing.store_path, "%s", w->abs_store_path);

    if (!w->abs_store_path[0] || !path_is_file(w->abs_store_path)) {
        char pid[MCODE_ID_MAX];
        snprintf(pid, sizeof pid, "%s", w->project_id);
        free_aab_work(w);
        aab_finish(mgr, false, true, false, pid, "", "Keystore file not found.", NULL, NULL);
        return NULL;
    }

    /* Resolve Gradle root & app module */
    size_t plen = trim_root_len(w->project_root);
    if (w->kind == MCODE_ANDROID_PROJ_FLUTTER ||
        w->kind == MCODE_ANDROID_PROJ_REACT_NATIVE ||
        w->kind == MCODE_ANDROID_PROJ_EXPO ||
        w->kind == MCODE_ANDROID_PROJ_CAPACITOR) {
        char adir[2048];
        if (!join_root_rel(w->project_root, plen, "android", adir, sizeof adir) ||
            !path_is_dir(adir)) {
            char pid[MCODE_ID_MAX];
            snprintf(pid, sizeof pid, "%s", w->project_id);
            const char *msg = (w->kind == MCODE_ANDROID_PROJ_EXPO)
                ? "Managed Expo project has no android/ folder. Run 'npx expo prebuild --platform android' or use EAS Build."
                : "Android Gradle folder (android/) not found in this project.";
            free_aab_work(w);
            aab_finish(mgr, false, false, false, pid, "", msg, NULL, NULL);
            return NULL;
        }
        snprintf(w->gradle_root, sizeof w->gradle_root, "%s", adir);
        detect_gradle_module_in(w->gradle_root, w->module, sizeof w->module);
    } else {
        detect_gradle_root_and_module(w->project_root, w->gradle_root, sizeof w->gradle_root,
                                      w->module, sizeof w->module);
    }
    if (w->module[0]) {
        snprintf(w->task, sizeof w->task, ":%s:bundleRelease", w->module);
    } else {
        snprintf(w->task, sizeof w->task, "bundleRelease");
    }

    /* Resolve SDK & Java toolchain environment */
    if (!w->sdk_root[0]) {
        (void)mcode_android_resolve_tools_ex(custom_sdk, NULL, 0, NULL, 0,
                                             w->sdk_root, sizeof w->sdk_root);
    }
    if (!w->sdk_root[0]) {
        (void)mcode_android_read_local_sdk_dir(w->gradle_root, w->sdk_root, sizeof w->sdk_root);
    }
    const char *envp[7];
    int envc = 0;
    if (w->sdk_root[0]) {
        snprintf(w->env_ah, sizeof w->env_ah, "ANDROID_HOME=%s", w->sdk_root);
        snprintf(w->env_asr, sizeof w->env_asr, "ANDROID_SDK_ROOT=%s", w->sdk_root);
        envp[envc++] = w->env_ah;
        envp[envc++] = w->env_asr;
    }
    if (mcode_android_resolve_java_home(w->java_home, sizeof w->java_home)) {
        snprintf(w->env_jh, sizeof w->env_jh, "JAVA_HOME=%s", w->java_home);
        envp[envc++] = w->env_jh;
        const char *old_path = getenv("PATH");
        size_t need = strlen(w->java_home) + (old_path ? strlen(old_path) : 0) + 32;
        w->env_path = (char *)malloc(need);
        if (w->env_path) {
#ifdef _WIN32
            snprintf(w->env_path, need, "PATH=%s\\bin;%s", w->java_home, old_path ? old_path : "");
#else
            snprintf(w->env_path, need, "PATH=%s/bin:%s", w->java_home, old_path ? old_path : "");
#endif
            envp[envc++] = w->env_path;
        }
    }
    envp[envc] = NULL;

    /* Fast keystore, alias & key password verification via keytool -certreq before launching Gradle */
    if (mcode_android_resolve_keytool(w->keytool_path, sizeof w->keytool_path)) {
        aab_set_stage(mgr, "Verifying keystore & key password...");
        snprintf(w->env_sp, sizeof w->env_sp, "MCODE_KS_STOREPASS=%s", w->signing.store_pass);
        snprintf(w->env_kp, sizeof w->env_kp, "MCODE_KS_KEYPASS=%s", w->signing.key_pass);
        const char *kt_env[9];
        for (int i = 0; i < envc; ++i) kt_env[i] = envp[i];
        kt_env[envc] = w->env_sp;
        kt_env[envc + 1] = w->env_kp;
        kt_env[envc + 2] = NULL;
        const char *kt_argv[] = {
            w->keytool_path, "-certreq",
            "-J-Duser.language=en",
            "-J-Duser.country=US",
            "-keystore", w->abs_store_path,
            "-alias", w->signing.key_alias,
            "-storepass:env", "MCODE_KS_STOREPASS",
            "-keypass:env", "MCODE_KS_KEYPASS",
            NULL
        };
        int kec = -1;
        char *kout = NULL;
        bool kran = run_proc_cancellable_ex(mgr, PROC_SLOT_AAB, kt_argv, NULL, kt_env,
                                            true, 32768, 15000, &kec, &kout, NULL);
        memset(w->env_sp, 0, sizeof w->env_sp);
        memset(w->env_kp, 0, sizeof w->env_kp);
        if (aab_is_cancelled(mgr)) {
            free(kout);
            char pid[MCODE_ID_MAX];
            snprintf(pid, sizeof pid, "%s", w->project_id);
            free_aab_work(w);
            aab_finish(mgr, false, false, true, pid, "", "AAB build cancelled.", NULL, NULL);
            return NULL;
        }
        char msg[MCODE_ANDROID_ERR_MAX] = "";
        bool missing_java = false;
        if (!classify_keytool_verify_result(kran, kec, kout, w->signing.key_alias,
                                            &missing_java, msg, sizeof msg)) {
            char pid[MCODE_ID_MAX];
            snprintf(pid, sizeof pid, "%s", w->project_id);
            aab_finish(mgr, false, !missing_java, false, pid, "", msg, kout, NULL);
            free(kout);
            free_aab_work(w);
            return NULL;
        }
        free(kout);
    }

    if (w->kind == MCODE_ANDROID_PROJ_CAPACITOR) {
        aab_set_stage(mgr, "Syncing Capacitor Android...");
#ifdef _WIN32
        const char *cargv[] = { "npx.cmd", "cap", "sync", "android", NULL };
#else
        const char *cargv[] = { "npx", "cap", "sync", "android", NULL };
#endif
        int cec = -1;
        char *cout = NULL;
        bool cok = run_proc_cancellable_ex(mgr, PROC_SLOT_AAB, cargv, w->project_root, envp,
                                           true, 512 * 1024, 5 * 60 * 1000, &cec, &cout, NULL);
        if (aab_is_cancelled(mgr)) {
            free(cout);
            char pid[MCODE_ID_MAX];
            snprintf(pid, sizeof pid, "%s", w->project_id);
            free_aab_work(w);
            aab_finish(mgr, false, false, true, pid, "", "AAB build cancelled.", NULL, NULL);
            return NULL;
        }
        if (!cok || cec != 0) {
            char err[MCODE_ANDROID_ERR_MAX], summary[192];
            summarize_failure_output(cout, "npx cap sync android failed.", summary, sizeof summary);
            snprintf(err, sizeof err, "Capacitor sync failed: %s", summary);
            char pid[MCODE_ID_MAX];
            snprintf(pid, sizeof pid, "%s", w->project_id);
            aab_finish(mgr, false, false, false, pid, "", err, cout, NULL);
            free(cout);
            free_aab_work(w);
            return NULL;
        }
        free(cout);
    }

    /* Run Gradle bundleRelease with AGP injected signing properties (no build.gradle changes needed) */
    {
        char stage[128];
        snprintf(stage, sizeof stage, "Building %.96s...", w->task);
        aab_set_stage(mgr, stage);
    }
    snprintf(w->p_file, sizeof w->p_file,
             "-Pandroid.injected.signing.store.file=%s", w->abs_store_path);
    snprintf(w->p_spass, sizeof w->p_spass,
             "-Pandroid.injected.signing.store.password=%s", w->signing.store_pass);
    snprintf(w->p_alias, sizeof w->p_alias,
             "-Pandroid.injected.signing.key.alias=%s", w->signing.key_alias);
    snprintf(w->p_kpass, sizeof w->p_kpass,
             "-Pandroid.injected.signing.key.password=%s", w->signing.key_pass);

    size_t glen = trim_root_len(w->gradle_root);
#ifdef _WIN32
    bool has_wrapper = join_root_rel(w->gradle_root, glen, "gradlew.bat",
                                     w->wrapper_path, sizeof w->wrapper_path) &&
                       path_is_file(w->wrapper_path);
    const char *gargv[10];
    int gargc = 0;
    gargv[gargc++] = has_wrapper ? w->wrapper_path : "gradle";
#else
    bool has_wrapper = join_root_rel(w->gradle_root, glen, "gradlew",
                                     w->wrapper_path, sizeof w->wrapper_path) &&
                       path_is_file(w->wrapper_path);
    const char *gargv[10];
    int gargc = 0;
    if (has_wrapper) {
        gargv[gargc++] = "/bin/sh";
        gargv[gargc++] = w->wrapper_path;
    } else {
        gargv[gargc++] = "gradle";
    }
#endif
    gargv[gargc++] = w->task;
    gargv[gargc++] = "--console=plain";
    gargv[gargc++] = w->p_file;
    gargv[gargc++] = w->p_spass;
    gargv[gargc++] = w->p_alias;
    gargv[gargc++] = w->p_kpass;
    gargv[gargc] = NULL;

    int gec = -1;
    char *gout = NULL;
    bool gok = run_proc_cancellable_ex(mgr, PROC_SLOT_AAB, gargv, w->gradle_root, envp,
                                       true, 2 * 1024 * 1024, 25 * 60 * 1000, &gec, &gout, NULL);
    if (aab_is_cancelled(mgr)) {
        free(gout);
        char pid[MCODE_ID_MAX];
        snprintf(pid, sizeof pid, "%s", w->project_id);
        free_aab_work(w);
        aab_finish(mgr, false, false, true, pid, "", "AAB build cancelled.", NULL, NULL);
        return NULL;
    }
    if (!gok || gec != 0) {
        char err[MCODE_ANDROID_ERR_MAX], summary[192];
        bool sign_err = output_looks_like_signing_error(gout);
        summarize_failure_output(gout, "Release AAB build failed.", summary, sizeof summary);
        snprintf(err, sizeof err, "AAB build failed: %s", summary);
        char pid[MCODE_ID_MAX];
        snprintf(pid, sizeof pid, "%s", w->project_id);
        aab_finish(mgr, false, sign_err, false, pid, "", err, gout, NULL);
        free(gout);
        free_aab_work(w);
        return NULL;
    }
    free(gout);

    bool found = mcode_android_find_release_aab(w->project_root, w->aab_path, sizeof w->aab_path);
    char done_msg[MCODE_ANDROID_ERR_MAX];
    if (found) {
        snprintf(done_msg, sizeof done_msg, "Built %.180s", path_basename(w->aab_path));
    } else {
        snprintf(done_msg, sizeof done_msg, "Built release AAB");
    }
    char pid[MCODE_ID_MAX], built[1024];
    mcode_android_signing ok_sign = w->signing;
    snprintf(pid, sizeof pid, "%s", w->project_id);
    snprintf(built, sizeof built, "%s", w->aab_path);
    free_aab_work(w);
    aab_finish(mgr, true, false, false, pid, built, done_msg, NULL, &ok_sign);
    memset(&ok_sign, 0, sizeof ok_sign);
    return NULL;
}

static void reap_finished_aab_thread(mcode_android_mgr *mgr) {
    mcode_thread_handle old_th;
    bool join_old = false;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->aab_thread_valid && mgr->aab_thread_done) {
        old_th = mgr->aab_thread;
        mgr->aab_thread_valid = false;
        mgr->aab_thread_done = false;
        join_old = true;
    }
    mcode_mutex_unlock(&mgr->mu);
    if (join_old) mcode_thread_join(old_th);
}

bool mcode_android_build_aab(mcode_android_mgr *mgr, const char *project_id,
                             const char *project_root, mcode_android_project_kind kind,
                             const mcode_android_signing *signing) {
    if (!mgr || !project_root || !project_root[0] || kind == MCODE_ANDROID_PROJ_NONE ||
        !signing || !signing->store_path[0] || !signing->store_pass[0] ||
        !signing->key_alias[0] || !signing->key_pass[0]) {
        return false;
    }
    reap_finished_aab_thread(mgr);

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || mgr->aab_building) {
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    mgr->aab_building = true;
    mgr->aab_cancel = false;
    mgr->aab_thread_done = false;
    mgr->aab_build_cancelled = false;
    free(mgr->aab_error_log);
    mgr->aab_error_log = NULL;
    snprintf(mgr->aab_pending_project_id, sizeof mgr->aab_pending_project_id,
             "%s", project_id ? project_id : "");
    snprintf(mgr->aab_pending_root, sizeof mgr->aab_pending_root, "%s", project_root);
    mgr->aab_pending_kind = kind;
    mgr->aab_pending_signing = *signing;
    snprintf(mgr->aab_build_stage, sizeof mgr->aab_build_stage, "Starting release AAB build...");
    bool spawned = mcode_thread_create(&mgr->aab_thread, aab_build_thread_main, mgr);
    if (spawned) {
        mgr->aab_thread_valid = true;
    } else {
        mgr->aab_building = false;
        mgr->aab_build_stage[0] = '\0';
        memset(&mgr->aab_pending_signing, 0, sizeof mgr->aab_pending_signing);
        mgr->aab_build_ok = false;
        mgr->aab_build_signing_err = false;
        snprintf(mgr->aab_build_status, sizeof mgr->aab_build_status,
                 "Failed to start release AAB worker thread.");
        mgr->aab_error_log = android_copy_error_log_trimmed(mgr->aab_build_status, NULL);
        mgr->aab_build_seq++;
    }
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
    return spawned;
}

char *mcode_android_copy_aab_error_log(mcode_android_mgr *mgr) {
    if (!mgr) return NULL;
    char *copy = NULL;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->aab_error_log && mgr->aab_error_log[0]) {
        size_t len = strlen(mgr->aab_error_log);
        copy = (char *)malloc(len + 1);
        if (copy) memcpy(copy, mgr->aab_error_log, len + 1);
    }
    mcode_mutex_unlock(&mgr->mu);
    return copy;
}

void mcode_android_cancel_aab(mcode_android_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->aab_cancel = true;
    if (mgr->active_aab_proc) mcode_proc_kill(mgr->active_aab_proc);
    mcode_cond_broadcast(&mgr->cond);
    mcode_mutex_unlock(&mgr->mu);
    wake_ui(mgr);
}

bool mcode_android_take_aab_result(mcode_android_mgr *mgr, uint64_t *io_seen_seq,
                                   bool *out_ok, bool *out_signing_err,
                                   bool *out_cancelled,
                                   char *out_project_id, size_t pid_cap,
                                   char *out_aab_path, size_t aab_cap,
                                   char *out_status, size_t status_cap,
                                   mcode_android_signing *out_signing) {
    if (!mgr || !io_seen_seq) return false;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->aab_build_seq == *io_seen_seq) {
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    *io_seen_seq = mgr->aab_build_seq;
    if (out_ok) *out_ok = mgr->aab_build_ok;
    if (out_signing_err) *out_signing_err = mgr->aab_build_signing_err;
    if (out_cancelled) *out_cancelled = mgr->aab_build_cancelled;
    if (out_project_id && pid_cap > 0) {
        snprintf(out_project_id, pid_cap, "%s", mgr->aab_result_project_id);
    }
    if (out_aab_path && aab_cap > 0) {
        snprintf(out_aab_path, aab_cap, "%s", mgr->aab_built_path);
    }
    if (out_status && status_cap > 0) {
        snprintf(out_status, status_cap, "%s", mgr->aab_build_status);
    }
    if (out_signing) {
        if (mgr->aab_build_ok) {
            *out_signing = mgr->aab_result_signing;
        } else {
            memset(out_signing, 0, sizeof *out_signing);
        }
    }
    memset(&mgr->aab_result_signing, 0, sizeof mgr->aab_result_signing);
    mcode_mutex_unlock(&mgr->mu);
    return true;
}

void mcode_android_set_logcat_enabled(mcode_android_mgr *mgr, bool enabled) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->logcat_enabled != enabled) {
        mgr->logcat_enabled = enabled;
        mgr->logcat_dirty = true;
        mgr->logcat_restart_after = 0.0;
        if (enabled && mgr->logcat_app_id[0]) {
            mgr->logcat_pid_checked_at = 0.0;
        }
        if (!enabled && mgr->logcat_proc) {
            mcode_proc_kill(mgr->logcat_proc);
        }
        mcode_cond_broadcast(&mgr->cond);
    }
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_set_logcat_paused(mcode_android_mgr *mgr, bool paused) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->logcat_paused = paused;
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_android_set_logcat_app(mcode_android_mgr *mgr, const char *app_id) {
    if (!mgr) return;
    char clean[192] = "";
    if (app_id && app_id[0]) {
        if (!is_valid_android_app_id(app_id)) return;
        snprintf(clean, sizeof clean, "%s", app_id);
    }
    mcode_mutex_lock(&mgr->mu);
    bool changed = (strcmp(mgr->logcat_app_id, clean) != 0);
    if (changed) {
        snprintf(mgr->logcat_app_id, sizeof mgr->logcat_app_id, "%s", clean);
        mgr->logcat_app_pid = 0;
        mgr->logcat_pid_checked_at = 0.0;
        mgr->logcat_head = 0;
        mgr->logcat_count = 0;
        mgr->logcat_gen++;
        mgr->logcat_dirty = true;
        mgr->logcat_restart_after = 0.0;
        if (mgr->logcat_proc) mcode_proc_kill(mgr->logcat_proc);
        mcode_cond_broadcast(&mgr->cond);
    } else if (clean[0]) {
        /* Same app re-launched: re-resolve PID right away without dropping prior crash logs */
        mgr->logcat_pid_checked_at = 0.0;
        mgr->logcat_dirty = true;
        mgr->logcat_restart_after = 0.0;
        mcode_cond_broadcast(&mgr->cond);
    }
    mcode_mutex_unlock(&mgr->mu);
    if (changed) wake_ui(mgr);
}

void mcode_android_clear_logcat(mcode_android_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->logcat_head = 0;
    mgr->logcat_count = 0;
    mgr->logcat_gen++;
    mcode_mutex_unlock(&mgr->mu);
}

int mcode_android_copy_logcat(mcode_android_mgr *mgr, mcode_android_log_entry *out,
                              int max_out, uint64_t *out_gen) {
    if (out_gen) *out_gen = 0;
    if (!mgr) return 0;
    mcode_mutex_lock(&mgr->mu);
    if (out_gen) *out_gen = mgr->logcat_gen;
    int take = mgr->logcat_count;
    if (!out || max_out <= 0 || !mgr->logcat_ring) {
        mcode_mutex_unlock(&mgr->mu);
        return 0;
    }
    if (take > max_out) take = max_out;
    int start = (mgr->logcat_head + (mgr->logcat_count - take)) % MCODE_ANDROID_LOGCAT_CAP;
    for (int i = 0; i < take; ++i) {
        out[i] = mgr->logcat_ring[(start + i) % MCODE_ANDROID_LOGCAT_CAP];
    }
    mcode_mutex_unlock(&mgr->mu);
    return take;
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
    snprintf(out->sdk_root, sizeof out->sdk_root, "%s", mgr->sdk_root);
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
    out->stopping = mgr->stopping;
    snprintf(out->stopping_serial, sizeof out->stopping_serial, "%s", mgr->stopping_serial);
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
    out->discover_gen = mgr->discover_gen;
    out->fps = mgr->fps;
    out->rotation = mgr->rotation;
    snprintf(out->error, sizeof out->error, "%s", mgr->error);
    out->apk_installing = mgr->apk_installing && mgr->apk_work_kind == APK_WORK_INSTALL;
    out->media_copying = mgr->apk_installing && mgr->apk_work_kind == APK_WORK_MEDIA;
    out->adb_tool_busy = mgr->apk_installing && mgr->apk_work_kind == APK_WORK_TOOL;
    snprintf(out->apk_status, sizeof out->apk_status, "%s", mgr->apk_status);
    out->apk_status_ok = mgr->apk_status_ok;
    out->apk_status_seq = mgr->apk_status_seq;
    out->app_running = mgr->app_running;
    snprintf(out->app_run_stage, sizeof out->app_run_stage, "%s", mgr->app_run_stage);
    snprintf(out->app_run_status, sizeof out->app_run_status, "%s", mgr->app_run_status);
    out->app_run_status_ok = mgr->app_run_status_ok;
    out->app_run_cancelled = mgr->app_run_cancelled;
    out->app_run_status_seq = mgr->app_run_status_seq;
    out->aab_building = mgr->aab_building;
    snprintf(out->aab_build_stage, sizeof out->aab_build_stage, "%s", mgr->aab_build_stage);
    snprintf(out->aab_build_status, sizeof out->aab_build_status, "%s", mgr->aab_build_status);
    snprintf(out->aab_built_path, sizeof out->aab_built_path, "%s", mgr->aab_built_path);
    out->aab_build_ok = mgr->aab_build_ok;
    out->aab_build_seq = mgr->aab_build_seq;
    out->logcat_enabled = mgr->logcat_enabled;
    out->logcat_paused = mgr->logcat_paused;
    out->logcat_running = (mgr->logcat_proc != NULL && !mgr->logcat_exited);
    out->logcat_count = mgr->logcat_count;
    out->logcat_gen = mgr->logcat_gen;
    snprintf(out->logcat_app_id, sizeof out->logcat_app_id, "%s", mgr->logcat_app_id);
    out->logcat_app_pid = mgr->logcat_app_pid;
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
