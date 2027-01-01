#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_ios.h"
#include "mcode_ios_native.h"
#include "mcode_proc.h"
#include "mcode_thread.h"
#include "mcode_types.h"
#include "platform.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sqlite3.h>
#include <yyjson.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <termios.h>
#include <util.h>
#endif
#endif

enum {
    IOS_CMD_QUEUE_CAP = 16,
    IOS_MEDIA_MAX_BATCH = 32,
    IOS_CAPTURE_INTERVAL_MS = 380, /* fallback polling interval when CoreSimulator IOSurface is unavailable */
};

typedef enum {
    IOS_OP_BOOT = 0,
    IOS_OP_SHUTDOWN,
    IOS_OP_TOGGLE_APPEARANCE,
    IOS_OP_OPEN_SIM_APP,
    IOS_OP_OPEN_URL,
    IOS_OP_INSTALL_APP,
    IOS_OP_ADD_MEDIA,
    IOS_OP_FAST_RELAUNCH,
} ios_op_kind;

typedef struct {
    char udid[MCODE_IOS_UDID_MAX];
    char workdir[MCODE_PATH_MAX];
    char app_path[MCODE_PATH_MAX];
    char bundle_id[256];
    char app_exec[128];
    char app_name[128];
    char cache_path[MCODE_PATH_MAX];
    char pif_path[MCODE_PATH_MAX];
    char req_path[MCODE_PATH_MAX];
    uint64_t ws_fp;
    uint64_t proj_fp;
    uint64_t layout_fp;
    char app_sig[224];
    bool needs_install;
    bool run_swbuild;
} ios_relaunch_req;

typedef struct {
    ios_op_kind kind;
    char udid[MCODE_IOS_UDID_MAX];
    char arg[1024];
    char **media_paths;
    int media_count;
    ios_relaunch_req *relaunch;
} ios_op;

struct mcode_ios_mgr {
    mcode_mutex mu;
    mcode_cond cond;
    mcode_cond op_cond;

    mcode_thread_handle capture_thread;
    bool capture_started;
    mcode_thread_handle op_thread;
    bool op_started;

    bool shutdown;
    bool active;
    bool paused;
    bool refresh_requested;
    bool device_switched;
    double last_discover_at;
    uint64_t discover_gen;

    void *wake_win;
    const char *wake_backend;

    bool has_simctl;
    char xcrun_path[1024];
    char dev_dir[1024];
    bool dev_dir_resolved;
    char tmp_shot_path[MCODE_PATH_MAX];

    /* Native 60fps IOSurface + SimulatorKit HID session (macOS) */
    mcode_mutex native_mu;
    mcode_ios_native *native_stream;
    char native_udid[MCODE_IOS_UDID_MAX];
    double native_retry_after;
    int viewport_max_dim;
    bool using_native;
    bool has_hid;

    mcode_ios_device devices[MCODE_IOS_MAX_DEVICES];
    int device_count;

    char selected_udid[MCODE_IOS_UDID_MAX];
    bool refreshing;
    bool booting;
    char booting_name[MCODE_IOS_NAME_MAX];
    bool launching;
    bool building;
    bool stopping;
    char stopping_udid[MCODE_IOS_UDID_MAX];
    bool connected;
    bool has_frame;
    int device_w;
    int device_h;
    int frame_w;
    int frame_h;
    unsigned char *frame_rgba;
    size_t frame_cap;
    uint64_t frame_gen;
    uint64_t frame_hash;
    float fps;
    double last_frame_at;
    mcode_ios_appearance appearance;
    char appearance_queried_udid[MCODE_IOS_UDID_MAX];
    char error[MCODE_IOS_ERR_MAX];

    bool tool_busy;
    char status_msg[MCODE_IOS_ERR_MAX];
    bool status_ok;
    uint64_t status_seq;

    char app_run_stage[128];
    char app_run_status[MCODE_IOS_ERR_MAX];
    bool app_run_status_ok;
    uint64_t app_run_status_seq;
    char *app_run_error_log;

    char fallback_workdir[MCODE_PATH_MAX];
    uint64_t fallback_seq;

    mcode_proc *active_capture_proc;
    mcode_proc *active_op_proc;
    char active_boot_udid[MCODE_IOS_UDID_MAX];
    bool cancel_boot;

    /* Persistent SWBBuildService (swbuild) daemon for fast incremental builds (POSIX/macOS) */
    int swb_pid;
    int swb_in_fd;
    int swb_out_fd;
    bool swb_ready;
    char swb_bin[1024];
    char swb_pif_path[MCODE_PATH_MAX];
    int64_t swb_pif_sec;
    int64_t swb_pif_nsec;

    /* Simulators / Simulator.app opened by Mcode (closed via detached process on shutdown) */
    char opened_udids[MCODE_IOS_MAX_DEVICES][MCODE_IOS_UDID_MAX];
    int opened_udid_count;
    uint64_t opened_gen;
    bool opened_sim_app;

    /* Live simulator log stream */
    bool log_enabled;
    bool log_paused;
    bool log_dirty;
    bool log_exited;
    char log_udid[MCODE_IOS_UDID_MAX];
    char log_app_name[128];
    char log_bundle_id[256];
    char log_stream_app[128];
    char log_stream_bid[256];
    mcode_proc *log_proc;
    mcode_str log_partial;
    mcode_ios_log_entry *log_ring;
    int log_head;
    int log_count;
    uint64_t log_next_seq;
    uint64_t log_gen;
    double log_last_wake;
    double log_restart_after;

    /* App stdout/stderr PTY capture so Swift print() / printf() stream into Simulator Logs */
    int console_master_fd;
    int console_slave_fd;
    char console_pty_path[128];
    char console_proc_name[128];
    mcode_thread_handle console_thread;
    bool console_started;
    mcode_str console_partial;

    ios_op op_q[IOS_CMD_QUEUE_CAP];
    int op_head;
    int op_count;
};

/* ---- Filesystem & String Helpers ---- */

static bool ios_path_is_dir(const char *path) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static bool ios_path_is_file(const char *path) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static bool ios_has_suffix_ci(const char *s, const char *suffix) {
    if (!s || !suffix) return false;
    size_t sl = strlen(s);
    size_t fl = strlen(suffix);
    if (fl > sl) return false;
    const char *p = s + (sl - fl);
    for (size_t i = 0; i < fl; ++i) {
        if (tolower((unsigned char)p[i]) != tolower((unsigned char)suffix[i])) return false;
    }
    return true;
}

static bool ios_valid_udid(const char *s) {
    if (!s || !s[0]) return false;
    size_t len = strlen(s);
    if (len < 4 || len >= MCODE_IOS_UDID_MAX) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '-')) return false;
    }
    return true;
}

static size_t ios_trim_root_len(const char *root) {
    size_t n = strlen(root);
    while (n > 1 && (root[n - 1] == '/' || root[n - 1] == '\\')) {
        if (n == 3 && root[1] == ':') break;
        --n;
    }
    return n;
}

static bool ios_join_rel(const char *root, size_t root_len, const char *rel,
                         char *out, size_t cap) {
    int n = snprintf(out, cap, "%.*s/%s", (int)root_len, root, rel);
    return n > 0 && (size_t)n < cap;
}

static bool ios_find_xcode_container(const char *dir, const char *suffix,
                                     char *name_out, size_t cap) {
    if (!dir || !dir[0] || !suffix || !name_out || cap == 0) return false;
    name_out[0] = '\0';
#ifdef _WIN32
    char pattern[2048];
    int n = snprintf(pattern, sizeof pattern, "%s\\*", dir);
    if (n <= 0 || (size_t)n >= sizeof pattern) return false;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if (fd.cFileName[0] == '.') continue;
        if (strcmp(fd.cFileName, "Pods.xcodeproj") == 0) continue;
        if (ios_has_suffix_ci(fd.cFileName, suffix)) {
            snprintf(name_out, cap, "%s", fd.cFileName);
            found = true;
            break;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return found;
#else
    DIR *d = opendir(dir);
    if (!d) return false;
    bool found = false;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (strcmp(ent->d_name, "Pods.xcodeproj") == 0) continue;
        if (!ios_has_suffix_ci(ent->d_name, suffix)) continue;
        char full[2048];
        int n = snprintf(full, sizeof full, "%s/%s", dir, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof full) continue;
        if (!ios_path_is_dir(full)) continue;
        snprintf(name_out, cap, "%s", ent->d_name);
        found = true;
        break;
    }
    closedir(d);
    return found;
#endif
}

static bool ios_package_json_has_dep(yyjson_val *root, const char *dep) {
    static const char *const k_blocks[] = { "dependencies", "devDependencies", "peerDependencies" };
    for (size_t i = 0; i < sizeof k_blocks / sizeof k_blocks[0]; ++i) {
        yyjson_val *obj = yyjson_obj_get(root, k_blocks[i]);
        if (obj && yyjson_is_obj(obj) && yyjson_obj_get(obj, dep) != NULL) return true;
    }
    return false;
}

/* ---- Pure Cross-Platform Helpers ---- */

bool mcode_ios_resolve_tools(char *xcrun_out, size_t xcrun_cap) {
    if (xcrun_out && xcrun_cap > 0) xcrun_out[0] = '\0';

    const char *ov = getenv("MCODE_IOS_XCRUN_BIN");
    if (ov && ov[0] && ios_path_is_file(ov)) {
        const char *argv[] = { ov, "--find", "simctl", NULL };
        int rc = -1;
        char *out = NULL;
        bool ok = mcode_proc_run_capture(argv, NULL, false, &rc, &out, NULL) &&
                  rc == 0 && out && out[0];
        free(out);
        if (ok) {
            if (xcrun_out && xcrun_cap > 0) snprintf(xcrun_out, xcrun_cap, "%s", ov);
            return true;
        }
        return false;
    }

#ifdef __APPLE__
    const char *cand = ios_path_is_file("/usr/bin/xcrun") ? "/usr/bin/xcrun" : "xcrun";
    const char *argv[] = { cand, "--find", "simctl", NULL };
    int rc = -1;
    char *out = NULL;
    bool ok = mcode_proc_run_capture(argv, NULL, false, &rc, &out, NULL) &&
              rc == 0 && out && out[0];
    free(out);
    if (ok) {
        if (xcrun_out && xcrun_cap > 0) snprintf(xcrun_out, xcrun_cap, "%s", cand);
        return true;
    }
#endif
    return false;
}

bool mcode_ios_parse_runtime_label(const char *runtime_id, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!runtime_id || !runtime_id[0]) return false;

    const char *tail = strrchr(runtime_id, '.');
    const char *s = tail ? (tail + 1) : runtime_id;
    /* Only accept iOS runtimes (skip watchOS, tvOS, xrOS/visionOS). */
    if (strncmp(s, "iOS-", 4) != 0 && strncmp(s, "iOS ", 4) != 0) return false;

    size_t w = 0;
    if (w + 4 >= cap) return false;
    memcpy(out, "iOS ", 4);
    w = 4;
    const char *v = s + 4;
    while (*v && w + 1 < cap) {
        char c = *v++;
        out[w++] = (c == '-' || c == '_') ? '.' : c;
    }
    out[w] = '\0';
    return w > 4;
}

static int parse_ios_ver_num(const char *runtime, int *major, int *minor) {
    *major = 0;
    *minor = 0;
    if (!runtime || strncmp(runtime, "iOS ", 4) != 0) return 0;
    const char *p = runtime + 4;
    *major = atoi(p);
    const char *dot = strchr(p, '.');
    if (dot) *minor = atoi(dot + 1);
    return (*major) * 100 + (*minor);
}

static int cmp_ios_device(const void *va, const void *vb) {
    const mcode_ios_device *a = (const mcode_ios_device *)va;
    const mcode_ios_device *b = (const mcode_ios_device *)vb;
    /* Booted > Booting > Shutdown */
    if (b->state != a->state) return (int)b->state - (int)a->state;
    int amaj = 0, amin = 0, bmaj = 0, bmin = 0;
    int av = parse_ios_ver_num(a->runtime, &amaj, &amin);
    int bv = parse_ios_ver_num(b->runtime, &bmaj, &bmin);
    if (bv != av) return bv - av;
    bool a_phone = strncmp(a->name, "iPhone", 6) == 0;
    bool b_phone = strncmp(b->name, "iPhone", 6) == 0;
    if (a_phone != b_phone) return (int)b_phone - (int)a_phone;
    return strcmp(a->name, b->name);
}

int mcode_ios_parse_devices_json(const char *json, size_t len,
                                 mcode_ios_device *out, int max_out) {
    if (!json || len == 0 || !out || max_out <= 0) return 0;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return 0;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *devices = (root && yyjson_is_obj(root)) ? yyjson_obj_get(root, "devices") : NULL;
    if (!devices || !yyjson_is_obj(devices)) {
        yyjson_doc_free(doc);
        return 0;
    }

    int count = 0;
    size_t idx, max;
    yyjson_val *k, *v;
    yyjson_obj_foreach(devices, idx, max, k, v) {
        if (!yyjson_is_str(k) || !yyjson_is_arr(v)) continue;
        char rt_lbl[MCODE_IOS_RUNTIME_MAX] = "";
        if (!mcode_ios_parse_runtime_label(yyjson_get_str(k), rt_lbl, sizeof rt_lbl)) continue;

        size_t di, dmax;
        yyjson_val *dv;
        yyjson_arr_foreach(v, di, dmax, dv) {
            if (count >= max_out) break;
            if (!yyjson_is_obj(dv)) continue;
            yyjson_val *avail = yyjson_obj_get(dv, "isAvailable");
            if (avail && yyjson_is_bool(avail) && !yyjson_get_bool(avail)) continue;
            const char *udid = yyjson_get_str(yyjson_obj_get(dv, "udid"));
            const char *name = yyjson_get_str(yyjson_obj_get(dv, "name"));
            const char *state = yyjson_get_str(yyjson_obj_get(dv, "state"));
            if (!udid || !udid[0] || !name || !name[0]) continue;

            mcode_ios_device *dev = &out[count++];
            memset(dev, 0, sizeof *dev);
            mcode_utf8_copy(dev->udid, sizeof dev->udid, udid);
            mcode_utf8_copy(dev->name, sizeof dev->name, name);
            mcode_utf8_copy(dev->runtime, sizeof dev->runtime, rt_lbl);
            dev->is_available = true;
            if (state && strcmp(state, "Booted") == 0) dev->state = MCODE_IOS_DEV_BOOTED;
            else if (state && (strcmp(state, "Booting") == 0 || strcmp(state, "Creating") == 0))
                dev->state = MCODE_IOS_DEV_BOOTING;
            else dev->state = MCODE_IOS_DEV_SHUTDOWN;
        }
        if (count >= max_out) break;
    }
    yyjson_doc_free(doc);
    if (count > 1) qsort(out, (size_t)count, sizeof out[0], cmp_ios_device);
    return count;
}

static char parse_ios_compact_level(const char *tok, size_t tlen) {
    if (tlen == 0) return 0;
    if ((tlen == 1 && tok[0] == 'F') || (tlen == 2 && strncmp(tok, "Ft", 2) == 0) ||
        (tlen == 5 && strncmp(tok, "Fault", 5) == 0)) return 'F';
    if ((tlen == 1 && tok[0] == 'E') || (tlen == 2 && strncmp(tok, "Er", 2) == 0) ||
        (tlen == 5 && strncmp(tok, "Error", 5) == 0)) return 'E';
    if ((tlen == 1 && tok[0] == 'W') || (tlen == 2 && strncmp(tok, "Wn", 2) == 0)) return 'W';
    if ((tlen == 2 && (strncmp(tok, "Df", 2) == 0 || strncmp(tok, "In", 2) == 0)) ||
        (tlen == 1 && tok[0] == 'I') ||
        (tlen == 4 && strncmp(tok, "Info", 4) == 0) ||
        (tlen == 7 && strncmp(tok, "Default", 7) == 0)) return 'I';
    if ((tlen == 1 && tok[0] == 'D') || (tlen == 2 && strncmp(tok, "Db", 2) == 0) ||
        (tlen == 5 && strncmp(tok, "Debug", 5) == 0)) return 'D';
    return 0;
}

bool mcode_ios_parse_log_line(const char *line, mcode_ios_log_entry *out) {
    if (!line || !out) return false;
    memset(out, 0, sizeof *out);

    while (*line == ' ' || *line == '\t') ++line;
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' ||
                       line[len - 1] == ' ' || line[len - 1] == '\t')) {
        --len;
    }
    if (len == 0) return false;
    if (strncmp(line, "Filtering the log data", 22) == 0 ||
        strncmp(line, "Timestamp", 9) == 0 ||
        strncmp(line, "getpwuid_r did not find", 23) == 0) {
        return false;
    }

    const char *p = line;
    const char *end = line + len;

    /* Compact log stream format: "YYYY-MM-DD HH:MM:SS.mmm Lv Process[pid:tid] message" */
    if ((end - p) >= 24 && isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[3]) &&
        p[4] == '-' && p[7] == '-' && p[10] == ' ' && p[13] == ':' && p[16] == ':') {
        const char *ts_start = p + 11;
        const char *ts_end = ts_start;
        while (ts_end < end && *ts_end != ' ' && *ts_end != '\t') ++ts_end;
        size_t tlen = (size_t)(ts_end - ts_start);
        if (tlen >= sizeof out->time_str) tlen = sizeof(out->time_str) - 1;
        memcpy(out->time_str, ts_start, tlen);
        out->time_str[tlen] = '\0';

        p = ts_end;
        while (p < end && (*p == ' ' || *p == '\t')) ++p;

        const char *lv_end = p;
        while (lv_end < end && *lv_end != ' ' && *lv_end != '\t') ++lv_end;
        char lv = parse_ios_compact_level(p, (size_t)(lv_end - p));
        if (lv != 0) {
            out->level = lv;
            p = lv_end;
            while (p < end && (*p == ' ' || *p == '\t')) ++p;

            /* Process[pid:tid] */
            const char *proc_start = p;
            while (p < end && *p != ' ' && *p != '\t') ++p;
            const char *br = memchr(proc_start, '[', (size_t)(p - proc_start));
            const char *proc_end = br ? br : p;
            size_t plen = (size_t)(proc_end - proc_start);
            if (plen >= sizeof out->process) plen = sizeof(out->process) - 1;
            memcpy(out->process, proc_start, plen);
            out->process[plen] = '\0';

            while (p < end && (*p == ' ' || *p == '\t')) ++p;
            size_t mlen = (size_t)(end - p);
            if (mlen >= sizeof out->msg) mlen = sizeof(out->msg) - 1;
            memcpy(out->msg, p, mlen);
            out->msg[mlen] = '\0';
            return true;
        }
    }

    /* Fallback plain line */
    out->level = (strstr(line, "*** Terminating app") != NULL ||
                  strstr(line, "Fatal error:") != NULL ||
                  strstr(line, "EXC_BAD_ACCESS") != NULL) ? 'F' : 'I';
    size_t mlen = len < sizeof(out->msg) - 1 ? len : sizeof(out->msg) - 1;
    memcpy(out->msg, line, mlen);
    out->msg[mlen] = '\0';
    return true;
}

static bool ios_log_is_crash_marker(const mcode_ios_log_entry *e) {
    if (!e) return false;
    if (e->level == 'F') return true;
    return strstr(e->msg, "*** Terminating app") != NULL ||
           strstr(e->msg, "Fatal error:") != NULL ||
           strstr(e->msg, "EXC_BAD_ACCESS") != NULL ||
           strstr(e->msg, "EXC_CRASH") != NULL ||
           strstr(e->msg, "Assertion failed") != NULL ||
           strstr(e->msg, "EXCEPTION CAUGHT") != NULL ||
           strstr(e->msg, "Unhandled Exception") != NULL ||
           strstr(e->msg, "First throw call stack") != NULL;
}

static bool ios_log_is_stack_line(const mcode_ios_log_entry *e) {
    if (!e) return false;
    const char *m = e->msg;
    while (*m == ' ' || *m == '\t') ++m;
    if (isdigit((unsigned char)m[0])) {
        const char *q = m;
        while (isdigit((unsigned char)*q)) ++q;
        if (*q == ' ' && q - m <= 3) return true;
    }
    return strncmp(m, "at ", 3) == 0 || strncmp(m, "0x", 2) == 0 ||
           strncmp(m, "*** ", 4) == 0 || m[0] == '(' || m[0] == ')';
}

bool mcode_ios_extract_last_crash(const mcode_ios_log_entry *entries, int count,
                                  char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!entries || count <= 0 || !out || cap < 2) return false;

    int anchor = -1;
    for (int i = count - 1; i >= 0; --i) {
        if (ios_log_is_crash_marker(&entries[i])) {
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

    const char *anchor_proc = entries[anchor].process;
    int start = anchor;
    while (start > 0 && (anchor - start) < 20) {
        const mcode_ios_log_entry *prev = &entries[start - 1];
        bool same_proc = anchor_proc[0] && strcmp(prev->process, anchor_proc) == 0;
        if (prev->level == 'E' || prev->level == 'F' ||
            ios_log_is_crash_marker(prev) ||
            (same_proc && ios_log_is_stack_line(prev))) {
            --start;
        } else {
            break;
        }
    }

    int end = anchor;
    while (end + 1 < count && (end - start) < 59) {
        const mcode_ios_log_entry *next = &entries[end + 1];
        bool same_proc = anchor_proc[0] && strcmp(next->process, anchor_proc) == 0;
        if (next->level == 'E' || next->level == 'F' ||
            ios_log_is_stack_line(next) ||
            (same_proc && next->level == 'W')) {
            ++end;
        } else {
            break;
        }
    }

    size_t pos = 0;
    for (int i = start; i <= end; ++i) {
        const mcode_ios_log_entry *e = &entries[i];
        char row[384];
        int n = snprintf(row, sizeof row, "%s%s%c/%s: %s%s",
                         e->time_str, e->time_str[0] ? " " : "",
                         e->level ? e->level : 'E',
                         e->process[0] ? e->process : "-",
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

static bool ios_starts_with_ci(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
        ++s;
        ++prefix;
    }
    return true;
}

mcode_ios_appearance mcode_ios_parse_appearance(const char *text) {
    if (!text) return MCODE_IOS_APPEARANCE_UNKNOWN;
    while (*text && isspace((unsigned char)*text)) ++text;
    if (ios_starts_with_ci(text, "dark")) return MCODE_IOS_APPEARANCE_DARK;
    if (ios_starts_with_ci(text, "light")) return MCODE_IOS_APPEARANCE_LIGHT;
    return MCODE_IOS_APPEARANCE_UNKNOWN;
}

static mcode_ios_project_kind detect_pkg_json_ios(const char *pkg_path,
                                                  const char *root, size_t root_len) {
    FILE *f = fopen(pkg_path, "rb");
    if (!f) return MCODE_IOS_PROJ_NONE;
    char *buf = (char *)malloc(65536 + 1);
    if (!buf) { fclose(f); return MCODE_IOS_PROJ_NONE; }
    size_t n = fread(buf, 1, 65536, f);
    fclose(f);
    buf[n] = '\0';

    yyjson_doc *doc = yyjson_read(buf, n, 0);
    free(buf);
    if (!doc) return MCODE_IOS_PROJ_NONE;
    yyjson_val *r = yyjson_doc_get_root(doc);
    mcode_ios_project_kind kind = MCODE_IOS_PROJ_NONE;
    if (r && yyjson_is_obj(r)) {
        char ios_dir[2048];
        bool has_ios_dir = ios_join_rel(root, root_len, "ios", ios_dir, sizeof ios_dir) &&
                           ios_path_is_dir(ios_dir);
        if (ios_package_json_has_dep(r, "expo")) {
            char app_json[2048];
            bool has_app = has_ios_dir ||
                           (ios_join_rel(root, root_len, "app.json", app_json, sizeof app_json) &&
                            ios_path_is_file(app_json));
            if (has_app) kind = MCODE_IOS_PROJ_EXPO;
        } else if ((ios_package_json_has_dep(r, "@capacitor/ios") ||
                    ios_package_json_has_dep(r, "@capacitor/core")) && has_ios_dir) {
            kind = MCODE_IOS_PROJ_CAPACITOR;
        } else if (ios_package_json_has_dep(r, "react-native") && has_ios_dir) {
            kind = MCODE_IOS_PROJ_REACT_NATIVE;
        }
    }
    yyjson_doc_free(doc);
    return kind;
}

mcode_ios_project_kind mcode_ios_detect_project(const char *root) {
    if (!root || !root[0] || !ios_path_is_dir(root)) return MCODE_IOS_PROJ_NONE;

    size_t root_len = ios_trim_root_len(root);
    char probe[2048];

    if (ios_join_rel(root, root_len, "pubspec.yaml", probe, sizeof probe) &&
        ios_path_is_file(probe)) {
        static const char *const k_fl_ios[] = {
            "ios/Runner.xcodeproj", "ios/Runner.xcworkspace", "ios/Podfile",
        };
        for (size_t i = 0; i < sizeof k_fl_ios / sizeof k_fl_ios[0]; ++i) {
            if (ios_join_rel(root, root_len, k_fl_ios[i], probe, sizeof probe) &&
                (ios_path_is_dir(probe) || ios_path_is_file(probe))) {
                return MCODE_IOS_PROJ_FLUTTER;
            }
        }
    }

    if (ios_join_rel(root, root_len, "package.json", probe, sizeof probe) &&
        ios_path_is_file(probe)) {
        mcode_ios_project_kind pk = detect_pkg_json_ios(probe, root, root_len);
        if (pk != MCODE_IOS_PROJ_NONE) return pk;
    }

    char found[256] = "";
    if (ios_find_xcode_container(root, ".xcworkspace", found, sizeof found) ||
        ios_find_xcode_container(root, ".xcodeproj", found, sizeof found)) {
        return MCODE_IOS_PROJ_XCODE;
    }
    if (ios_join_rel(root, root_len, "ios", probe, sizeof probe) && ios_path_is_dir(probe)) {
        if (ios_find_xcode_container(probe, ".xcworkspace", found, sizeof found) ||
            ios_find_xcode_container(probe, ".xcodeproj", found, sizeof found)) {
            return MCODE_IOS_PROJ_XCODE;
        }
    }

    return MCODE_IOS_PROJ_NONE;
}

bool mcode_ios_is_project_dir(const char *root) {
    return mcode_ios_detect_project(root) != MCODE_IOS_PROJ_NONE;
}

static void ios_append_sh_quoted(mcode_str *out, const char *s) {
    mcode_str_append(out, "'", 1);
    if (s) {
        for (const char *p = s; *p; ++p) {
            if (*p == '\'') mcode_str_append(out, "'\\''", 4);
            else mcode_str_append(out, p, 1);
        }
    }
    mcode_str_append(out, "'", 1);
}

static bool ios_is_non_app_scheme_stem(const char *stem) {
    if (!stem || !stem[0]) return true;
    if (strncmp(stem, "Pods-", 5) == 0) return true;
    return ios_has_suffix_ci(stem, "Tests") || ios_has_suffix_ci(stem, "UITests");
}

static bool ios_find_shared_scheme_in(const char *container_dir, const char *preferred,
                                      char *out, size_t cap) {
    if (!container_dir || !container_dir[0] || !out || cap == 0) return false;
    char sdir[2048];
    int n = snprintf(sdir, sizeof sdir, "%s/xcshareddata/xcschemes", container_dir);
    if (n <= 0 || (size_t)n >= sizeof sdir || !ios_path_is_dir(sdir)) return false;

    char best[256] = "";
#ifdef _WIN32
    char pattern[2048];
    n = snprintf(pattern, sizeof pattern, "%s\\*.xcscheme", sdir);
    if (n <= 0 || (size_t)n >= sizeof pattern) return false;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        if (!ios_has_suffix_ci(fd.cFileName, ".xcscheme")) continue;
        char stem[256];
        snprintf(stem, sizeof stem, "%s", fd.cFileName);
        char *dot = strrchr(stem, '.');
        if (dot) *dot = '\0';
        if (!stem[0]) continue;
        if (preferred && preferred[0] && strcmp(stem, preferred) == 0) {
            snprintf(best, sizeof best, "%s", stem);
            break;
        }
        if (ios_is_non_app_scheme_stem(stem)) continue;
        if (!best[0] || strcmp(stem, best) < 0) snprintf(best, sizeof best, "%s", stem);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(sdir);
    if (!d) return false;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (!ios_has_suffix_ci(ent->d_name, ".xcscheme")) continue;
        char stem[256];
        snprintf(stem, sizeof stem, "%s", ent->d_name);
        char *dot = strrchr(stem, '.');
        if (dot) *dot = '\0';
        if (!stem[0]) continue;
        if (preferred && preferred[0] && strcmp(stem, preferred) == 0) {
            snprintf(best, sizeof best, "%s", stem);
            break;
        }
        if (ios_is_non_app_scheme_stem(stem)) continue;
        if (!best[0] || strcmp(stem, best) < 0) snprintf(best, sizeof best, "%s", stem);
    }
    closedir(d);
#endif
    if (!best[0]) return false;
    snprintf(out, cap, "%s", best);
    return true;
}

typedef struct {
    const char *flag; /* "-workspace" or "-project" */
    char container_rel[320];
    char container_full[2304];
    char container_dir[2048];
    char scheme[256];
    char app_name[128];
} ios_xcode_target;

typedef struct {
    bool valid;
    char app_path[MCODE_PATH_MAX];
    char bundle_id[256];
    char app_exec[128];
    char udid[MCODE_IOS_UDID_MAX];
    uint64_t ws_fp;
    uint64_t proj_fp;
    uint64_t layout_fp;
    char app_sig[224];
    char pif_path[MCODE_PATH_MAX];
    char req_path[MCODE_PATH_MAX];
} ios_run_cache;

static uint64_t ios_fnv1a_bytes(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t ios_mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

static bool ios_stat_meta(const char *path, int64_t *out_size, int64_t *out_sec,
                          int64_t *out_nsec, bool *out_is_dir) {
    if (out_size) *out_size = 0;
    if (out_sec) *out_sec = 0;
    if (out_nsec) *out_nsec = 0;
    if (out_is_dir) *out_is_dir = false;
    if (!path || !path[0]) return false;
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) return false;
    bool is_dir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (out_is_dir) *out_is_dir = is_dir;
    if (out_size) {
        *out_size = is_dir ? 0 : (((int64_t)fad.nFileSizeHigh << 32) | (int64_t)fad.nFileSizeLow);
    }
    uint64_t ft = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) |
                  (uint64_t)fad.ftLastWriteTime.dwLowDateTime;
    /* Convert Windows FILETIME (100ns ticks since 1601) to Unix epoch seconds + nsec. */
    const uint64_t k_epoch = 116444736000000000ULL;
    uint64_t u = ft > k_epoch ? (ft - k_epoch) : 0ULL;
    if (out_sec) *out_sec = (int64_t)(u / 10000000ULL);
    if (out_nsec) *out_nsec = (int64_t)((u % 10000000ULL) * 100ULL);
    return true;
#else
    struct stat st;
    if (lstat(path, &st) != 0) return false;
    bool is_dir = S_ISDIR(st.st_mode);
    if (out_is_dir) *out_is_dir = is_dir;
    if (out_size) *out_size = is_dir ? 0 : (int64_t)st.st_size;
#ifdef __APPLE__
    if (out_sec) *out_sec = (int64_t)st.st_mtimespec.tv_sec;
    if (out_nsec) *out_nsec = (int64_t)st.st_mtimespec.tv_nsec;
#else
    if (out_sec) *out_sec = (int64_t)st.st_mtim.tv_sec;
    if (out_nsec) *out_nsec = (int64_t)st.st_mtim.tv_nsec;
#endif
    return true;
#endif
}

static bool ios_skip_dir_name(const char *name) {
    return strcmp(name, ".git") == 0 ||
           strcmp(name, "DerivedData") == 0 ||
           strcmp(name, "build") == 0 ||
           strcmp(name, ".build") == 0 ||
           strcmp(name, "node_modules") == 0 ||
           strcmp(name, "xcuserdata") == 0 ||
           strcmp(name, ".swiftpm") == 0 ||
           strcmp(name, ".gradle") == 0 ||
           strcmp(name, ".dart_tool") == 0 ||
           strcmp(name, ".idea") == 0;
}

typedef struct {
    char *path_buf;
    size_t path_cap;
    size_t root_len;
    bool skip_build_dirs;
    uint64_t acc_xor;
    uint64_t acc_sum;
    uint64_t count;
    uint64_t layout_xor;
    uint64_t layout_sum;
    uint64_t layout_count;
    bool overflow;
} ios_fp_walk;

static void ios_fp_fold_entry(ios_fp_walk *w, const char *rel,
                              int64_t size, int64_t sec, int64_t nsec, bool fold_layout) {
    size_t rlen = strlen(rel);
    uint64_t h = 14695981039346656037ULL;
    h = ios_fnv1a_bytes(h, rel, rlen);
    if (fold_layout) {
        uint64_t lm = ios_mix64(h);
        w->layout_xor ^= lm;
        w->layout_sum += lm;
        w->layout_count++;
    }
    h = ios_fnv1a_bytes(h, &size, sizeof size);
    h = ios_fnv1a_bytes(h, &sec, sizeof sec);
    h = ios_fnv1a_bytes(h, &nsec, sizeof nsec);
    uint64_t m = ios_mix64(h);
    w->acc_xor ^= m;
    w->acc_sum += m;
    w->count++;
}

static void ios_fp_walk_dir(ios_fp_walk *w, size_t dir_len, int depth) {
    enum { MAX_DEPTH = 16, MAX_ENTRIES = 16384 };
    if (w->overflow || depth > MAX_DEPTH) {
        if (depth > MAX_DEPTH) w->overflow = true;
        return;
    }

#ifdef _WIN32
    char pat[4096];
    int pn = snprintf(pat, sizeof pat, "%.*s\\*", (int)dir_len, w->path_buf);
    if (pn <= 0 || (size_t)pn >= sizeof pat) { w->overflow = true; return; }
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char *name = fd.cFileName;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;
        if (strcmp(name, ".DS_Store") == 0) continue;
        bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (is_dir && w->skip_build_dirs && ios_skip_dir_name(name)) continue;

        size_t nlen = strlen(name);
        if (dir_len + 1 + nlen + 1 >= w->path_cap) { w->overflow = true; break; }
        w->path_buf[dir_len] = '/';
        memcpy(w->path_buf + dir_len + 1, name, nlen + 1);
        size_t child_len = dir_len + 1 + nlen;

        if (w->count >= MAX_ENTRIES) { w->overflow = true; break; }
        if (is_dir) {
            ios_fp_walk_dir(w, child_len, depth + 1);
        } else {
            int64_t sz = 0, sec = 0, nsec = 0;
            if (ios_stat_meta(w->path_buf, &sz, &sec, &nsec, NULL)) {
                const char *rel = w->path_buf + w->root_len;
                if (*rel == '/') ++rel;
                ios_fp_fold_entry(w, rel, sz, sec, nsec, true);
            }
        }
        w->path_buf[dir_len] = '\0';
    } while (!w->overflow && FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(w->path_buf);
    if (!d) return;
    struct dirent *ent;
    while (!w->overflow && (ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;
        if (strcmp(name, ".DS_Store") == 0) continue;

        size_t nlen = strlen(name);
        if (dir_len + 1 + nlen + 1 >= w->path_cap) { w->overflow = true; break; }
        w->path_buf[dir_len] = '/';
        memcpy(w->path_buf + dir_len + 1, name, nlen + 1);
        size_t child_len = dir_len + 1 + nlen;

        int64_t sz = 0, sec = 0, nsec = 0;
        bool is_dir = false;
        if (!ios_stat_meta(w->path_buf, &sz, &sec, &nsec, &is_dir)) {
            w->path_buf[dir_len] = '\0';
            continue;
        }
        if (is_dir && w->skip_build_dirs && ios_skip_dir_name(name)) {
            w->path_buf[dir_len] = '\0';
            continue;
        }
        if (w->count >= MAX_ENTRIES) {
            w->overflow = true;
            w->path_buf[dir_len] = '\0';
            break;
        }
        if (is_dir) {
            ios_fp_walk_dir(w, child_len, depth + 1);
        } else {
            const char *rel = w->path_buf + w->root_len;
            if (*rel == '/') ++rel;
            ios_fp_fold_entry(w, rel, sz, sec, nsec, true);
        }
        w->path_buf[dir_len] = '\0';
    }
    closedir(d);
#endif
}

static bool ios_fingerprint_tree_both(const char *root, bool skip_build_dirs,
                                      uint64_t *out_ws_fp, uint64_t *out_layout_fp) {
    if (out_ws_fp) *out_ws_fp = 0;
    if (out_layout_fp) *out_layout_fp = 0;
    if (!root || !root[0] || !ios_path_is_dir(root)) return false;
    size_t rlen = ios_trim_root_len(root);
    enum { PATH_CAP = 4096 };
    if (rlen + 64 >= PATH_CAP) return false;

    ios_fp_walk w;
    memset(&w, 0, sizeof w);
    w.path_buf = (char *)malloc(PATH_CAP);
    if (!w.path_buf) return false;
    w.path_cap = PATH_CAP;
    w.root_len = rlen;
    w.skip_build_dirs = skip_build_dirs;
    memcpy(w.path_buf, root, rlen);
    w.path_buf[rlen] = '\0';

    ios_fp_walk_dir(&w, rlen, 0);

    /* Fold .git/HEAD and .git/index into ws_fp so branch switches / git pulls always invalidate,
     * while keeping layout_fp purely about the workspace's relative file-path set. */
    if (!w.overflow && skip_build_dirs) {
        static const char *const k_git_refs[] = { ".git/HEAD", ".git/index" };
        for (size_t i = 0; i < sizeof k_git_refs / sizeof k_git_refs[0]; ++i) {
            int n = snprintf(w.path_buf, PATH_CAP, "%.*s/%s", (int)rlen, root, k_git_refs[i]);
            if (n > 0 && (size_t)n < PATH_CAP) {
                int64_t sz = 0, sec = 0, nsec = 0;
                bool is_dir = false;
                if (ios_stat_meta(w.path_buf, &sz, &sec, &nsec, &is_dir) && !is_dir) {
                    ios_fp_fold_entry(&w, k_git_refs[i], sz, sec, nsec, false);
                }
            }
        }
    }

    free(w.path_buf);
    if (w.overflow) return false;
    uint64_t h = ios_mix64(w.acc_xor ^ (w.acc_sum * 0x9e3779b97f4a7c15ULL) ^
                           (w.count * 0xbf58476d1ce4e5b9ULL));
    uint64_t lh = ios_mix64(w.layout_xor ^ (w.layout_sum * 0x9e3779b97f4a7c15ULL) ^
                            (w.layout_count * 0xbf58476d1ce4e5b9ULL));
    if (out_ws_fp) *out_ws_fp = h ? h : 1ULL;
    if (out_layout_fp) *out_layout_fp = lh ? lh : 1ULL;
    return true;
}

uint64_t mcode_ios_fingerprint_tree(const char *root, bool skip_build_dirs) {
    uint64_t ws_fp = 0;
    (void)ios_fingerprint_tree_both(root, skip_build_dirs, &ws_fp, NULL);
    return ws_fp;
}

uint64_t mcode_ios_fingerprint_layout(const char *root, bool skip_build_dirs) {
    uint64_t layout_fp = 0;
    (void)ios_fingerprint_tree_both(root, skip_build_dirs, NULL, &layout_fp);
    return layout_fp;
}

static bool ios_resolve_xcode_target(const char *root, ios_xcode_target *out) {
    if (!root || !root[0] || !out) return false;
    memset(out, 0, sizeof *out);
    size_t rlen = ios_trim_root_len(root);
    char name[256] = "";
    const char *flag = "-workspace";
    bool in_ios_sub = false;
    if (ios_find_xcode_container(root, ".xcworkspace", name, sizeof name)) {
        flag = "-workspace";
        snprintf(out->container_dir, sizeof out->container_dir, "%.*s", (int)rlen, root);
    } else if (ios_find_xcode_container(root, ".xcodeproj", name, sizeof name)) {
        flag = "-project";
        snprintf(out->container_dir, sizeof out->container_dir, "%.*s", (int)rlen, root);
    } else {
        char sub[2048];
        if (ios_join_rel(root, rlen, "ios", sub, sizeof sub) && ios_path_is_dir(sub)) {
            in_ios_sub = true;
            if (ios_find_xcode_container(sub, ".xcworkspace", name, sizeof name)) {
                flag = "-workspace";
                snprintf(out->container_dir, sizeof out->container_dir, "%s", sub);
            } else if (ios_find_xcode_container(sub, ".xcodeproj", name, sizeof name)) {
                flag = "-project";
                snprintf(out->container_dir, sizeof out->container_dir, "%s", sub);
            }
        }
    }
    if (!name[0]) return false;

    char stem[256];
    snprintf(stem, sizeof stem, "%s", name);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = '\0';

    snprintf(out->scheme, sizeof out->scheme, "%s", stem);
    snprintf(out->container_full, sizeof out->container_full, "%s/%s", out->container_dir, name);
    if (!ios_find_shared_scheme_in(out->container_full, stem, out->scheme, sizeof out->scheme) &&
        strcmp(flag, "-workspace") == 0) {
        char sib_proj[256] = "";
        char sib_full[2304];
        if (ios_find_xcode_container(out->container_dir, ".xcodeproj", sib_proj, sizeof sib_proj) &&
            snprintf(sib_full, sizeof sib_full, "%s/%s", out->container_dir, sib_proj) > 0) {
            (void)ios_find_shared_scheme_in(sib_full, stem, out->scheme, sizeof out->scheme);
        }
    }

    out->flag = flag;
    if (in_ios_sub) snprintf(out->container_rel, sizeof out->container_rel, "ios/%s", name);
    else snprintf(out->container_rel, sizeof out->container_rel, "%s", name);
    snprintf(out->app_name, sizeof out->app_name, "%s", out->scheme[0] ? out->scheme : stem);
    return true;
}

static uint64_t ios_compute_proj_fp(const char *root, const ios_xcode_target *t) {
    if (!root || !t || !t->container_full[0]) return 0;
    uint64_t h = 14695981039346656037ULL;
    h = ios_fnv1a_bytes(h, t->container_rel, strlen(t->container_rel));
    h = ios_fnv1a_bytes(h, t->scheme, strlen(t->scheme));

    uint64_t cf = mcode_ios_fingerprint_tree(t->container_full, true);
    h = ios_fnv1a_bytes(h, &cf, sizeof cf);

    if (strcmp(t->flag, "-workspace") == 0) {
        char sib[256] = "";
        if (ios_find_xcode_container(t->container_dir, ".xcodeproj", sib, sizeof sib)) {
            char sib_full[2304];
            int n = snprintf(sib_full, sizeof sib_full, "%s/%s", t->container_dir, sib);
            if (n > 0 && (size_t)n < sizeof sib_full) {
                uint64_t sf = mcode_ios_fingerprint_tree(sib_full, true);
                h = ios_fnv1a_bytes(h, &sf, sizeof sf);
            }
        }
    }

    static const char *const k_manifests[] = {
        "Package.swift", "Package.resolved", "Podfile", "Podfile.lock",
        "ios/Podfile", "ios/Podfile.lock",
    };
    size_t rlen = ios_trim_root_len(root);
    for (size_t i = 0; i < sizeof k_manifests / sizeof k_manifests[0]; ++i) {
        char p[2048];
        if (ios_join_rel(root, rlen, k_manifests[i], p, sizeof p)) {
            int64_t sz = 0, sec = 0, nsec = 0;
            bool is_dir = false;
            if (ios_stat_meta(p, &sz, &sec, &nsec, &is_dir) && !is_dir) {
                h = ios_fnv1a_bytes(h, k_manifests[i], strlen(k_manifests[i]));
                h = ios_fnv1a_bytes(h, &sz, sizeof sz);
                h = ios_fnv1a_bytes(h, &sec, sizeof sec);
                h = ios_fnv1a_bytes(h, &nsec, sizeof nsec);
            }
        }
    }
    h = ios_mix64(h);
    return h ? h : 1ULL;
}

static bool ios_cache_base_dir(char *out, size_t cap) {
    if (!out || cap < 16) return false;
    out[0] = '\0';
    const char *ov = getenv("MCODE_IOS_CACHE_DIR");
    if (ov && ov[0]) {
        int n = snprintf(out, cap, "%s", ov);
        return n > 0 && (size_t)n < cap;
    }
#ifdef _WIN32
    const char *tmp = getenv("TEMP");
    if (!tmp || !tmp[0]) tmp = getenv("TMP");
    int n = snprintf(out, cap, "%s/mcode-ios-cache", (tmp && tmp[0]) ? tmp : ".");
    return n > 0 && (size_t)n < cap;
#else
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    size_t tlen = strlen(tmp);
    while (tlen > 1 && tmp[tlen - 1] == '/') --tlen;
    int n = snprintf(out, cap, "%.*s/mcode-ios-cache-%u",
                     (int)tlen, tmp, (unsigned)getuid());
    return n > 0 && (size_t)n < cap;
#endif
}

static bool ios_run_cache_path_ext(const char *root, const ios_xcode_target *t,
                                   const char *ext, char *out, size_t cap) {
    if (!root || !t || !ext || !out || cap < 32) return false;
    out[0] = '\0';
    size_t rlen = ios_trim_root_len(root);
    uint64_t h = 14695981039346656037ULL;
    h = ios_fnv1a_bytes(h, root, rlen);
    h = ios_fnv1a_bytes(h, "|", 1);
    h = ios_fnv1a_bytes(h, t->container_rel, strlen(t->container_rel));
    h = ios_fnv1a_bytes(h, "|", 1);
    h = ios_fnv1a_bytes(h, t->scheme, strlen(t->scheme));

    char base[1024] = "";
    if (!ios_cache_base_dir(base, sizeof base)) return false;
    int n = snprintf(out, cap, "%s/%016llx%s", base, (unsigned long long)h, ext);
    return n > 0 && (size_t)n < cap;
}

static bool ios_run_cache_path(const char *root, const ios_xcode_target *t,
                               char *out, size_t cap) {
    return ios_run_cache_path_ext(root, t, ".env", out, cap);
}

static bool ios_pif_cache_path(const char *root, const ios_xcode_target *t,
                               char *out, size_t cap) {
    return ios_run_cache_path_ext(root, t, ".pif.json", out, cap);
}

static bool ios_req_cache_path(const char *root, const ios_xcode_target *t,
                               char *out, size_t cap) {
    return ios_run_cache_path_ext(root, t, ".req.json", out, cap);
}

static bool ios_ensure_runner_script(char *out, size_t cap) {
    if (!out || cap < 32) return false;
    out[0] = '\0';
    char base[1024] = "";
    if (!ios_cache_base_dir(base, sizeof base)) return false;
    int n = snprintf(out, cap, "%s/run-v2.sh", base);
    if (n <= 0 || (size_t)n >= cap) return false;

    static const char k_runner[] =
        "#!/bin/sh\n"
        "set -e\n"
        "flag=\"$1\"; container=\"$2\"; scheme=\"$3\"; udid=\"$4\"\n"
        "app=\"$5\"; prev_sig=\"$6\"; cache_file=\"$7\"; ws_fp=\"$8\"; proj_fp=\"$9\"\n"
        "shift 9\n"
        "skip_boot=\"${1:-0}\"; layout_fp=\"${2:-0}\"; pif_file=\"${3:-}\"; need_pif=\"${4:-0}\"\n"
        "set -- xcodebuild \"$flag\" \"$container\" -scheme \"$scheme\" -destination \"platform=iOS Simulator,id=$udid\"\n"
        "\"$@\" ONLY_ACTIVE_ARCH=YES COMPILER_INDEX_STORE_ENABLE=NO ENABLE_PREVIEWS=NO DEBUG_INFORMATION_FORMAT=dwarf build\n"
        "if [ -z \"$app\" ] || [ ! -d \"$app\" ] || [ ! -f \"$app/Info.plist\" ]; then\n"
        "  app=$(\"$@\" -showBuildSettings 2>/dev/null | awk -F' = ' \\\n"
        "    '/^Build settings/{p=\"\"} /^ *FULL_PRODUCT_NAME = /{p=$2} /^ *TARGET_BUILD_DIR = / && p ~ /\\.app$/{print $2\"/\"p; exit}')\n"
        "fi\n"
        "[ -d \"$app\" ] || { echo \"Built .app not found\" >&2; exit 1; }\n"
        "pb=/usr/libexec/PlistBuddy\n"
        "bid=$(\"$pb\" -c \"Print :CFBundleIdentifier\" \"$app/Info.plist\")\n"
        "[ -n \"$bid\" ] || { echo \"Bundle ID not found\" >&2; exit 1; }\n"
        "ex=$(\"$pb\" -c \"Print :CFBundleExecutable\" \"$app/Info.plist\" 2>/dev/null || true)\n"
        "stat_sig() { stat -f '%m:%z' \"$1\" 2>/dev/null || true; }\n"
        "sig=$(stat_sig \"$app/Info.plist\")\n"
        "if [ -n \"$ex\" ] && [ -f \"$app/$ex\" ]; then sig=\"$sig|$(stat_sig \"$app/$ex\")\"; fi\n"
        "if [ -n \"$ex\" ] && [ -f \"$app/$ex.debug.dylib\" ]; then sig=\"$sig|$(stat_sig \"$app/$ex.debug.dylib\")\"; fi\n"
        "if [ -f \"$app/_CodeSignature/CodeResources\" ]; then sig=\"$sig|$(stat_sig \"$app/_CodeSignature/CodeResources\")\"; fi\n"
        "if [ \"$skip_boot\" != \"1\" ]; then xcrun simctl bootstatus \"$udid\" -b; fi\n"
        "launch_app() {\n"
        "  if [ -n \"$MCODE_IOS_STDIO_PTY\" ] && [ -c \"$MCODE_IOS_STDIO_PTY\" ]; then\n"
        "    xcrun simctl launch --stdout=\"$MCODE_IOS_STDIO_PTY\" --stderr=\"$MCODE_IOS_STDIO_PTY\" --terminate-running-process \"$udid\" \"$bid\"\n"
        "  else\n"
        "    xcrun simctl launch --terminate-running-process \"$udid\" \"$bid\"\n"
        "  fi\n"
        "}\n"
        "if [ -n \"$prev_sig\" ] && [ \"$sig\" = \"$prev_sig\" ] && [ -f \"$cache_file\" ] && \\\n"
        "   [ -z \"$(find \"$app\" -newer \"$cache_file\" -print -quit 2>/dev/null)\" ] && \\\n"
        "   xcrun simctl get_app_container \"$udid\" \"$bid\" app >/dev/null 2>&1; then\n"
        "  launch_app || { xcrun simctl install \"$udid\" \"$app\"; launch_app; }\n"
        "else\n"
        "  xcrun simctl install \"$udid\" \"$app\"\n"
        "  launch_app\n"
        "fi\n"
        "req=\"\"\n"
        "case \"$app\" in\n"
        "  */Build/Products/*)\n"
        "    dd=\"${app%%/Build/Products/*}\"\n"
        "    req=$(ls -t \"$dd\"/Build/Intermediates.noindex/XCBuildData/*.xcbuilddata/build-request.json 2>/dev/null | while IFS= read -r cand; do\n"
        "      if [ -f \"$cand\" ] && grep -q '\"iphonesimulator\"' \"$cand\" 2>/dev/null; then\n"
        "        printf '%s\\n' \"$cand\"; break\n"
        "      fi\n"
        "    done || true)\n"
        "    if [ -z \"$req\" ]; then\n"
        "      req=$(ls -t \"$dd\"/Build/Intermediates.noindex/XCBuildData/*.xcbuilddata/build-request.json 2>/dev/null | head -n 1 || true)\n"
        "    fi\n"
        "    ;;\n"
        "esac\n"
        "req_out=\"\"\n"
        "if [ -n \"$req\" ] && [ -f \"$req\" ]; then\n"
        "  if [ -n \"$cache_file\" ]; then\n"
        "    req_dst=\"${cache_file%.env}.req.json\"\n"
        "    mkdir -p \"$(dirname \"$req_dst\")\"\n"
        "    cp -f \"$req\" \"$req_dst.$$.tmp\" 2>/dev/null && mv -f \"$req_dst.$$.tmp\" \"$req_dst\" && req_out=\"$req_dst\" || { rm -f \"$req_dst.$$.tmp\"; req_out=\"$req\"; }\n"
        "  else\n"
        "    req_out=\"$req\"\n"
        "  fi\n"
        "fi\n"
        "if [ \"$need_pif\" = \"1\" ] && [ -n \"$pif_file\" ] && [ -n \"$req_out\" ] && [ -f \"$req_out\" ]; then\n"
        "  mkdir -p \"$(dirname \"$pif_file\")\"\n"
        "  \"$@\" -dumpPIF \"$pif_file.$$.tmp\" >/dev/null 2>&1 && mv -f \"$pif_file.$$.tmp\" \"$pif_file\" || rm -f \"$pif_file.$$.tmp\"\n"
        "fi\n"
        "pif_out=\"\"\n"
        "if [ -n \"$pif_file\" ] && [ -f \"$pif_file\" ]; then pif_out=\"$pif_file\"; fi\n"
        "if [ -n \"$cache_file\" ]; then\n"
        "  mkdir -p \"$(dirname \"$cache_file\")\"\n"
        "  tmp=\"$cache_file.$$.tmp\"\n"
        "  printf 'app_path=%s\\nbundle_id=%s\\napp_exec=%s\\nudid=%s\\nws_fp=%s\\nproj_fp=%s\\nlayout_fp=%s\\napp_sig=%s\\npif_path=%s\\nreq_path=%s\\n' \\\n"
        "    \"$app\" \"$bid\" \"$ex\" \"$udid\" \"$ws_fp\" \"$proj_fp\" \"$layout_fp\" \"$sig\" \"$pif_out\" \"$req_out\" > \"$tmp\" && mv -f \"$tmp\" \"$cache_file\"\n"
        "fi\n";
    size_t want_len = sizeof(k_runner) - 1;

    int64_t cur_sz = 0;
    bool is_dir = false;
    if (ios_stat_meta(out, &cur_sz, NULL, NULL, &is_dir) && !is_dir &&
        (size_t)cur_sz == want_len) {
        return true;
    }

#ifdef _WIN32
    (void)_mkdir(base);
#else
    (void)mkdir(base, 0700);
#endif
    char tmp[MCODE_PATH_MAX + 32];
#ifdef _WIN32
    snprintf(tmp, sizeof tmp, "%s.%lu.tmp", out, (unsigned long)GetCurrentProcessId());
#else
    snprintf(tmp, sizeof tmp, "%s.%lu.tmp", out, (unsigned long)getpid());
#endif
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = (fwrite(k_runner, 1, want_len, f) == want_len);
    if (fclose(f) != 0) ok = false;
    if (!ok) {
#ifdef _WIN32
        DeleteFileA(tmp);
#else
        unlink(tmp);
#endif
        return false;
    }
#ifdef _WIN32
    return MoveFileExA(tmp, out, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    (void)chmod(tmp, 0700);
    if (rename(tmp, out) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
#endif
}

static bool ios_run_cache_load(const char *path, ios_run_cache *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!path || !path[0]) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char line[MCODE_PATH_MAX + 64];
    while (fgets(line, sizeof line, f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = line;
        const char *v = eq + 1;
        if (strcmp(k, "app_path") == 0) snprintf(out->app_path, sizeof out->app_path, "%s", v);
        else if (strcmp(k, "bundle_id") == 0) snprintf(out->bundle_id, sizeof out->bundle_id, "%s", v);
        else if (strcmp(k, "app_exec") == 0) snprintf(out->app_exec, sizeof out->app_exec, "%s", v);
        else if (strcmp(k, "udid") == 0) snprintf(out->udid, sizeof out->udid, "%s", v);
        else if (strcmp(k, "app_sig") == 0) snprintf(out->app_sig, sizeof out->app_sig, "%s", v);
        else if (strcmp(k, "pif_path") == 0) snprintf(out->pif_path, sizeof out->pif_path, "%s", v);
        else if (strcmp(k, "req_path") == 0) snprintf(out->req_path, sizeof out->req_path, "%s", v);
        else if (strcmp(k, "ws_fp") == 0) out->ws_fp = strtoull(v, NULL, 16);
        else if (strcmp(k, "proj_fp") == 0) out->proj_fp = strtoull(v, NULL, 16);
        else if (strcmp(k, "layout_fp") == 0) out->layout_fp = strtoull(v, NULL, 16);
    }
    fclose(f);
    out->valid = (out->app_path[0] != '\0' && out->bundle_id[0] != '\0');
    return out->valid;
}

static bool ios_run_cache_save(const char *path, const ios_run_cache *c) {
    if (!path || !path[0] || !c || !c->app_path[0] || !c->bundle_id[0]) return false;
    char dir[MCODE_PATH_MAX];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
#ifdef _WIN32
    char *bslash = strrchr(dir, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
    if (slash && slash > dir) {
        *slash = '\0';
#ifdef _WIN32
        (void)_mkdir(dir);
#else
        (void)mkdir(dir, 0700);
#endif
    }

    char tmp[MCODE_PATH_MAX + 32];
#ifdef _WIN32
    snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentProcessId());
#else
    snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)getpid());
#endif
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    fprintf(f,
            "app_path=%s\n"
            "bundle_id=%s\n"
            "app_exec=%s\n"
            "udid=%s\n"
            "ws_fp=%016llx\n"
            "proj_fp=%016llx\n"
            "layout_fp=%016llx\n"
            "app_sig=%s\n"
            "pif_path=%s\n"
            "req_path=%s\n",
            c->app_path, c->bundle_id, c->app_exec, c->udid,
            (unsigned long long)c->ws_fp, (unsigned long long)c->proj_fp,
            (unsigned long long)c->layout_fp,
            c->app_sig, c->pif_path, c->req_path);
    bool ok = (fclose(f) == 0);
    if (!ok) {
#ifdef _WIN32
        DeleteFileA(tmp);
#else
        unlink(tmp);
#endif
        return false;
    }
#ifdef _WIN32
    return MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
#endif
}

static bool ios_compute_app_sig(const char *app_path, const char *app_exec,
                                char *out, size_t cap) {
    if (!app_path || !app_path[0] || !out || cap < 32) return false;
    out[0] = '\0';
    char p[MCODE_PATH_MAX + 160];
    int64_t sz = 0, sec = 0, nsec = 0;
    bool is_dir = false;

    int n = snprintf(p, sizeof p, "%s/Info.plist", app_path);
    if (n <= 0 || (size_t)n >= sizeof p) return false;
    if (!ios_stat_meta(p, &sz, &sec, &nsec, &is_dir) || is_dir) return false;
    int pos = snprintf(out, cap, "%lld:%lld", (long long)sec, (long long)sz);
    if (pos <= 0 || (size_t)pos >= cap) return false;

    if (app_exec && app_exec[0]) {
        n = snprintf(p, sizeof p, "%s/%s", app_path, app_exec);
        if (n > 0 && (size_t)n < sizeof p &&
            ios_stat_meta(p, &sz, &sec, &nsec, &is_dir) && !is_dir) {
            pos += snprintf(out + pos, cap - (size_t)pos, "|%lld:%lld",
                            (long long)sec, (long long)sz);
            if ((size_t)pos >= cap) return false;
        }
        n = snprintf(p, sizeof p, "%s/%s.debug.dylib", app_path, app_exec);
        if (n > 0 && (size_t)n < sizeof p &&
            ios_stat_meta(p, &sz, &sec, &nsec, &is_dir) && !is_dir) {
            pos += snprintf(out + pos, cap - (size_t)pos, "|%lld:%lld",
                            (long long)sec, (long long)sz);
            if ((size_t)pos >= cap) return false;
        }
    }

    n = snprintf(p, sizeof p, "%s/_CodeSignature/CodeResources", app_path);
    if (n > 0 && (size_t)n < sizeof p &&
        ios_stat_meta(p, &sz, &sec, &nsec, &is_dir) && !is_dir) {
        pos += snprintf(out + pos, cap - (size_t)pos, "|%lld:%lld",
                        (long long)sec, (long long)sz);
        if ((size_t)pos >= cap) return false;
    }
    return true;
}

static bool ios_path_has_prefix(const char *path, const char *prefix, size_t plen) {
    if (!path || !prefix || plen == 0) return false;
    if (strncmp(path, prefix, plen) != 0) return false;
    return path[plen] == '\0' || path[plen] == '/';
}

/* Checks Xcode's XCBuildData/build.db (when co-located with DerivedData) for any external
 * source file outside workdir (e.g. a sibling local Swift Package) newer than the built .app. */
static bool ios_external_inputs_newer(const char *workdir, const char *app_path,
                                      const char *app_exec) {
    if (!workdir || !workdir[0] || !app_path || !app_path[0]) return false;
    const char *bp = strstr(app_path, "/Build/Products/");
    if (!bp) return false;

    size_t dd_len = (size_t)(bp - app_path);
    char db_path[MCODE_PATH_MAX + 64];
    int dn = snprintf(db_path, sizeof db_path, "%.*s/Build/Intermediates.noindex/XCBuildData/build.db",
                      (int)dd_len, app_path);
    if (dn <= 0 || (size_t)dn >= sizeof db_path || !ios_path_is_file(db_path)) return false;

    /* Use the latest timestamp among Info.plist, main binary, and CodeResources because
     * ProcessInfoPlistFile runs before linking/signing finishes. */
    int64_t app_sec = 0, app_nsec = 0;
    bool have_app_ts = false;
    const char *probes[3] = { "Info.plist", (app_exec && app_exec[0]) ? app_exec : NULL,
                              "_CodeSignature/CodeResources" };
    for (int pi = 0; pi < 3; ++pi) {
        if (!probes[pi]) continue;
        char probe_path[MCODE_PATH_MAX + 160];
        int pn = snprintf(probe_path, sizeof probe_path, "%s/%s", app_path, probes[pi]);
        if (pn <= 0 || (size_t)pn >= sizeof probe_path) continue;
        int64_t ps = 0, pns = 0;
        if (ios_stat_meta(probe_path, NULL, &ps, &pns, NULL)) {
            if (!have_app_ts || ps > app_sec || (ps == app_sec && pns > app_nsec)) {
                app_sec = ps;
                app_nsec = pns;
                have_app_ts = true;
            }
        }
    }
    if (!have_app_ts) return false;

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return false;
    }
    sqlite3_busy_timeout(db, 50);

    size_t wlen = ios_trim_root_len(workdir);
    bool dirty = false;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT key FROM key_names WHERE key LIKE 'N/%'", -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *key = (const char *)sqlite3_column_text(stmt, 0);
            if (!key || key[0] != 'N' || key[1] != '/') continue;
            const char *p = key + 1;
            if (ios_path_has_prefix(p, workdir, wlen)) continue;
            if (ios_path_has_prefix(p, app_path, dd_len)) continue;
            if (strncmp(p, "/Applications/", 14) == 0 ||
                strncmp(p, "/System/", 8) == 0 ||
                strncmp(p, "/Library/", 9) == 0 ||
                strncmp(p, "/usr/", 5) == 0 ||
                strncmp(p, "/private/var/", 13) == 0 ||
                strncmp(p, "/var/", 5) == 0 ||
                strncmp(p, "/tmp/", 5) == 0 ||
                strstr(p, "/Library/Developer/") != NULL ||
                strstr(p, "/Library/Caches/") != NULL ||
                strstr(p, "/DerivedData/") != NULL ||
                strstr(p, ".noindex/") != NULL) {
                continue;
            }
            int64_t fsec = 0, fnsec = 0;
            bool is_dir = false;
            if (!ios_stat_meta(p, NULL, &fsec, &fnsec, &is_dir)) {
                dirty = true;
                break;
            }
            if (!is_dir && (fsec > app_sec || (fsec == app_sec && fnsec > app_nsec))) {
                dirty = true;
                break;
            }
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return dirty;
}

void mcode_ios_invalidate_run_cache(const char *root) {
    ios_xcode_target target;
    if (!ios_resolve_xcode_target(root, &target)) return;
    char cpath[MCODE_PATH_MAX];
    if (ios_run_cache_path(root, &target, cpath, sizeof cpath)) {
#ifdef _WIN32
        DeleteFileA(cpath);
#else
        unlink(cpath);
#endif
    }
    char ppath[MCODE_PATH_MAX];
    if (ios_pif_cache_path(root, &target, ppath, sizeof ppath)) {
#ifdef _WIN32
        DeleteFileA(ppath);
#else
        unlink(ppath);
#endif
    }
    char rpath[MCODE_PATH_MAX];
    if (ios_req_cache_path(root, &target, rpath, sizeof rpath)) {
#ifdef _WIN32
        DeleteFileA(rpath);
#else
        unlink(rpath);
#endif
    }
}

static bool ios_swb_path_safe(const char *p) {
    if (!p || !p[0]) return false;
    for (const char *s = p; *s; ++s) {
        if (*s == '"' || *s == '\n' || *s == '\r') return false;
    }
    return true;
}

static bool ios_resolve_swbuild_bin(const char *dev_dir, char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
#ifdef _WIN32
    (void)dev_dir;
    return false;
#else
    const char *swb_ov = getenv("MCODE_IOS_SWBUILD_BIN");
    if (swb_ov && swb_ov[0]) {
        if (ios_path_is_file(swb_ov)) {
            if (out && cap > 0) snprintf(out, cap, "%s", swb_ov);
            return true;
        }
        return false;
    }
    /* When test mocks override xcrun without a mock swbuild, stay on the mock path. */
    const char *xc_ov = getenv("MCODE_IOS_XCRUN_BIN");
    if (xc_ov && xc_ov[0]) return false;

#ifdef __APPLE__
    char base[1024] = "";
    const char *dd = (dev_dir && dev_dir[0]) ? dev_dir : getenv("DEVELOPER_DIR");
    if (!dd || !dd[0]) dd = "/Applications/Xcode.app/Contents/Developer";
    size_t dlen = strlen(dd);
    while (dlen > 1 && dd[dlen - 1] == '/') --dlen;
    if (dlen > 10 && strncmp(dd + dlen - 10, "/Developer", 10) == 0) {
        snprintf(base, sizeof base, "%.*s", (int)(dlen - 10), dd);
    } else {
        snprintf(base, sizeof base, "%.*s", (int)dlen, dd);
    }
    static const char *const k_rels[] = {
        "SharedFrameworks/SwiftBuild.framework/Versions/A/Support/swbuild",
        "SharedFrameworks/XCBuild.framework/Versions/A/Support/xcbuild",
    };
    for (size_t i = 0; i < sizeof k_rels / sizeof k_rels[0]; ++i) {
        char cand[1280];
        int n = snprintf(cand, sizeof cand, "%s/%s", base, k_rels[i]);
        if (n > 0 && (size_t)n < sizeof cand && ios_path_is_file(cand)) {
            if (out && cap > 0) snprintf(out, cap, "%s", cand);
            return true;
        }
    }
#else
    (void)dev_dir;
#endif
    return false;
#endif
}

static bool ios_check_fast_relaunch_ex(const char *root, const char *udid,
                                       bool allow_swbuild,
                                       const char *dev_dir,
                                       ios_xcode_target *out_target,
                                       ios_run_cache *out_cache,
                                       char *out_cpath, size_t cpath_cap,
                                       char *out_cur_sig, size_t cur_sig_cap,
                                       uint64_t *out_ws_fp, uint64_t *out_proj_fp,
                                       uint64_t *out_layout_fp,
                                       bool *out_needs_install,
                                       bool *out_use_swbuild) {
    if (out_use_swbuild) *out_use_swbuild = false;
    if (!root || !root[0] || !ios_valid_udid(udid)) return false;
    ios_xcode_target target;
    if (!ios_resolve_xcode_target(root, &target)) return false;
    char cpath[MCODE_PATH_MAX];
    if (!ios_run_cache_path(root, &target, cpath, sizeof cpath)) return false;

    ios_run_cache cache;
    if (!ios_run_cache_load(cpath, &cache)) return false;
    if (cache.ws_fp == 0 || cache.proj_fp == 0) return false;

    char cur_sig[224] = "";
    if (!ios_path_is_dir(cache.app_path) ||
        !ios_compute_app_sig(cache.app_path, cache.app_exec, cur_sig, sizeof cur_sig)) {
        return false;
    }

    uint64_t cur_proj_fp = ios_compute_proj_fp(root, &target);
    if (cur_proj_fp == 0 || cur_proj_fp != cache.proj_fp) return false;

    uint64_t cur_ws_fp = 0, cur_layout_fp = 0;
    if (!ios_fingerprint_tree_both(root, true, &cur_ws_fp, &cur_layout_fp) || cur_ws_fp == 0) {
        return false;
    }

    if (ios_external_inputs_newer(root, cache.app_path, cache.app_exec)) return false;

    bool use_swb = false;
    if (cur_ws_fp != cache.ws_fp) {
        /* Workspace files edited: only fast-build via persistent SWBBuildService when
         * the workspace file-path layout, project structure, and target UDID are unchanged
         * and cached PIF + build-request.json exist. */
        if (!allow_swbuild || cur_layout_fp == 0 || cache.layout_fp == 0 ||
            cur_layout_fp != cache.layout_fp ||
            strcmp(cache.udid, udid) != 0 ||
            !ios_swb_path_safe(cache.pif_path) || !ios_swb_path_safe(cache.req_path) ||
            !ios_path_is_file(cache.pif_path) || !ios_path_is_file(cache.req_path) ||
            !ios_resolve_swbuild_bin(dev_dir, NULL, 0)) {
            return false;
        }
        use_swb = true;
    }

    if (out_target) *out_target = target;
    if (out_cache) *out_cache = cache;
    if (out_cpath && cpath_cap > 0) snprintf(out_cpath, cpath_cap, "%s", cpath);
    if (out_cur_sig && cur_sig_cap > 0) snprintf(out_cur_sig, cur_sig_cap, "%s", cur_sig);
    if (out_ws_fp) *out_ws_fp = cur_ws_fp;
    if (out_proj_fp) *out_proj_fp = cur_proj_fp;
    if (out_layout_fp) *out_layout_fp = cur_layout_fp;
    if (out_use_swbuild) *out_use_swbuild = use_swb;
    if (out_needs_install) {
        *out_needs_install = use_swb ||
                             (strcmp(cache.udid, udid) != 0) ||
                             !cache.app_sig[0] ||
                             (strcmp(cache.app_sig, cur_sig) != 0);
    }
    return true;
}

bool mcode_ios_can_fast_relaunch(const char *root, const char *udid,
                                 char *app_path_out, size_t app_path_cap,
                                 char *bundle_id_out, size_t bundle_id_cap,
                                 bool *out_needs_install) {
    if (app_path_out && app_path_cap > 0) app_path_out[0] = '\0';
    if (bundle_id_out && bundle_id_cap > 0) bundle_id_out[0] = '\0';
    if (out_needs_install) *out_needs_install = true;

    ios_run_cache cache;
    bool needs_install = true;
    if (!ios_check_fast_relaunch_ex(root, udid, false, NULL, NULL, &cache,
                                    NULL, 0, NULL, 0, NULL, NULL, NULL,
                                    &needs_install, NULL)) {
        return false;
    }
    if (app_path_out && app_path_cap > 0) snprintf(app_path_out, app_path_cap, "%s", cache.app_path);
    if (bundle_id_out && bundle_id_cap > 0) snprintf(bundle_id_out, bundle_id_cap, "%s", cache.bundle_id);
    if (out_needs_install) *out_needs_install = needs_install;
    return true;
}

bool mcode_ios_build_run_cmd_ex(const char *root, mcode_ios_project_kind kind,
                                const char *udid, bool already_booted, bool force_rebuild,
                                char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (kind == MCODE_IOS_PROJ_NONE) return false;

    bool has_udid = ios_valid_udid(udid);
    int n = 0;
    switch (kind) {
    case MCODE_IOS_PROJ_FLUTTER:
        n = has_udid ? snprintf(out, cap, "flutter run -d '%s'", udid)
                     : snprintf(out, cap, "flutter run");
        return n > 0 && (size_t)n < cap;
    case MCODE_IOS_PROJ_REACT_NATIVE:
        n = has_udid ? snprintf(out, cap, "npx react-native run-ios --udid '%s'", udid)
                     : snprintf(out, cap, "npx react-native run-ios");
        return n > 0 && (size_t)n < cap;
    case MCODE_IOS_PROJ_EXPO:
        n = has_udid ? snprintf(out, cap, "npx expo run:ios --device '%s'", udid)
                     : snprintf(out, cap, "npx expo run:ios");
        return n > 0 && (size_t)n < cap;
    case MCODE_IOS_PROJ_CAPACITOR:
        n = has_udid ? snprintf(out, cap, "npx cap run ios --target '%s'", udid)
                     : snprintf(out, cap, "npx cap run ios");
        return n > 0 && (size_t)n < cap;
    case MCODE_IOS_PROJ_XCODE: {
        ios_xcode_target target;
        if (!ios_resolve_xcode_target(root, &target)) return false;

        if (force_rebuild) mcode_ios_invalidate_run_cache(root);

        mcode_str cmd;
        mcode_str_init(&cmd);
        if (has_udid) {
            char cpath[MCODE_PATH_MAX] = "";
            char ppath[MCODE_PATH_MAX] = "";
            (void)ios_run_cache_path(root, &target, cpath, sizeof cpath);
            (void)ios_pif_cache_path(root, &target, ppath, sizeof ppath);
            /* Snapshot workspace, layout, & project fingerprints BEFORE xcodebuild starts so any
             * edit made while building is caught on the next Run. */
            uint64_t ws_fp = 0, layout_fp = 0;
            (void)ios_fingerprint_tree_both(root, true, &ws_fp, &layout_fp);
            uint64_t proj_fp = ios_compute_proj_fp(root, &target);
            char ws_hex[24], proj_hex[24], layout_hex[24];
            snprintf(ws_hex, sizeof ws_hex, "%016llx", (unsigned long long)ws_fp);
            snprintf(proj_hex, sizeof proj_hex, "%016llx", (unsigned long long)proj_fp);
            snprintf(layout_hex, sizeof layout_hex, "%016llx", (unsigned long long)layout_fp);

            /* Pre-resolve cached .app path & app signature in C so the shell script stays compact
             * and skips `xcodebuild -showBuildSettings` whenever the project structure is unchanged. */
            ios_run_cache prev;
            memset(&prev, 0, sizeof prev);
            bool have_prev = !force_rebuild && ios_run_cache_load(cpath, &prev);
            const char *cached_app = (have_prev && proj_fp != 0 && prev.proj_fp == proj_fp &&
                                      ios_path_is_dir(prev.app_path))
                ? prev.app_path : "";
            const char *prev_sig = (cached_app[0] && strcmp(prev.udid, udid) == 0 && prev.app_sig[0])
                ? prev.app_sig : "";
            bool need_pif = force_rebuild || !have_prev ||
                            proj_fp == 0 || prev.proj_fp != proj_fp ||
                            layout_fp == 0 || prev.layout_fp != layout_fp ||
                            !ppath[0] || !ios_path_is_file(ppath);

            /* Run via a short helper script file so the terminal command stays compact (~380 chars)
             * instead of wrapping dozens of lines into the PTY. */
            char runner_path[MCODE_PATH_MAX] = "";
            if (!ios_ensure_runner_script(runner_path, sizeof runner_path)) {
                mcode_str_free(&cmd);
                return false;
            }
            mcode_str_append_cstr(&cmd, "/bin/sh ");
            ios_append_sh_quoted(&cmd, runner_path);
            mcode_str_append_cstr(&cmd, " ");
            mcode_str_append_cstr(&cmd, target.flag);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, target.container_rel);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, target.scheme);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, udid);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, cached_app);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, prev_sig);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, cpath);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, ws_hex);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, proj_hex);
            mcode_str_append_cstr(&cmd, already_booted ? " 1 " : " 0 ");
            ios_append_sh_quoted(&cmd, layout_hex);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, ppath);
            mcode_str_append_cstr(&cmd, need_pif ? " 1" : " 0");
        } else {
            mcode_str_append_cstr(&cmd, "xcodebuild ");
            mcode_str_append_cstr(&cmd, target.flag);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, target.container_rel);
            mcode_str_append_cstr(&cmd, " -scheme ");
            ios_append_sh_quoted(&cmd, target.scheme);
            mcode_str_append_cstr(&cmd, " -sdk iphonesimulator build");
        }

        bool ok = cmd.data && cmd.len > 0 && cmd.len < cap;
        if (ok) {
            memcpy(out, cmd.data, cmd.len + 1);
        }
        mcode_str_free(&cmd);
        return ok;
    }
    default:
        return false;
    }
}

bool mcode_ios_build_run_cmd(const char *root, mcode_ios_project_kind kind,
                             const char *udid, char *out, size_t cap) {
    return mcode_ios_build_run_cmd_ex(root, kind, udid, false, false, out, cap);
}

static size_t ios_sanitize_pred_val(const char *src, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!src) return 0;
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && w + 1 < cap; ++p) {
        unsigned char c = *p;
        if (c < 0x20 || c == '"' || c == '\'' || c == '\\' || c == 0x7f) continue;
        out[w++] = (char)c;
    }
    while (w > 0 && out[w - 1] == ' ') --w;
    out[w] = '\0';
    return w;
}

bool mcode_ios_build_log_predicate(const char *process_name, const char *bundle_id,
                                   char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!out || cap < 16) return false;
    char proc[128], bid[256];
    size_t plen = ios_sanitize_pred_val(process_name, proc, sizeof proc);
    size_t blen = ios_sanitize_pred_val(bundle_id, bid, sizeof bid);
    int n = 0;
    if (plen > 0 && blen > 0) {
        n = snprintf(out, cap, "process == \"%s\" OR subsystem BEGINSWITH \"%s\"", proc, bid);
    } else if (plen > 0) {
        n = snprintf(out, cap, "process == \"%s\"", proc);
    } else if (blen > 0) {
        n = snprintf(out, cap, "subsystem BEGINSWITH \"%s\"", bid);
    } else {
        return false;
    }
    return n > 0 && (size_t)n < cap;
}

bool mcode_ios_detect_app_target(const char *root,
                                 char *process_out, size_t process_cap,
                                 char *bundle_id_out, size_t bundle_id_cap) {
    if (process_out && process_cap > 0) process_out[0] = '\0';
    if (bundle_id_out && bundle_id_cap > 0) bundle_id_out[0] = '\0';
    if (!root || !root[0]) return false;

    ios_xcode_target target;
    if (!ios_resolve_xcode_target(root, &target)) return false;

    char proc[128] = "";
    char bid[256] = "";
    char cpath[MCODE_PATH_MAX] = "";
    ios_run_cache cache;
    if (ios_run_cache_path(root, &target, cpath, sizeof cpath) &&
        ios_run_cache_load(cpath, &cache)) {
        if (cache.app_exec[0]) snprintf(proc, sizeof proc, "%s", cache.app_exec);
        if (cache.bundle_id[0]) snprintf(bid, sizeof bid, "%s", cache.bundle_id);
    }
    if (!proc[0] && target.app_name[0]) {
        snprintf(proc, sizeof proc, "%s", target.app_name);
    }
    if (!proc[0] && !bid[0]) return false;

    if (process_out && process_cap > 0) snprintf(process_out, process_cap, "%s", proc);
    if (bundle_id_out && bundle_id_cap > 0) snprintf(bundle_id_out, bundle_id_cap, "%s", bid);
    return true;
}

bool mcode_ios_is_app_bundle(const char *path) {
    if (!path || !path[0]) return false;
    return ios_has_suffix_ci(path, ".app") && ios_path_is_dir(path);
}

bool mcode_ios_is_media_path(const char *path) {
    if (!path || !path[0]) return false;
    return ios_has_suffix_ci(path, ".png") || ios_has_suffix_ci(path, ".jpg") ||
           ios_has_suffix_ci(path, ".jpeg") || ios_has_suffix_ci(path, ".heic") ||
           ios_has_suffix_ci(path, ".gif") || ios_has_suffix_ci(path, ".mp4") ||
           ios_has_suffix_ci(path, ".mov");
}

bool mcode_ios_ascii_to_hid(unsigned char ch, uint32_t *out_usage, bool *out_shift) {
    if (out_usage) *out_usage = 0;
    if (out_shift) *out_shift = false;
    uint32_t u = 0;
    bool sh = false;

    if (ch >= 'a' && ch <= 'z') { u = 0x04u + (uint32_t)(ch - 'a'); }
    else if (ch >= 'A' && ch <= 'Z') { u = 0x04u + (uint32_t)(ch - 'A'); sh = true; }
    else if (ch >= '1' && ch <= '9') { u = 0x1Eu + (uint32_t)(ch - '1'); }
    else if (ch == '0') { u = 0x27u; }
    else {
        switch (ch) {
        case '\n': case '\r': u = 0x28u; break;
        case '\t': u = 0x2Bu; break;
        case ' ':  u = 0x2Cu; break;
        case '-':  u = 0x2Du; break;
        case '_':  u = 0x2Du; sh = true; break;
        case '=':  u = 0x2Eu; break;
        case '+':  u = 0x2Eu; sh = true; break;
        case '[':  u = 0x2Fu; break;
        case '{':  u = 0x2Fu; sh = true; break;
        case ']':  u = 0x30u; break;
        case '}':  u = 0x30u; sh = true; break;
        case '\\': u = 0x31u; break;
        case '|':  u = 0x31u; sh = true; break;
        case ';':  u = 0x33u; break;
        case ':':  u = 0x33u; sh = true; break;
        case '\'': u = 0x34u; break;
        case '"':  u = 0x34u; sh = true; break;
        case '`':  u = 0x35u; break;
        case '~':  u = 0x35u; sh = true; break;
        case ',':  u = 0x36u; break;
        case '<':  u = 0x36u; sh = true; break;
        case '.':  u = 0x37u; break;
        case '>':  u = 0x37u; sh = true; break;
        case '/':  u = 0x38u; break;
        case '?':  u = 0x38u; sh = true; break;
        case '!':  u = 0x1Eu; sh = true; break;
        case '@':  u = 0x1Fu; sh = true; break;
        case '#':  u = 0x20u; sh = true; break;
        case '$':  u = 0x21u; sh = true; break;
        case '%':  u = 0x22u; sh = true; break;
        case '^':  u = 0x23u; sh = true; break;
        case '&':  u = 0x24u; sh = true; break;
        case '*':  u = 0x25u; sh = true; break;
        case '(':  u = 0x26u; sh = true; break;
        case ')':  u = 0x27u; sh = true; break;
        default: return false;
        }
    }
    if (out_usage) *out_usage = u;
    if (out_shift) *out_shift = sh;
    return u != 0;
}

void mcode_ios_map_point(float rx, float ry, float rw, float rh,
                         float px, float py, float *out_nx, float *out_ny) {
    float nx = (rw > 0.0f) ? ((px - rx) / rw) : 0.5f;
    float ny = (rh > 0.0f) ? ((py - ry) / rh) : 0.5f;
    if (nx < 0.0f) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;
    if (out_nx) *out_nx = nx;
    if (out_ny) *out_ny = ny;
}

/* ---- Background Manager Runtime ---- */

static void ios_wake_ui_locked(mcode_ios_mgr *mgr) {
    if (mgr->wake_win && mgr->wake_backend) {
        (void)app_window_wake_event_loop(mgr->wake_win, mgr->wake_backend);
    }
}

typedef struct {
    mcode_str buf;
    mcode_mutex mu;
    mcode_cond cond;
    bool merge_stderr;
    size_t max_bytes;
    bool done;
    int exit_code;
} ios_proc_ctx;

static void ios_proc_on_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    ios_proc_ctx *ctx = (ios_proc_ctx *)user;
    if (is_stderr && !ctx->merge_stderr) return;
    mcode_mutex_lock(&ctx->mu);
    if (ctx->max_bytes == 0 || ctx->buf.len < ctx->max_bytes) {
        size_t take = len;
        if (ctx->max_bytes > 0 && take > ctx->max_bytes - ctx->buf.len) {
            take = ctx->max_bytes - ctx->buf.len;
        }
        if (take > 0) mcode_str_append(&ctx->buf, data, take);
    }
    mcode_mutex_unlock(&ctx->mu);
}

static void ios_proc_on_exit(int exit_code, bool killed, void *user) {
    (void)killed;
    ios_proc_ctx *ctx = (ios_proc_ctx *)user;
    mcode_mutex_lock(&ctx->mu);
    ctx->exit_code = exit_code;
    ctx->done = true;
    mcode_cond_broadcast(&ctx->cond);
    mcode_mutex_unlock(&ctx->mu);
}

static bool ios_run_proc_cancellable(mcode_ios_mgr *mgr, bool is_capture_slot,
                                     const char *const *argv, bool merge_stderr,
                                     int timeout_ms, int *out_exit, char **out_buf) {
    if (out_exit) *out_exit = -1;
    if (out_buf) *out_buf = NULL;
    if (!mgr || !argv || !argv[0] || !argv[0][0]) return false;

    ios_proc_ctx ctx;
    mcode_str_init(&ctx.buf);
    mcode_mutex_init(&ctx.mu);
    mcode_cond_init(&ctx.cond);
    ctx.merge_stderr = merge_stderr;
    ctx.max_bytes = 4u * 1024u * 1024u;
    ctx.done = false;
    ctx.exit_code = -1;

    mcode_proc *proc = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = argv,
        .merge_stderr = merge_stderr,
        .on_bytes = ios_proc_on_bytes,
        .on_exit = ios_proc_on_exit,
        .user = &ctx,
    });
    if (!proc) {
        mcode_cond_destroy(&ctx.cond);
        mcode_mutex_destroy(&ctx.mu);
        mcode_str_free(&ctx.buf);
        return false;
    }

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || (!is_capture_slot && mgr->cancel_boot)) {
        mcode_mutex_unlock(&mgr->mu);
        mcode_proc_kill(proc);
        mcode_proc_destroy_timeout(proc, 0);
        mcode_cond_destroy(&ctx.cond);
        mcode_mutex_destroy(&ctx.mu);
        mcode_str_free(&ctx.buf);
        return false;
    }
    if (is_capture_slot) mgr->active_capture_proc = proc;
    else mgr->active_op_proc = proc;
    mcode_mutex_unlock(&mgr->mu);

    bool timed_out = false;
    bool cancelled = false;
    double deadline = timeout_ms > 0 ? (mcode_now_mono() + (double)timeout_ms * 1e-3) : 0.0;
    mcode_mutex_lock(&ctx.mu);
    while (!ctx.done) {
        mcode_mutex_lock(&mgr->mu);
        cancelled = mgr->shutdown || (!is_capture_slot && mgr->cancel_boot);
        mcode_mutex_unlock(&mgr->mu);
        if (cancelled) break;

        int wms = 150;
        if (timeout_ms > 0) {
            double rem = deadline - mcode_now_mono();
            if (rem <= 0.0) {
                timed_out = true;
                break;
            }
            int r = (int)(rem * 1000.0);
            if (r < 1) r = 1;
            if (r < wms) wms = r;
        }
        (void)mcode_cond_timedwait_ms(&ctx.cond, &ctx.mu, wms);
    }
    mcode_mutex_unlock(&ctx.mu);

    if (timed_out || cancelled) mcode_proc_kill(proc);

    mcode_mutex_lock(&mgr->mu);
    if (is_capture_slot && mgr->active_capture_proc == proc) mgr->active_capture_proc = NULL;
    if (!is_capture_slot && mgr->active_op_proc == proc) mgr->active_op_proc = NULL;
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
    return !timed_out && !cancelled;
}

static bool ios_resolve_tools_cancellable(mcode_ios_mgr *mgr, bool is_capture_slot,
                                          char *xcrun_out, size_t xcrun_cap) {
    if (xcrun_out && xcrun_cap > 0) xcrun_out[0] = '\0';
    const char *ov = getenv("MCODE_IOS_XCRUN_BIN");
    if (ov && ov[0] && ios_path_is_file(ov)) {
        const char *argv[] = { ov, "--find", "simctl", NULL };
        int rc = -1;
        char *out = NULL;
        bool ok = ios_run_proc_cancellable(mgr, is_capture_slot, argv, false, 4000, &rc, &out) &&
                  rc == 0 && out && out[0];
        free(out);
        if (ok) {
            if (xcrun_out && xcrun_cap > 0) snprintf(xcrun_out, xcrun_cap, "%s", ov);
            return true;
        }
        return false;
    }
#ifdef __APPLE__
    const char *cand = ios_path_is_file("/usr/bin/xcrun") ? "/usr/bin/xcrun" : "xcrun";
    const char *argv[] = { cand, "--find", "simctl", NULL };
    int rc = -1;
    char *out = NULL;
    bool ok = ios_run_proc_cancellable(mgr, is_capture_slot, argv, false, 4000, &rc, &out) &&
              rc == 0 && out && out[0];
    free(out);
    if (ok) {
        if (xcrun_out && xcrun_cap > 0) snprintf(xcrun_out, xcrun_cap, "%s", cand);
        return true;
    }
#else
    (void)mgr;
    (void)is_capture_slot;
#endif
    return false;
}

static void ios_track_opened_udid_locked(mcode_ios_mgr *mgr, const char *udid) {
    if (!mgr || !udid || !udid[0]) return;
    mgr->opened_gen++;
    for (int i = 0; i < mgr->opened_udid_count; ++i) {
        if (strcmp(mgr->opened_udids[i], udid) == 0) return;
    }
    if (mgr->opened_udid_count < MCODE_IOS_MAX_DEVICES) {
        snprintf(mgr->opened_udids[mgr->opened_udid_count++],
                 MCODE_IOS_UDID_MAX, "%s", udid);
    }
}

static void ios_untrack_opened_udid_locked(mcode_ios_mgr *mgr, const char *udid) {
    if (!mgr || !udid || !udid[0]) return;
    for (int i = 0; i < mgr->opened_udid_count; ++i) {
        if (strcmp(mgr->opened_udids[i], udid) == 0) {
            for (int j = i + 1; j < mgr->opened_udid_count; ++j) {
                memcpy(mgr->opened_udids[j - 1], mgr->opened_udids[j], MCODE_IOS_UDID_MAX);
            }
            mgr->opened_udid_count--;
            return;
        }
    }
}

static bool ios_has_pending_op_locked(const mcode_ios_mgr *mgr, ios_op_kind kind, const char *udid) {
    if (!mgr || !udid || !udid[0]) return false;
    for (int i = 0; i < mgr->op_count; ++i) {
        int slot = (mgr->op_head + i) % IOS_CMD_QUEUE_CAP;
        if (mgr->op_q[slot].kind == kind &&
            strcmp(mgr->op_q[slot].udid, udid) == 0) {
            return true;
        }
    }
    return false;
}

static uint64_t ios_hash_rgba(const unsigned char *rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0) return 0;
    size_t total = (size_t)w * (size_t)h * 4;
    size_t stride = total > 65536 ? (total / 4096) : 16;
    if (stride < 4) stride = 4;
    uint64_t hash = 14695981039346656037ULL;
    hash ^= (uint64_t)w; hash *= 1099511628211ULL;
    hash ^= (uint64_t)h; hash *= 1099511628211ULL;
    for (size_t i = 0; i < total; i += stride) {
        hash ^= (uint64_t)rgba[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static void ios_push_log_entry_locked(mcode_ios_mgr *mgr, const mcode_ios_log_entry *src) {
    if (!mgr || !src) return;
    if (!mgr->log_ring) {
        mgr->log_ring = (mcode_ios_log_entry *)calloc(MCODE_IOS_LOG_CAP, sizeof *mgr->log_ring);
        if (!mgr->log_ring) return;
    }
    mcode_ios_log_entry ent = *src;
    ent.seq = ++mgr->log_next_seq;
    if (mgr->log_count < MCODE_IOS_LOG_CAP) {
        int idx = (mgr->log_head + mgr->log_count) % MCODE_IOS_LOG_CAP;
        mgr->log_ring[idx] = ent;
        mgr->log_count++;
    } else {
        mgr->log_ring[mgr->log_head] = ent;
        mgr->log_head = (mgr->log_head + 1) % MCODE_IOS_LOG_CAP;
    }
    mgr->log_gen++;
}

static void ios_push_log_line_locked(mcode_ios_mgr *mgr, const char *line) {
    if (!mgr || !mgr->log_ring || !line || !line[0]) return;
    mcode_ios_log_entry ent;
    if (!mcode_ios_parse_log_line(line, &ent)) return;
    ios_push_log_entry_locked(mgr, &ent);
}

#ifdef __APPLE__
static void ios_push_console_line_locked(mcode_ios_mgr *mgr, const char *line) {
    if (!mgr || !line || !line[0]) return;
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) --len;
    if (len == 0) return;

    mcode_ios_log_entry ent;
    memset(&ent, 0, sizeof ent);

    struct timeval tv;
    if (gettimeofday(&tv, NULL) == 0) {
        struct tm tmv;
        if (localtime_r(&tv.tv_sec, &tmv)) {
            snprintf(ent.time_str, sizeof ent.time_str, "%02d:%02d:%02d.%03d",
                     tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)(tv.tv_usec / 1000));
        }
    }
    const char *proc = mgr->console_proc_name[0]
        ? mgr->console_proc_name
        : (mgr->log_app_name[0] ? mgr->log_app_name : "stdout");
    snprintf(ent.process, sizeof ent.process, "%s", proc);

    size_t mlen = len < sizeof(ent.msg) - 1 ? len : sizeof(ent.msg) - 1;
    memcpy(ent.msg, line, mlen);
    ent.msg[mlen] = '\0';

    if (strstr(ent.msg, "Fatal error:") != NULL ||
        strstr(ent.msg, "Precondition failed") != NULL ||
        strstr(ent.msg, "Assertion failed") != NULL ||
        strstr(ent.msg, "*** Terminating app") != NULL ||
        strstr(ent.msg, "EXC_BAD_ACCESS") != NULL) {
        ent.level = 'F';
    } else if (strstr(ent.msg, "error:") != NULL || strstr(ent.msg, "ERROR:") != NULL) {
        ent.level = 'E';
    } else if (strstr(ent.msg, "warning:") != NULL || strstr(ent.msg, "WARNING:") != NULL) {
        ent.level = 'W';
    } else {
        ent.level = 'I';
    }
    ios_push_log_entry_locked(mgr, &ent);
}

static void *ios_console_reader(void *arg) {
    mcode_ios_mgr *mgr = (mcode_ios_mgr *)arg;
    char chunk[4096];
    for (;;) {
        mcode_mutex_lock(&mgr->mu);
        bool stopping = mgr->shutdown;
        int fd = mgr->console_master_fd;
        mcode_mutex_unlock(&mgr->mu);
        if (stopping || fd < 0) break;

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0) continue;

        ssize_t n = read(fd, chunk, sizeof chunk);
        if (n <= 0) continue;

        bool should_wake = false;
        mcode_mutex_lock(&mgr->mu);
        if (!mgr->shutdown && !mgr->log_paused) {
            uint64_t before = mgr->log_gen;
            const char *p = chunk;
            const char *end = chunk + n;
            while (p < end) {
                const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
                if (!nl) {
                    if (mgr->console_partial.len < 4096) {
                        size_t rem = (size_t)(end - p);
                        if (rem > 4096 - mgr->console_partial.len) rem = 4096 - mgr->console_partial.len;
                        mcode_str_append(&mgr->console_partial, p, rem);
                    }
                    break;
                }
                size_t seg = (size_t)(nl - p);
                if (mgr->console_partial.len > 0) {
                    if (seg > 0 && mgr->console_partial.len < 4096) {
                        size_t take = seg < (4096 - mgr->console_partial.len)
                            ? seg : (4096 - mgr->console_partial.len);
                        mcode_str_append(&mgr->console_partial, p, take);
                    }
                    if (mgr->console_partial.data) {
                        ios_push_console_line_locked(mgr, mgr->console_partial.data);
                    }
                    mcode_str_clear(&mgr->console_partial);
                } else if (seg > 0) {
                    char line[512];
                    size_t take = seg < sizeof(line) - 1 ? seg : sizeof(line) - 1;
                    memcpy(line, p, take);
                    line[take] = '\0';
                    ios_push_console_line_locked(mgr, line);
                }
                p = nl + 1;
            }
            if (mgr->log_gen != before) {
                double now = mcode_now_mono();
                if (now - mgr->log_last_wake >= 0.05) {
                    mgr->log_last_wake = now;
                    should_wake = true;
                }
            }
        }
        if (should_wake) ios_wake_ui_locked(mgr);
        mcode_mutex_unlock(&mgr->mu);
    }
    return NULL;
}
#endif

bool mcode_ios_get_console_pty(mcode_ios_mgr *mgr, const char *process_name,
                               char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    if (!mgr) return false;
#ifdef __APPLE__
    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown) {
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    if (process_name && process_name[0]) {
        snprintf(mgr->console_proc_name, sizeof mgr->console_proc_name, "%s", process_name);
    }
    if (mgr->console_master_fd >= 0 && mgr->console_pty_path[0]) {
        if (out && cap > 0) snprintf(out, cap, "%s", mgr->console_pty_path);
        mcode_mutex_unlock(&mgr->mu);
        return true;
    }

    int master = -1, slave = -1;
    if (openpty(&master, &slave, NULL, NULL, NULL) != 0) {
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    struct termios tio;
    if (tcgetattr(slave, &tio) == 0) {
        tio.c_oflag &= ~(tcflag_t)OPOST;
        tio.c_lflag &= ~(tcflag_t)ECHO;
        (void)tcsetattr(slave, TCSANOW, &tio);
    }
    int mfl = fcntl(master, F_GETFD, 0);
    if (mfl >= 0) (void)fcntl(master, F_SETFD, mfl | FD_CLOEXEC);
    int sfl = fcntl(slave, F_GETFD, 0);
    if (sfl >= 0) (void)fcntl(slave, F_SETFD, sfl | FD_CLOEXEC);
    int nb = fcntl(master, F_GETFL, 0);
    if (nb >= 0) (void)fcntl(master, F_SETFL, nb | O_NONBLOCK);

    char pty_path[128] = "";
    if (ttyname_r(slave, pty_path, sizeof pty_path) != 0 || !pty_path[0]) {
        close(master);
        close(slave);
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    mgr->console_master_fd = master;
    mgr->console_slave_fd = slave;
    snprintf(mgr->console_pty_path, sizeof mgr->console_pty_path, "%s", pty_path);
    mgr->console_started = mcode_thread_create(&mgr->console_thread, ios_console_reader, mgr);
    if (!mgr->console_started) {
        close(master);
        close(slave);
        mgr->console_master_fd = -1;
        mgr->console_slave_fd = -1;
        mgr->console_pty_path[0] = '\0';
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    if (out && cap > 0) snprintf(out, cap, "%s", mgr->console_pty_path);
    mcode_mutex_unlock(&mgr->mu);
    return true;
#else
    (void)process_name;
    return false;
#endif
}

static void ios_log_on_bytes(const char *data, size_t len, bool is_stderr, void *user) {
    (void)is_stderr;
    mcode_ios_mgr *mgr = (mcode_ios_mgr *)user;
    if (!mgr || !data || len == 0) return;

    bool should_wake = false;
    mcode_mutex_lock(&mgr->mu);
    if (!mgr->shutdown && mgr->log_enabled && mgr->log_ring && !mgr->log_paused) {
        uint64_t before = mgr->log_gen;
        const char *p = data;
        const char *end = data + len;
        while (p < end) {
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            if (!nl) {
                if (mgr->log_partial.len < 4096) {
                    size_t rem = (size_t)(end - p);
                    if (rem > 4096 - mgr->log_partial.len) rem = 4096 - mgr->log_partial.len;
                    mcode_str_append(&mgr->log_partial, p, rem);
                }
                break;
            }
            size_t seg = (size_t)(nl - p);
            if (mgr->log_partial.len > 0) {
                if (seg > 0 && mgr->log_partial.len < 4096) {
                    size_t take = seg < (4096 - mgr->log_partial.len)
                        ? seg : (4096 - mgr->log_partial.len);
                    mcode_str_append(&mgr->log_partial, p, take);
                }
                if (mgr->log_partial.data) ios_push_log_line_locked(mgr, mgr->log_partial.data);
                mcode_str_clear(&mgr->log_partial);
            } else if (seg > 0) {
                char line[512];
                size_t take = seg < sizeof(line) - 1 ? seg : sizeof(line) - 1;
                memcpy(line, p, take);
                line[take] = '\0';
                ios_push_log_line_locked(mgr, line);
            }
            p = nl + 1;
        }
        if (mgr->log_gen != before) {
            double now = mcode_now_mono();
            if (now - mgr->log_last_wake >= 0.05) {
                mgr->log_last_wake = now;
                should_wake = true;
            }
        }
    }
    if (should_wake) ios_wake_ui_locked(mgr);
    mcode_mutex_unlock(&mgr->mu);
}

static void ios_log_on_exit(int exit_code, bool killed, void *user) {
    (void)exit_code;
    (void)killed;
    mcode_ios_mgr *mgr = (mcode_ios_mgr *)user;
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->log_exited = true;
    mgr->log_restart_after = mcode_now_mono() + 1.5;
    mcode_cond_broadcast(&mgr->cond);
    mcode_mutex_unlock(&mgr->mu);
}

static void ios_stop_log_stream(mcode_ios_mgr *mgr) {
    mcode_proc *p = NULL;
    mcode_mutex_lock(&mgr->mu);
    p = mgr->log_proc;
    mgr->log_proc = NULL;
    mgr->log_udid[0] = '\0';
    mgr->log_stream_app[0] = '\0';
    mgr->log_stream_bid[0] = '\0';
    mgr->log_exited = false;
    mcode_str_clear(&mgr->log_partial);
    mcode_mutex_unlock(&mgr->mu);
    if (p) {
        mcode_proc_kill(p);
        mcode_proc_destroy_timeout(p, 100);
    }
}

static void ios_sync_log_stream(mcode_ios_mgr *mgr, const char *xcrun,
                                const char *udid, bool want_run) {
    char app_name[128] = "";
    char bundle_id[256] = "";
    mcode_mutex_lock(&mgr->mu);
    bool have = (mgr->log_proc != NULL);
    bool exited = mgr->log_exited;
    bool same = (udid && strcmp(mgr->log_udid, udid) == 0);
    bool filter_changed = (strcmp(mgr->log_stream_app, mgr->log_app_name) != 0 ||
                           strcmp(mgr->log_stream_bid, mgr->log_bundle_id) != 0);
    bool dirty = mgr->log_dirty;
    mgr->log_dirty = false;
    bool can_restart = (mcode_now_mono() >= mgr->log_restart_after);
    bool need_stop = have && (!want_run || !same || exited || filter_changed || dirty);
    bool need_start = want_run && xcrun && xcrun[0] && udid && udid[0] &&
                      (!have || need_stop) && (!exited || can_restart || filter_changed || dirty);
    if (need_start) {
        snprintf(app_name, sizeof app_name, "%s", mgr->log_app_name);
        snprintf(bundle_id, sizeof bundle_id, "%s", mgr->log_bundle_id);
        if (!mgr->log_ring) {
            mgr->log_ring = (mcode_ios_log_entry *)calloc(MCODE_IOS_LOG_CAP, sizeof *mgr->log_ring);
        }
    }
    mcode_mutex_unlock(&mgr->mu);

    if (need_stop) ios_stop_log_stream(mgr);
    if (!need_start) return;

    char pred[512] = "";
    bool has_pred = mcode_ios_build_log_predicate(app_name, bundle_id, pred, sizeof pred);
    const char *argv[14];
    int ai = 0;
    argv[ai++] = xcrun;
    argv[ai++] = "simctl";
    argv[ai++] = "spawn";
    argv[ai++] = udid;
    argv[ai++] = "log";
    argv[ai++] = "stream";
    argv[ai++] = "--style";
    argv[ai++] = "compact";
    argv[ai++] = "--level";
    argv[ai++] = "debug";
    if (has_pred) {
        argv[ai++] = "--predicate";
        argv[ai++] = pred;
    }
    argv[ai] = NULL;

    mcode_proc_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.argv = argv;
    desc.on_bytes = ios_log_on_bytes;
    desc.on_exit = ios_log_on_exit;
    desc.user = mgr;
    mcode_proc *proc = mcode_proc_spawn(&desc);
    if (proc) {
        mcode_mutex_lock(&mgr->mu);
        if (mgr->shutdown || !mgr->log_enabled ||
            strcmp(mgr->log_app_name, app_name) != 0 ||
            strcmp(mgr->log_bundle_id, bundle_id) != 0) {
            mcode_mutex_unlock(&mgr->mu);
            mcode_proc_kill(proc);
            mcode_proc_destroy_timeout(proc, 100);
            return;
        }
        mgr->log_proc = proc;
        snprintf(mgr->log_udid, sizeof mgr->log_udid, "%s", udid);
        snprintf(mgr->log_stream_app, sizeof mgr->log_stream_app, "%s", app_name);
        snprintf(mgr->log_stream_bid, sizeof mgr->log_stream_bid, "%s", bundle_id);
        mgr->log_exited = false;
        mcode_mutex_unlock(&mgr->mu);
    }
}

static void ios_discover(mcode_ios_mgr *mgr) {
    mcode_mutex_lock(&mgr->mu);
    uint64_t start_opened_gen = mgr->opened_gen;
    mcode_mutex_unlock(&mgr->mu);

    char xcrun[1024] = "";
    bool has = ios_resolve_tools_cancellable(mgr, true, xcrun, sizeof xcrun);

    mcode_ios_device devs[MCODE_IOS_MAX_DEVICES];
    int dev_count = 0;
    if (has) {
        const char *argv[] = { xcrun, "simctl", "list", "devices", "available", "-j", NULL };
        int rc = -1;
        char *out = NULL;
        if (ios_run_proc_cancellable(mgr, true, argv, false, 8000, &rc, &out) && rc == 0 && out) {
            dev_count = mcode_ios_parse_devices_json(out, strlen(out), devs, MCODE_IOS_MAX_DEVICES);
        }
        free(out);
    }

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown) {
        mcode_mutex_unlock(&mgr->mu);
        return;
    }
    mgr->has_simctl = has;
    snprintf(mgr->xcrun_path, sizeof mgr->xcrun_path, "%s", xcrun);
    mgr->device_count = dev_count;
    if (dev_count > 0) {
        memcpy(mgr->devices, devs, (size_t)dev_count * sizeof devs[0]);
    }

    /* Drop tracked UDIDs that were shut down externally (only if no boot ran concurrently) */
    if (!mgr->booting && !mgr->active_op_proc && mgr->opened_gen == start_opened_gen) {
        for (int oi = mgr->opened_udid_count - 1; oi >= 0; --oi) {
            const char *u = mgr->opened_udids[oi];
            if (ios_has_pending_op_locked(mgr, IOS_OP_BOOT, u)) continue;
            for (int di = 0; di < dev_count; ++di) {
                if (strcmp(mgr->devices[di].udid, u) == 0) {
                    if (mgr->devices[di].state == MCODE_IOS_DEV_SHUTDOWN) {
                        ios_untrack_opened_udid_locked(mgr, u);
                    }
                    break;
                }
            }
        }
    }

    /* Preserve selected UDID if still present, else prefer first Booted device, else first device.
     * If selected device is not booted (and not actively booting), auto-attach to any booted device. */
    int sel_idx = -1;
    if (mgr->selected_udid[0]) {
        for (int i = 0; i < dev_count; ++i) {
            if (strcmp(mgr->devices[i].udid, mgr->selected_udid) == 0) { sel_idx = i; break; }
        }
    }
    if ((sel_idx < 0 || (!mgr->booting && mgr->devices[sel_idx].state != MCODE_IOS_DEV_BOOTED &&
                         dev_count > 0 && mgr->devices[0].state == MCODE_IOS_DEV_BOOTED)) &&
        dev_count > 0) {
        if (sel_idx != 0) {
            mgr->has_frame = false;
            mgr->frame_hash = 0;
            mgr->frame_gen++;
            mgr->appearance = MCODE_IOS_APPEARANCE_UNKNOWN;
            mgr->appearance_queried_udid[0] = '\0';
        }
        sel_idx = 0;
        snprintf(mgr->selected_udid, sizeof mgr->selected_udid, "%s", mgr->devices[0].udid);
    } else if (dev_count == 0) {
        mgr->selected_udid[0] = '\0';
    }

    bool booted = (sel_idx >= 0 && mgr->devices[sel_idx].state == MCODE_IOS_DEV_BOOTED);
    mgr->connected = booted;
    if (booted) {
        mgr->booting = false;
        mgr->booting_name[0] = '\0';
    } else {
        if (mgr->has_frame) {
            mgr->has_frame = false;
            mgr->frame_gen++;
        }
        mgr->appearance = MCODE_IOS_APPEARANCE_UNKNOWN;
        mgr->appearance_queried_udid[0] = '\0';
    }
    mgr->refreshing = false;
    mgr->last_discover_at = mcode_now_mono();
    mgr->discover_gen++;
    ios_wake_ui_locked(mgr);
    mcode_mutex_unlock(&mgr->mu);
}

static void ios_capture_frame(mcode_ios_mgr *mgr, const char *xcrun, const char *udid) {
    if (!mgr->tmp_shot_path[0]) {
        char id[MCODE_ID_MAX];
        mcode_gen_id(id, sizeof id, "iossim");
#ifdef _WIN32
        snprintf(mgr->tmp_shot_path, sizeof mgr->tmp_shot_path, "%s.png", id);
#else
        snprintf(mgr->tmp_shot_path, sizeof mgr->tmp_shot_path, "/tmp/%s.png", id);
#endif
    }

    const char *argv[] = {
        xcrun, "simctl", "io", udid, "screenshot", "--type=png", mgr->tmp_shot_path, NULL
    };
    int rc = -1;
    char *out = NULL;
    bool ok = ios_run_proc_cancellable(mgr, true, argv, false, 4000, &rc, &out) && rc == 0;
    free(out);
    if (!ok) return;

    unsigned char *rgba = NULL;
    int fw = 0, fh = 0;
    if (!app_image_decode_file_rgba(mgr->tmp_shot_path, 720, &rgba, &fw, &fh) ||
        !rgba || fw <= 0 || fh <= 0) {
        free(rgba);
        return;
    }

    uint64_t h = ios_hash_rgba(rgba, fw, fh);
    double now = mcode_now_mono();

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || strcmp(mgr->selected_udid, udid) != 0) {
        free(rgba);
        mcode_mutex_unlock(&mgr->mu);
        return;
    }
    if (h != mgr->frame_hash || !mgr->has_frame) {
        free(mgr->frame_rgba);
        mgr->frame_rgba = rgba;
        mgr->frame_cap = (size_t)fw * (size_t)fh * 4;
        mgr->frame_w = fw;
        mgr->frame_h = fh;
        mgr->device_w = fw;
        mgr->device_h = fh;
        mgr->frame_hash = h;
        mgr->has_frame = true;
        mgr->frame_gen++;
        if (mgr->last_frame_at > 0.0) {
            double dt = now - mgr->last_frame_at;
            if (dt > 0.01 && dt < 5.0) {
                float inst = (float)(1.0 / dt);
                mgr->fps = mgr->fps > 0.0f ? (mgr->fps * 0.7f + inst * 0.3f) : inst;
            }
        }
        mgr->last_frame_at = now;
        ios_wake_ui_locked(mgr);
    } else {
        free(rgba);
    }
    mcode_mutex_unlock(&mgr->mu);
}

static void ios_on_native_frame(const unsigned char *rgba, int fw, int fh,
                                int dw, int dh, void *user) {
    mcode_ios_mgr *mgr = (mcode_ios_mgr *)user;
    if (!mgr || !rgba || fw <= 0 || fh <= 0) return;

    size_t bytes = (size_t)fw * (size_t)fh * 4;
    double now = mcode_now_mono();

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || !mgr->connected) {
        mcode_mutex_unlock(&mgr->mu);
        return;
    }
    if (bytes > mgr->frame_cap || !mgr->frame_rgba) {
        unsigned char *nb = (unsigned char *)realloc(mgr->frame_rgba, bytes);
        if (!nb) {
            mcode_mutex_unlock(&mgr->mu);
            return;
        }
        mgr->frame_rgba = nb;
        mgr->frame_cap = bytes;
    }
    memcpy(mgr->frame_rgba, rgba, bytes);
    mgr->frame_w = fw;
    mgr->frame_h = fh;
    mgr->device_w = dw > 0 ? dw : fw;
    mgr->device_h = dh > 0 ? dh : fh;
    mgr->has_frame = true;
    mgr->frame_gen++;
    if (mgr->last_frame_at > 0.0) {
        double dt = now - mgr->last_frame_at;
        if (dt > 0.004 && dt < 5.0) {
            float inst = (float)(1.0 / dt);
            mgr->fps = mgr->fps > 0.0f ? (mgr->fps * 0.8f + inst * 0.2f) : inst;
        }
    }
    mgr->last_frame_at = now;
    ios_wake_ui_locked(mgr);
    mcode_mutex_unlock(&mgr->mu);
}

static void ios_resolve_dev_dir(mcode_ios_mgr *mgr, bool is_capture_slot,
                                char *out, size_t out_cap) {
    if (out && out_cap > 0) out[0] = '\0';
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->dev_dir_resolved) {
        if (out && out_cap > 0) snprintf(out, out_cap, "%s", mgr->dev_dir);
        mcode_mutex_unlock(&mgr->mu);
        return;
    }
    mcode_mutex_unlock(&mgr->mu);

    char resolved[1024] = "";
    const char *env_dd = getenv("DEVELOPER_DIR");
    if (env_dd && env_dd[0]) {
        snprintf(resolved, sizeof resolved, "%s", env_dd);
    }
#ifdef __APPLE__
    if (!resolved[0]) {
        const char *ov = getenv("MCODE_IOS_XCRUN_BIN");
        if (!ov || !ov[0]) {
            const char *argv[] = { "/usr/bin/xcode-select", "-p", NULL };
            int rc = -1;
            char *pout = NULL;
            if (ios_run_proc_cancellable(mgr, is_capture_slot, argv, false, 3000, &rc, &pout) &&
                rc == 0 && pout) {
                size_t len = strlen(pout);
                while (len > 0 && (pout[len - 1] == '\n' || pout[len - 1] == '\r' ||
                                   pout[len - 1] == ' ' || pout[len - 1] == '\t')) {
                    pout[--len] = '\0';
                }
                if (len > 0) snprintf(resolved, sizeof resolved, "%s", pout);
            }
            free(pout);
        }
    }
#else
    (void)is_capture_slot;
#endif
    if (!resolved[0]) {
        snprintf(resolved, sizeof resolved, "/Applications/Xcode.app/Contents/Developer");
    }

    mcode_mutex_lock(&mgr->mu);
    if (!mgr->dev_dir_resolved) {
        snprintf(mgr->dev_dir, sizeof mgr->dev_dir, "%s", resolved);
        mgr->dev_dir_resolved = true;
    }
    if (out && out_cap > 0) snprintf(out, out_cap, "%s", mgr->dev_dir);
    mcode_mutex_unlock(&mgr->mu);
}

static void ios_disconnect_native(mcode_ios_mgr *mgr) {
    if (!mgr) return;
    mcode_ios_native *old = NULL;
    mcode_mutex_lock(&mgr->native_mu);
    old = mgr->native_stream;
    mgr->native_stream = NULL;
    mgr->native_udid[0] = '\0';
    mcode_mutex_unlock(&mgr->native_mu);

    mcode_mutex_lock(&mgr->mu);
    mgr->using_native = false;
    mgr->has_hid = false;
    mcode_mutex_unlock(&mgr->mu);

    if (old) mcode_ios_native_disconnect(old);
}

static bool ios_sync_native_stream(mcode_ios_mgr *mgr, const char *udid,
                                   bool want_connect, bool paused) {
    mcode_mutex_lock(&mgr->native_mu);
    bool have = (mgr->native_stream != NULL);
    bool same = have && udid && udid[0] && strcmp(mgr->native_udid, udid) == 0;
    if (have && want_connect && same) {
        mcode_ios_native_set_paused(mgr->native_stream, paused);
        mcode_mutex_unlock(&mgr->native_mu);
        return true;
    }
    mcode_mutex_unlock(&mgr->native_mu);

    if (have && (!want_connect || !same)) {
        ios_disconnect_native(mgr);
    }
    if (!want_connect || !udid || !udid[0]) return false;

    double now = mcode_now_mono();
    if (now < mgr->native_retry_after) return false;

    char dev_dir[1024] = "";
    ios_resolve_dev_dir(mgr, true, dev_dir, sizeof dev_dir);
    mcode_mutex_lock(&mgr->mu);
    int max_dim = mgr->viewport_max_dim > 0 ? mgr->viewport_max_dim : 720;
    bool stopping = mgr->shutdown;
    mcode_mutex_unlock(&mgr->mu);
    if (stopping) return false;

    mcode_ios_native *nat = mcode_ios_native_connect(dev_dir, udid, max_dim,
                                                     ios_on_native_frame, mgr);
    if (!nat) {
        mgr->native_retry_after = mcode_now_mono() + 2.0;
        return false;
    }

    mcode_ios_native_set_paused(nat, paused);
    bool has_hid = mcode_ios_native_has_hid(nat);

    mcode_mutex_lock(&mgr->mu);
    stopping = mgr->shutdown || strcmp(mgr->selected_udid, udid) != 0;
    if (!stopping) {
        mcode_mutex_lock(&mgr->native_mu);
        mgr->native_stream = nat;
        snprintf(mgr->native_udid, sizeof mgr->native_udid, "%s", udid);
        mcode_mutex_unlock(&mgr->native_mu);
        mgr->using_native = true;
        mgr->has_hid = has_hid;
        ios_wake_ui_locked(mgr);
    }
    mcode_mutex_unlock(&mgr->mu);

    if (stopping) {
        mcode_ios_native_disconnect(nat);
        return false;
    }
    return true;
}

static void ios_query_appearance(mcode_ios_mgr *mgr, const char *xcrun, const char *udid) {
    const char *argv[] = { xcrun, "simctl", "ui", udid, "appearance", NULL };
    int rc = -1;
    char *out = NULL;
    if (ios_run_proc_cancellable(mgr, true, argv, false, 4000, &rc, &out) && rc == 0 && out) {
        mcode_ios_appearance app = mcode_ios_parse_appearance(out);
        mcode_mutex_lock(&mgr->mu);
        if (strcmp(mgr->selected_udid, udid) == 0) {
            mgr->appearance = app;
            snprintf(mgr->appearance_queried_udid, sizeof mgr->appearance_queried_udid, "%s", udid);
            ios_wake_ui_locked(mgr);
        }
        mcode_mutex_unlock(&mgr->mu);
    }
    free(out);
}

static void *ios_capture_worker(void *arg) {
    mcode_ios_mgr *mgr = (mcode_ios_mgr *)arg;
    for (;;) {
        mcode_mutex_lock(&mgr->mu);
        while (!mgr->shutdown && !mgr->active && !mgr->refresh_requested && !mgr->log_dirty) {
            mcode_cond_timedwait_ms(&mgr->cond, &mgr->mu, 500);
        }
        if (mgr->shutdown) {
            mcode_mutex_unlock(&mgr->mu);
            break;
        }
        double now = mcode_now_mono();
        bool need_discover = mgr->refresh_requested || mgr->discover_gen == 0 ||
                             (now - mgr->last_discover_at >= (mgr->connected ? 4.0 : 2.0));
        mgr->refresh_requested = false;
        if (need_discover) mgr->refreshing = true;
        bool active = mgr->active;
        bool paused = mgr->paused;
        bool connected = mgr->connected;
        bool log_enabled = mgr->log_enabled && active && connected;
        char xcrun[1024];
        char udid[MCODE_IOS_UDID_MAX];
        snprintf(xcrun, sizeof xcrun, "%s", mgr->xcrun_path);
        snprintf(udid, sizeof udid, "%s", mgr->selected_udid);
        bool need_app = connected && xcrun[0] && udid[0] &&
                        strcmp(mgr->appearance_queried_udid, udid) != 0;
        mcode_mutex_unlock(&mgr->mu);

        if (need_discover) {
            ios_discover(mgr);
            mcode_mutex_lock(&mgr->mu);
            active = mgr->active;
            paused = mgr->paused;
            connected = mgr->connected;
            log_enabled = mgr->log_enabled && active && connected;
            snprintf(xcrun, sizeof xcrun, "%s", mgr->xcrun_path);
            snprintf(udid, sizeof udid, "%s", mgr->selected_udid);
            need_app = connected && xcrun[0] && udid[0] &&
                       strcmp(mgr->appearance_queried_udid, udid) != 0;
            mcode_mutex_unlock(&mgr->mu);
        }

        ios_sync_log_stream(mgr, xcrun, udid, log_enabled);

        if (need_app) {
            ios_query_appearance(mgr, xcrun, udid);
        }

        bool native_ok = ios_sync_native_stream(mgr, udid, connected && udid[0] != '\0',
                                                paused || !active);
        if (!native_ok && active && connected && !paused && xcrun[0] && udid[0]) {
            ios_capture_frame(mgr, xcrun, udid);
        }

        mcode_mutex_lock(&mgr->mu);
        if (!mgr->shutdown && !mgr->refresh_requested && !mgr->log_dirty) {
            int wait_ms = native_ok ? 800
                        : ((active && connected && !paused) ? IOS_CAPTURE_INTERVAL_MS : 600);
            mcode_cond_timedwait_ms(&mgr->cond, &mgr->mu, wait_ms);
        }
        mcode_mutex_unlock(&mgr->mu);
    }

    ios_disconnect_native(mgr);
    ios_stop_log_stream(mgr);
    if (mgr->tmp_shot_path[0]) {
#ifdef _WIN32
        DeleteFileA(mgr->tmp_shot_path);
#else
        unlink(mgr->tmp_shot_path);
#endif
    }
    return NULL;
}

static void ios_free_op(ios_op *op) {
    if (!op) return;
    for (int i = 0; i < op->media_count; ++i) free(op->media_paths[i]);
    free(op->media_paths);
    op->media_paths = NULL;
    op->media_count = 0;
    free(op->relaunch);
    op->relaunch = NULL;
}

static void ios_set_status(mcode_ios_mgr *mgr, bool ok, const char *msg) {
    mcode_mutex_lock(&mgr->mu);
    mgr->status_ok = ok;
    snprintf(mgr->status_msg, sizeof mgr->status_msg, "%s", msg ? msg : "");
    mgr->status_seq++;
    if (!ok && msg && msg[0]) snprintf(mgr->error, sizeof mgr->error, "%s", msg);
    else if (ok) mgr->error[0] = '\0';
    ios_wake_ui_locked(mgr);
    mcode_mutex_unlock(&mgr->mu);
}

static char *ios_copy_trimmed_log(const char *raw, const char *fallback) {
    const char *src = (raw && raw[0]) ? raw : fallback;
    if (!src || !src[0]) return NULL;
    const char *s = src;
    const char *e = src + strlen(src);
    while (s < e && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) ++s;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) --e;
    if (s == e) return (fallback && fallback[0] && src != fallback) ? ios_copy_trimmed_log(fallback, NULL) : NULL;
    static const size_t k_max = 16384;
    size_t len = (size_t)(e - s);
    if (len > k_max) len = k_max;
    char *out = (char *)malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

static void ios_set_run_stage(mcode_ios_mgr *mgr, const char *stage) {
    mcode_mutex_lock(&mgr->mu);
    snprintf(mgr->app_run_stage, sizeof mgr->app_run_stage, "%s", stage ? stage : "");
    ios_wake_ui_locked(mgr);
    mcode_mutex_unlock(&mgr->mu);
}

static void ios_finish_app_run(mcode_ios_mgr *mgr, bool ok, const char *msg, const char *full_log) {
    char *log_copy = ok ? NULL : ios_copy_trimmed_log(full_log, msg);
    mcode_mutex_lock(&mgr->mu);
    mgr->app_run_stage[0] = '\0';
    mgr->app_run_status_ok = ok;
    snprintf(mgr->app_run_status, sizeof mgr->app_run_status, "%s", msg ? msg : "");
    free(mgr->app_run_error_log);
    mgr->app_run_error_log = log_copy;
    mgr->app_run_status_seq++;
    ios_wake_ui_locked(mgr);
    mcode_mutex_unlock(&mgr->mu);
}

typedef enum {
    IOS_SWB_OK = 0,
    IOS_SWB_COMPILE_ERROR,
    IOS_SWB_FALLBACK,
} ios_swb_status;

#ifndef _WIN32
static void ios_fd_set_cloexec(int fd) {
    if (fd < 0) return;
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

static void ios_fd_clear_cloexec(int fd) {
    if (fd < 0) return;
    int fl = fcntl(fd, F_GETFD, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC);
}

static void ios_swb_stop(mcode_ios_mgr *mgr, bool force) {
    if (!mgr) return;
    int pid = 0;
    mcode_mutex_lock(&mgr->mu);
    pid = mgr->swb_pid;
    mgr->swb_pid = 0;
    mcode_mutex_unlock(&mgr->mu);

    if (mgr->swb_in_fd >= 0) {
        close(mgr->swb_in_fd);
        mgr->swb_in_fd = -1;
    }
    if (pid > 0) {
        const struct timespec ts = { 0, 10000000L };
        int st = 0;
        bool reaped = (waitpid((pid_t)pid, &st, WNOHANG) == (pid_t)pid);
        if (!reaped && !force) {
            for (int i = 0; i < 25 && !reaped; ++i) {
                (void)nanosleep(&ts, NULL);
                reaped = (waitpid((pid_t)pid, &st, WNOHANG) == (pid_t)pid);
            }
        }
        if (!reaped) {
            (void)kill(-(pid_t)pid, SIGTERM);
            for (int i = 0; i < 20 && !reaped; ++i) {
                (void)nanosleep(&ts, NULL);
                reaped = (waitpid((pid_t)pid, &st, WNOHANG) == (pid_t)pid);
            }
        }
        if (!reaped) {
            (void)kill(-(pid_t)pid, SIGKILL);
            while (waitpid((pid_t)pid, &st, 0) < 0 && errno == EINTR) {}
        }
    }
    if (mgr->swb_out_fd >= 0) {
        close(mgr->swb_out_fd);
        mgr->swb_out_fd = -1;
    }
    mgr->swb_ready = false;
    mgr->swb_bin[0] = '\0';
    mgr->swb_pif_path[0] = '\0';
    mgr->swb_pif_sec = 0;
    mgr->swb_pif_nsec = 0;
}

static bool ios_swb_write_all(int fd, const char *data, size_t len) {
    if (fd < 0 || !data) return false;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

typedef struct {
    bool parse_build;
    bool saw_alive;
    bool saw_completed;
    bool build_ok;
    bool ran_task;
    bool has_err;
    bool is_user_err;
    char err[MCODE_IOS_ERR_MAX];
    mcode_str all_errs;
} ios_swb_parse_state;

static const char *ios_path_basename(const char *p) {
    if (!p) return "";
    const char *sl = strrchr(p, '/');
    return (sl && sl[1]) ? (sl + 1) : p;
}

static void ios_swb_append_err(ios_swb_parse_state *st, const char *line) {
    if (!st || !line || !line[0]) return;
    if (st->all_errs.len >= 16384) return;
    if (st->all_errs.data && st->all_errs.len > 0) {
        size_t llen = strlen(line);
        const char *p = st->all_errs.data;
        while (*p) {
            const char *nl = strchr(p, '\n');
            size_t seg = nl ? (size_t)(nl - p) : strlen(p);
            if (seg == llen && memcmp(p, line, llen) == 0) return;
            if (!nl) break;
            p = nl + 1;
        }
    }
    if (st->all_errs.len > 0) mcode_str_append(&st->all_errs, "\n", 1);
    mcode_str_append_cstr(&st->all_errs, line);
}

static void ios_swb_collect_task_errors(const char *text, ios_swb_parse_state *st) {
    if (!text || !st) return;
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        while (len > 0 && p[len - 1] == '\r') --len;
        if (len > 0) {
            char line[512];
            size_t take = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
            memcpy(line, p, take);
            line[take] = '\0';
            char formatted[MCODE_IOS_ERR_MAX] = "";
            const char *er = strstr(line, ": error: ");
            if (er) {
                /* Compact "/long/dir/File.swift:42:10: error: msg" -> "File.swift:42: msg" */
                const char *msg = er + 9;
                const char *prefix_end = er;
                const char *sl = NULL;
                for (const char *q = line; q < prefix_end; ++q) {
                    if (*q == '/') sl = q;
                }
                const char *short_loc = (sl && sl + 1 < prefix_end) ? (sl + 1) : line;
                int loc_len = (int)(prefix_end - short_loc);
                if (loc_len > 72) loc_len = 72;
                snprintf(formatted, sizeof formatted, "%.*s: %s", loc_len, short_loc, msg);
            } else if (strstr(line, "Undefined symbols") != NULL ||
                       strstr(line, "linker command failed") != NULL) {
                snprintf(formatted, sizeof formatted, "%s", line);
            }
            if (formatted[0]) {
                if (!st->has_err) {
                    snprintf(st->err, sizeof st->err, "%s", formatted);
                    st->has_err = true;
                }
                st->is_user_err = true;
                ios_swb_append_err(st, formatted);
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
}

static void ios_swb_consume_line(const char *line, size_t len, ios_swb_parse_state *st) {
    if (!line || len == 0 || !st) return;
    if (strstr(line, "is alive? yes") != NULL) {
        st->saw_alive = true;
        return;
    }
    if (!st->parse_build || line[0] != '{') return;

    yyjson_doc *doc = yyjson_read(line, len, 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (root && yyjson_is_obj(root)) {
        const char *kind = yyjson_get_str(yyjson_obj_get(root, "kind"));
        if (kind) {
            if (strcmp(kind, "buildCompleted") == 0) {
                const char *res = yyjson_get_str(yyjson_obj_get(root, "result"));
                st->saw_completed = true;
                st->build_ok = (res && strcmp(res, "ok") == 0);
            } else if (strcmp(kind, "taskStarted") == 0) {
                st->ran_task = true;
            } else if (strcmp(kind, "error") == 0) {
                const char *msg = yyjson_get_str(yyjson_obj_get(root, "message"));
                yyjson_val *loc = yyjson_obj_get(root, "location");
                const char *lpath = (loc && yyjson_is_obj(loc))
                    ? yyjson_get_str(yyjson_obj_get(loc, "path")) : NULL;
                yyjson_val *lline_v = (loc && yyjson_is_obj(loc))
                    ? yyjson_obj_get(loc, "line") : NULL;
                int64_t lline = (lline_v && yyjson_is_num(lline_v)) ? yyjson_get_sint(lline_v) : 0;
                yyjson_val *lctx = yyjson_obj_get(root, "locationContext");
                const char *lctx_type = (lctx && yyjson_is_obj(lctx))
                    ? yyjson_get_str(yyjson_obj_get(lctx, "locationType")) : NULL;
                bool task_ctx = (lctx_type && strcmp(lctx_type, "task") == 0);
                if (msg && msg[0]) {
                    char formatted[MCODE_IOS_ERR_MAX];
                    if (lpath && lpath[0] && lline > 0) {
                        snprintf(formatted, sizeof formatted, "%.64s:%lld: %s",
                                 ios_path_basename(lpath), (long long)lline, msg);
                    } else if (lpath && lpath[0]) {
                        snprintf(formatted, sizeof formatted, "%.64s: %s",
                                 ios_path_basename(lpath), msg);
                    } else {
                        snprintf(formatted, sizeof formatted, "%s", msg);
                    }
                    if (!st->has_err) {
                        snprintf(st->err, sizeof st->err, "%s", formatted);
                        st->has_err = true;
                    }
                    if ((lpath && lpath[0]) || task_ctx) st->is_user_err = true;
                    ios_swb_append_err(st, formatted);
                }
            } else if (strcmp(kind, "taskOutput") == 0) {
                const char *data = yyjson_get_str(yyjson_obj_get(root, "data"));
                if (data && data[0]) {
                    ios_swb_collect_task_errors(data, st);
                }
            }
        }
    }
    yyjson_doc_free(doc);
}

static bool ios_swb_read_until_alive(mcode_ios_mgr *mgr, int out_fd, int timeout_ms,
                                     ios_swb_parse_state *st) {
    if (!mgr || out_fd < 0 || !st) return false;
    mcode_str line;
    mcode_str_init(&line);
    char chunk[8192];
    double deadline = mcode_now_mono() + (double)timeout_ms * 1e-3;
    bool eof = false;

    while (!st->saw_alive && !eof) {
        mcode_mutex_lock(&mgr->mu);
        bool stopping = mgr->shutdown;
        mcode_mutex_unlock(&mgr->mu);
        if (stopping) break;

        double rem = deadline - mcode_now_mono();
        if (rem <= 0.0) break;
        int wms = 50;
        int r = (int)(rem * 1000.0);
        if (r < 1) r = 1;
        if (r < wms) wms = r;

        struct pollfd pfd;
        pfd.fd = out_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, wms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        for (;;) {
            ssize_t n = read(out_fd, chunk, sizeof chunk);
            if (n > 0) {
                const char *p = chunk;
                const char *end = chunk + n;
                while (p < end) {
                    const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
                    if (!nl) {
                        size_t rem_b = (size_t)(end - p);
                        if (line.len < 65536) {
                            size_t take = rem_b < (65536 - line.len) ? rem_b : (65536 - line.len);
                            mcode_str_append(&line, p, take);
                        }
                        break;
                    }
                    size_t seg = (size_t)(nl - p);
                    if (line.len < 65536 && seg > 0) {
                        size_t take = seg < (65536 - line.len) ? seg : (65536 - line.len);
                        mcode_str_append(&line, p, take);
                    }
                    while (line.len > 0 && line.data[line.len - 1] == '\r') {
                        line.data[--line.len] = '\0';
                    }
                    if (line.data && line.len > 0) {
                        ios_swb_consume_line(line.data, line.len, st);
                    }
                    mcode_str_clear(&line);
                    p = nl + 1;
                }
                if (st->saw_alive) break;
            } else if (n == 0) {
                eof = true;
                break;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else if (errno == EINTR) {
                continue;
            } else {
                eof = true;
                break;
            }
        }
    }

    if (line.data && line.len > 0 && !st->saw_alive) {
        while (line.len > 0 && line.data[line.len - 1] == '\r') {
            line.data[--line.len] = '\0';
        }
        ios_swb_consume_line(line.data, line.len, st);
    }
    mcode_str_free(&line);
    return st->saw_alive;
}

static bool ios_swb_ensure_session(mcode_ios_mgr *mgr, const char *bin_path,
                                   const char *pif_path, int64_t pif_sec, int64_t pif_nsec) {
    if (!mgr || !bin_path || !bin_path[0] || !pif_path || !pif_path[0]) return false;

    if (mgr->swb_ready && mgr->swb_pid > 0 && mgr->swb_in_fd >= 0 && mgr->swb_out_fd >= 0 &&
        strcmp(mgr->swb_bin, bin_path) == 0 &&
        strcmp(mgr->swb_pif_path, pif_path) == 0 &&
        mgr->swb_pif_sec == pif_sec && mgr->swb_pif_nsec == pif_nsec) {
        int st = 0;
        if (waitpid((pid_t)mgr->swb_pid, &st, WNOHANG) == 0) {
            return true;
        }
        /* Process exited unexpectedly; mark reaped so ios_swb_stop won't waitpid again. */
        mcode_mutex_lock(&mgr->mu);
        mgr->swb_pid = 0;
        mcode_mutex_unlock(&mgr->mu);
        ios_swb_stop(mgr, true);
    } else if (mgr->swb_pid > 0 || mgr->swb_in_fd >= 0 || mgr->swb_out_fd >= 0) {
        ios_swb_stop(mgr, false);
    }

    int in_pipe[2] = { -1, -1 };
    if (pipe(in_pipe) != 0) return false;

    /* Connect stdin to a plain pipe (no libedit/TTY input limits) and stdout/stderr to a PTY on
     * macOS so swbuild's stdio stays line-buffered and flushes errors + buildCompleted immediately. */
    int out_read = -1;
    int out_write = -1;
#ifdef __APPLE__
    if (openpty(&out_read, &out_write, NULL, NULL, NULL) == 0) {
        struct termios tio;
        if (tcgetattr(out_write, &tio) == 0) {
            tio.c_oflag &= ~(tcflag_t)OPOST;
            tio.c_lflag &= ~(tcflag_t)ECHO;
            (void)tcsetattr(out_write, TCSANOW, &tio);
        }
    }
#endif
    if (out_read < 0 || out_write < 0) {
        int out_pipe[2] = { -1, -1 };
        if (pipe(out_pipe) != 0) {
            close(in_pipe[0]);
            close(in_pipe[1]);
            return false;
        }
        out_read = out_pipe[0];
        out_write = out_pipe[1];
    }

    ios_fd_set_cloexec(in_pipe[0]);
    ios_fd_set_cloexec(in_pipe[1]);
    ios_fd_set_cloexec(out_read);
    ios_fd_set_cloexec(out_write);
#ifdef F_SETNOSIGPIPE
    (void)fcntl(in_pipe[1], F_SETNOSIGPIPE, 1);
#endif
    int rfl = fcntl(out_read, F_GETFL, 0);
    if (rfl >= 0) (void)fcntl(out_read, F_SETFL, rfl | O_NONBLOCK);

    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_read); close(out_write);
        return false;
    }
    if (pid == 0) {
        (void)signal(SIGPIPE, SIG_DFL);
        (void)setpgid(0, 0);
        if (in_pipe[0] != STDIN_FILENO) (void)dup2(in_pipe[0], STDIN_FILENO);
        ios_fd_clear_cloexec(STDIN_FILENO);
        if (out_write != STDOUT_FILENO) (void)dup2(out_write, STDOUT_FILENO);
        ios_fd_clear_cloexec(STDOUT_FILENO);
        if (out_write != STDERR_FILENO) (void)dup2(out_write, STDERR_FILENO);
        ios_fd_clear_cloexec(STDERR_FILENO);
        if (in_pipe[0] > STDERR_FILENO) close(in_pipe[0]);
        if (in_pipe[1] > STDERR_FILENO) close(in_pipe[1]);
        if (out_read > STDERR_FILENO) close(out_read);
        if (out_write > STDERR_FILENO) close(out_write);
        execl(bin_path, bin_path, (char *)NULL);
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_write);

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown) {
        mcode_mutex_unlock(&mgr->mu);
        close(in_pipe[1]);
        close(out_read);
        (void)kill(-pid, SIGKILL);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        return false;
    }
    mgr->swb_pid = (int)pid;
    mcode_mutex_unlock(&mgr->mu);

    mgr->swb_in_fd = in_pipe[1];
    mgr->swb_out_fd = out_read;
    snprintf(mgr->swb_bin, sizeof mgr->swb_bin, "%s", bin_path);
    snprintf(mgr->swb_pif_path, sizeof mgr->swb_pif_path, "%s", pif_path);
    mgr->swb_pif_sec = pif_sec;
    mgr->swb_pif_nsec = pif_nsec;

    static const char k_init[] = "createSession mcode\nisAlive\n";
    ios_swb_parse_state init_st;
    memset(&init_st, 0, sizeof init_st);
    if (!ios_swb_write_all(mgr->swb_in_fd, k_init, sizeof(k_init) - 1) ||
        !ios_swb_read_until_alive(mgr, mgr->swb_out_fd, 12000, &init_st)) {
        ios_swb_stop(mgr, true);
        return false;
    }
    mgr->swb_ready = true;
    return true;
}

static ios_swb_status ios_swb_run_build(mcode_ios_mgr *mgr, const char *dev_dir,
                                        const char *req_path, const char *pif_path,
                                        bool *out_ran_task, char *err_out, size_t err_cap,
                                        char **full_err_out) {
    if (out_ran_task) *out_ran_task = false;
    if (err_out && err_cap > 0) err_out[0] = '\0';
    if (full_err_out) *full_err_out = NULL;
    if (!mgr || !ios_swb_path_safe(req_path) || !ios_swb_path_safe(pif_path)) {
        return IOS_SWB_FALLBACK;
    }

    char bin[1024] = "";
    if (!ios_resolve_swbuild_bin(dev_dir, bin, sizeof bin)) return IOS_SWB_FALLBACK;

    int64_t pif_sec = 0, pif_nsec = 0;
    bool pif_dir = false;
    if (!ios_stat_meta(pif_path, NULL, &pif_sec, &pif_nsec, &pif_dir) || pif_dir ||
        !ios_path_is_file(req_path)) {
        return IOS_SWB_FALLBACK;
    }

    if (!ios_swb_ensure_session(mgr, bin, pif_path, pif_sec, pif_nsec)) {
        return IOS_SWB_FALLBACK;
    }

    mcode_str cmd;
    mcode_str_init(&cmd);
    mcode_str_append_cstr(&cmd, "build --buildRequestFile \"");
    mcode_str_append_cstr(&cmd, req_path);
    mcode_str_append_cstr(&cmd, "\" \"");
    mcode_str_append_cstr(&cmd, pif_path);
    mcode_str_append_cstr(&cmd, "\"\nisAlive\n");
    bool wrote = cmd.data && cmd.len > 0 &&
                 ios_swb_write_all(mgr->swb_in_fd, cmd.data, cmd.len);
    mcode_str_free(&cmd);
    if (!wrote) {
        ios_swb_stop(mgr, true);
        return IOS_SWB_FALLBACK;
    }

    ios_swb_parse_state st;
    memset(&st, 0, sizeof st);
    mcode_str_init(&st.all_errs);
    st.parse_build = true;
    if (!ios_swb_read_until_alive(mgr, mgr->swb_out_fd, 120000, &st) || !st.saw_completed) {
        mcode_str_free(&st.all_errs);
        ios_swb_stop(mgr, true);
        return IOS_SWB_FALLBACK;
    }
    if (out_ran_task) *out_ran_task = st.ran_task;
    if (st.build_ok) {
        mcode_str_free(&st.all_errs);
        return IOS_SWB_OK;
    }
    if (st.is_user_err || (st.ran_task && st.has_err)) {
        if (err_out && err_cap > 0) {
            snprintf(err_out, err_cap, "%s",
                     st.err[0] ? st.err : "Incremental iOS build failed.");
        }
        if (full_err_out) {
            *full_err_out = ios_copy_trimmed_log(
                (st.all_errs.data && st.all_errs.len > 0) ? st.all_errs.data : st.err,
                "Incremental iOS build failed.");
        }
        mcode_str_free(&st.all_errs);
        return IOS_SWB_COMPILE_ERROR;
    }
    mcode_str_free(&st.all_errs);
    ios_swb_stop(mgr, true);
    return IOS_SWB_FALLBACK;
}
#else
static void ios_swb_stop(mcode_ios_mgr *mgr, bool force) {
    (void)mgr;
    (void)force;
}

static ios_swb_status ios_swb_run_build(mcode_ios_mgr *mgr, const char *dev_dir,
                                        const char *req_path, const char *pif_path,
                                        bool *out_ran_task, char *err_out, size_t err_cap,
                                        char **full_err_out) {
    (void)mgr; (void)dev_dir; (void)req_path; (void)pif_path;
    if (out_ran_task) *out_ran_task = false;
    if (err_out && err_cap > 0) err_out[0] = '\0';
    if (full_err_out) *full_err_out = NULL;
    return IOS_SWB_FALLBACK;
}
#endif

static bool ios_swb_fix_simulator_codesign(mcode_ios_mgr *mgr, const char *app_path) {
#ifdef __APPLE__
    /* Standalone swbuild injects iOS-only get-task-allow into ad-hoc (--sign -) signatures for
     * CODE_SIGN_STYLE=Automatic projects, which macOS AMFI rejects with error -420 on launch.
     * Re-sign embedded .appex bundles and the outer .app with xcodebuild's exact simulator flags
     * (~13ms) while preserving linker-embedded __TEXT,__entitlements. */
    const char *xc_ov = getenv("MCODE_IOS_XCRUN_BIN");
    if (xc_ov && xc_ov[0]) return true;
    if (!mgr || !app_path || !app_path[0] || !ios_path_is_dir(app_path)) return false;

    char plugins[MCODE_PATH_MAX + 16];
    int pn = snprintf(plugins, sizeof plugins, "%s/PlugIns", app_path);
    if (pn > 0 && (size_t)pn < sizeof plugins && ios_path_is_dir(plugins)) {
        DIR *d = opendir(plugins);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (ent->d_name[0] == '.' || !ios_has_suffix_ci(ent->d_name, ".appex")) continue;
                char ext_path[MCODE_PATH_MAX + 280];
                int en = snprintf(ext_path, sizeof ext_path, "%s/%s", plugins, ent->d_name);
                if (en > 0 && (size_t)en < sizeof ext_path && ios_path_is_dir(ext_path)) {
                    const char *eargv[] = {
                        "/usr/bin/codesign", "--force", "--sign", "-",
                        "--timestamp=none", "--generate-entitlement-der", ext_path, NULL
                    };
                    int erc = -1;
                    if (!ios_run_proc_cancellable(mgr, false, eargv, true, 15000, &erc, NULL) ||
                        erc != 0) {
                        closedir(d);
                        return false;
                    }
                }
            }
            closedir(d);
        }
    }

    const char *argv[] = {
        "/usr/bin/codesign", "--force", "--sign", "-",
        "--timestamp=none", "--generate-entitlement-der", app_path, NULL
    };
    int rc = -1;
    return ios_run_proc_cancellable(mgr, false, argv, true, 15000, &rc, NULL) && rc == 0;
#else
    (void)mgr;
    (void)app_path;
    return true;
#endif
}

static void *ios_op_worker(void *arg) {
    mcode_ios_mgr *mgr = (mcode_ios_mgr *)arg;
    for (;;) {
        mcode_mutex_lock(&mgr->mu);
        while (!mgr->shutdown && mgr->op_count == 0) {
            mcode_cond_timedwait_ms(&mgr->op_cond, &mgr->mu, 500);
        }
        if (mgr->shutdown) {
            mcode_mutex_unlock(&mgr->mu);
            break;
        }
        ios_op op = mgr->op_q[mgr->op_head];
        memset(&mgr->op_q[mgr->op_head], 0, sizeof mgr->op_q[0]);
        mgr->op_head = (mgr->op_head + 1) % IOS_CMD_QUEUE_CAP;
        mgr->op_count--;
        mgr->tool_busy = true;
        if (op.kind == IOS_OP_BOOT) {
            snprintf(mgr->active_boot_udid, sizeof mgr->active_boot_udid, "%s", op.udid);
            mgr->cancel_boot = false;
        }
        char xcrun[1024];
        snprintf(xcrun, sizeof xcrun, "%s", mgr->xcrun_path);
        mcode_ios_appearance cur_app = mgr->appearance;
        mcode_mutex_unlock(&mgr->mu);

        if (!xcrun[0]) {
            if (ios_resolve_tools_cancellable(mgr, false, xcrun, sizeof xcrun) && xcrun[0]) {
                mcode_mutex_lock(&mgr->mu);
                if (!mgr->xcrun_path[0]) {
                    snprintf(mgr->xcrun_path, sizeof mgr->xcrun_path, "%s", xcrun);
                    mgr->has_simctl = true;
                }
                mcode_mutex_unlock(&mgr->mu);
            }
        }

        int rc = -1;
        char *out = NULL;
        bool ok = false;

        if (op.kind == IOS_OP_BOOT) {
            mcode_mutex_lock(&mgr->mu);
            bool abort_now = mgr->shutdown || mgr->cancel_boot;
            if (!abort_now && xcrun[0] && op.udid[0]) ios_track_opened_udid_locked(mgr, op.udid);
            mcode_mutex_unlock(&mgr->mu);

            if (!abort_now && xcrun[0] && op.udid[0]) {
                const char *argv[] = { xcrun, "simctl", "boot", op.udid, NULL };
                bool ran = ios_run_proc_cancellable(mgr, false, argv, true, 60000, &rc, &out);
                bool already_booted = (out && strstr(out, "Unable to boot device in current state: Booted") != NULL);
                ok = ran && (rc == 0 || already_booted);
                mcode_mutex_lock(&mgr->mu);
                bool shutting_down = mgr->shutdown;
                bool boot_cancelled = mgr->cancel_boot;
                mgr->active_boot_udid[0] = '\0';
                mgr->cancel_boot = false;
                if (already_booted || (!ok && !shutting_down && !boot_cancelled)) {
                    ios_untrack_opened_udid_locked(mgr, op.udid);
                }
                if (!ok) {
                    mgr->booting = false;
                    mgr->booting_name[0] = '\0';
                }
                mgr->refresh_requested = true;
                mcode_cond_broadcast(&mgr->cond);
                mcode_mutex_unlock(&mgr->mu);
                if (!shutting_down && !boot_cancelled) {
                    ios_set_status(mgr, ok, ok ? "Simulator booted."
                                               : ((out && out[0]) ? out : "Could not boot iOS Simulator."));
                }
            } else {
                mcode_mutex_lock(&mgr->mu);
                mgr->active_boot_udid[0] = '\0';
                mgr->cancel_boot = false;
                mgr->booting = false;
                mgr->booting_name[0] = '\0';
                mcode_mutex_unlock(&mgr->mu);
            }
        } else if (op.kind == IOS_OP_SHUTDOWN && xcrun[0] && op.udid[0]) {
            const char *argv[] = { xcrun, "simctl", "shutdown", op.udid, NULL };
            bool ran = ios_run_proc_cancellable(mgr, false, argv, true, 30000, &rc, &out);
            bool already_shut = (out && strstr(out, "current state: Shutdown") != NULL);
            ok = ran && (rc == 0 || already_shut);
            mcode_mutex_lock(&mgr->mu);
            if (ok) ios_untrack_opened_udid_locked(mgr, op.udid);
            if (strcmp(mgr->stopping_udid, op.udid) == 0) {
                mgr->stopping = false;
                mgr->stopping_udid[0] = '\0';
            }
            bool shutting_down = mgr->shutdown;
            mgr->refresh_requested = true;
            mcode_cond_broadcast(&mgr->cond);
            mcode_mutex_unlock(&mgr->mu);
            if (!shutting_down && !ok) {
                ios_set_status(mgr, false,
                               (out && out[0]) ? out : "Could not shut down simulator.");
            }
        } else if (op.kind == IOS_OP_TOGGLE_APPEARANCE && xcrun[0] && op.udid[0]) {
            const char *next = (cur_app == MCODE_IOS_APPEARANCE_DARK) ? "light" : "dark";
            const char *argv[] = { xcrun, "simctl", "ui", op.udid, "appearance", next, NULL };
            ok = ios_run_proc_cancellable(mgr, false, argv, true, 10000, &rc, &out) && rc == 0;
            if (ok) {
                mcode_mutex_lock(&mgr->mu);
                mgr->appearance = (strcmp(next, "dark") == 0)
                    ? MCODE_IOS_APPEARANCE_DARK : MCODE_IOS_APPEARANCE_LIGHT;
                mcode_mutex_unlock(&mgr->mu);
                ios_set_status(mgr, true, strcmp(next, "dark") == 0
                               ? "Switched Simulator to Dark mode."
                               : "Switched Simulator to Light mode.");
            } else {
                ios_set_status(mgr, false, "Could not switch simulator appearance.");
            }
        } else if (op.kind == IOS_OP_OPEN_SIM_APP) {
#ifdef __APPLE__
            bool already_running = false;
            const char *pgrep_argv[] = { "/usr/bin/pgrep", "-x", "Simulator", NULL };
            int prc = -1;
            if (ios_run_proc_cancellable(mgr, false, pgrep_argv, false, 1500, &prc, NULL) && prc == 0) {
                already_running = true;
            }
            bool marked_here = false;
            mcode_mutex_lock(&mgr->mu);
            bool abort_now = mgr->shutdown;
            if (!abort_now && !already_running && !mgr->opened_sim_app) {
                mgr->opened_sim_app = true;
                marked_here = true;
            }
            mcode_mutex_unlock(&mgr->mu);
            if (!abort_now) {
                const char *argv[] = { "/usr/bin/open", "-a", "Simulator", NULL };
                ok = ios_run_proc_cancellable(mgr, false, argv, true, 10000, &rc, &out) && rc == 0;
                if (!ok && marked_here) {
                    mcode_mutex_lock(&mgr->mu);
                    if (!mgr->shutdown) mgr->opened_sim_app = false;
                    mcode_mutex_unlock(&mgr->mu);
                }
            }
#endif
            ios_set_status(mgr, ok, ok ? "Opened Simulator.app." : "Could not open Simulator.app.");
        } else if (op.kind == IOS_OP_OPEN_URL && xcrun[0] && op.udid[0] && op.arg[0]) {
            const char *argv[] = { xcrun, "simctl", "openurl", op.udid, op.arg, NULL };
            ok = ios_run_proc_cancellable(mgr, false, argv, true, 10000, &rc, &out) && rc == 0;
            ios_set_status(mgr, ok, ok ? "Opened URL in Simulator." : "Could not open URL in Simulator.");
        } else if (op.kind == IOS_OP_INSTALL_APP && xcrun[0] && op.udid[0] && op.arg[0]) {
            const char *argv[] = { xcrun, "simctl", "install", op.udid, op.arg, NULL };
            ok = ios_run_proc_cancellable(mgr, false, argv, true, 60000, &rc, &out) && rc == 0;
            ios_set_status(mgr, ok, ok ? "Installed .app bundle on Simulator."
                                       : "Could not install .app bundle.");
        } else if (op.kind == IOS_OP_ADD_MEDIA && xcrun[0] && op.udid[0] && op.media_count > 0) {
            const char *argv[IOS_MEDIA_MAX_BATCH + 6];
            int ai = 0;
            argv[ai++] = xcrun;
            argv[ai++] = "simctl";
            argv[ai++] = "addmedia";
            argv[ai++] = op.udid;
            for (int mi = 0; mi < op.media_count && mi < IOS_MEDIA_MAX_BATCH; ++mi) {
                argv[ai++] = op.media_paths[mi];
            }
            argv[ai] = NULL;
            ok = ios_run_proc_cancellable(mgr, false, argv, true, 30000, &rc, &out) && rc == 0;
            ios_set_status(mgr, ok, ok ? "Added media to Simulator Photos."
                                       : "Could not add media to Simulator.");
        } else if (op.kind == IOS_OP_FAST_RELAUNCH && op.relaunch) {
            const ios_relaunch_req *req = op.relaunch;
            double t0 = mcode_now_mono();
            char dev_dir[1024] = "";
            ios_resolve_dev_dir(mgr, false, dev_dir, sizeof dev_dir);
            char nerr[MCODE_IOS_ERR_MAX] = "";
            char *full_err = NULL;
            const char *disp_app = req->app_name[0] ? req->app_name : "iOS app";
            char stage[128];
            char active_sig[224] = "";
            snprintf(active_sig, sizeof active_sig, "%s", req->app_sig);
            bool need_inst = req->needs_install;
            bool did_install = false;
            bool fallback_xcodebuild = false;
            bool compile_failed = false;

            if (req->run_swbuild) {
                snprintf(stage, sizeof stage, "Building %.96s...", disp_app);
                mcode_mutex_lock(&mgr->mu);
                mgr->building = true;
                snprintf(mgr->app_run_stage, sizeof mgr->app_run_stage, "%s", stage);
                ios_wake_ui_locked(mgr);
                mcode_mutex_unlock(&mgr->mu);

                bool ran_task = false;
                ios_swb_status swb_rc = ios_swb_run_build(mgr, dev_dir,
                                                          req->req_path, req->pif_path,
                                                          &ran_task, nerr, sizeof nerr, &full_err);

                mcode_mutex_lock(&mgr->mu);
                mgr->building = false;
                bool shutting_down = mgr->shutdown;
                mcode_mutex_unlock(&mgr->mu);

                if (shutting_down) {
                    ok = false;
                } else if (swb_rc == IOS_SWB_COMPILE_ERROR) {
                    compile_failed = true;
                    ok = false;
                } else if (swb_rc == IOS_SWB_FALLBACK) {
                    fallback_xcodebuild = true;
                    ok = false;
                } else {
                    char post_sig[224] = "";
                    if (!ios_path_is_dir(req->app_path) ||
                        !ios_swb_fix_simulator_codesign(mgr, req->app_path) ||
                        !ios_compute_app_sig(req->app_path, req->app_exec,
                                             post_sig, sizeof post_sig)) {
                        fallback_xcodebuild = true;
                        ok = false;
                    } else {
                        need_inst = req->needs_install || ran_task ||
                                    !req->app_sig[0] || strcmp(req->app_sig, post_sig) != 0;
                        snprintf(active_sig, sizeof active_sig, "%s", post_sig);
                    }
                }
            }

            if (!fallback_xcodebuild && !compile_failed) {
                /* Set app log filter and open console PTY BEFORE launching so startup Swift
                 * print() calls (e.g. .onAppear) are captured immediately without getting cleared. */
                const char *lproc = req->app_exec[0] ? req->app_exec : req->app_name;
                if (lproc[0] || req->bundle_id[0]) {
                    mcode_ios_set_log_app(mgr, lproc, req->bundle_id);
                }
                char stdio_pty[128] = "";
                const char *xc_ov = getenv("MCODE_IOS_XCRUN_BIN");
                if (!xc_ov || !xc_ov[0]) {
                    (void)mcode_ios_get_console_pty(mgr, lproc, stdio_pty, sizeof stdio_pty);
                }

                if (mcode_ios_native_available(dev_dir)) {
                    /* Direct in-process CoreSimulator MIG path (matches Xcode DVTiPhoneSimulator):
                     * skip install when bundle unchanged & still installed, atomic terminate+launch,
                     * and retry with install if a skipped-install launch fails. */
                    bool installed = !need_inst &&
                                     mcode_ios_native_app_installed(dev_dir, req->udid, req->bundle_id);
                    if (!installed) {
                        snprintf(stage, sizeof stage, "Installing %.96s...", disp_app);
                        ios_set_run_stage(mgr, stage);
                        ok = mcode_ios_native_install_app(dev_dir, req->udid, req->app_path,
                                                          nerr, sizeof nerr);
                        did_install = ok;
                    } else {
                        ok = true;
                    }
                    if (ok) {
                        snprintf(stage, sizeof stage, "Launching %.96s...", disp_app);
                        ios_set_run_stage(mgr, stage);
                        int pid = -1;
                        ok = mcode_ios_native_launch_app(dev_dir, req->udid, req->bundle_id, true,
                                                         stdio_pty, &pid, nerr, sizeof nerr);
                        if (!ok && installed) {
                            nerr[0] = '\0';
                            snprintf(stage, sizeof stage, "Installing %.96s...", disp_app);
                            ios_set_run_stage(mgr, stage);
                            if (mcode_ios_native_install_app(dev_dir, req->udid, req->app_path,
                                                             nerr, sizeof nerr)) {
                                did_install = true;
                                nerr[0] = '\0';
                                snprintf(stage, sizeof stage, "Launching %.96s...", disp_app);
                                ios_set_run_stage(mgr, stage);
                                ok = mcode_ios_native_launch_app(dev_dir, req->udid, req->bundle_id,
                                                                 true, stdio_pty, &pid,
                                                                 nerr, sizeof nerr);
                            }
                        }
                    }
                } else if (xcrun[0]) {
                    bool installed = false;
                    if (!need_inst) {
                        const char *chk[] = {
                            xcrun, "simctl", "get_app_container", req->udid, req->bundle_id, "app", NULL
                        };
                        int crc = -1;
                        installed = ios_run_proc_cancellable(mgr, false, chk, false, 8000, &crc, NULL) &&
                                    crc == 0;
                    }
                    if (!installed) {
                        snprintf(stage, sizeof stage, "Installing %.96s...", disp_app);
                        ios_set_run_stage(mgr, stage);
                        const char *ins[] = { xcrun, "simctl", "install", req->udid, req->app_path, NULL };
                        ok = ios_run_proc_cancellable(mgr, false, ins, true, 60000, &rc, &out) && rc == 0;
                        did_install = ok;
                    } else {
                        ok = true;
                    }
                    if (ok) {
                        snprintf(stage, sizeof stage, "Launching %.96s...", disp_app);
                        ios_set_run_stage(mgr, stage);
                        free(out);
                        out = NULL;
                        char stdout_arg[160] = "", stderr_arg[160] = "";
                        const char *lch[10];
                        int li = 0;
                        lch[li++] = xcrun;
                        lch[li++] = "simctl";
                        lch[li++] = "launch";
                        if (stdio_pty[0]) {
                            snprintf(stdout_arg, sizeof stdout_arg, "--stdout=%s", stdio_pty);
                            snprintf(stderr_arg, sizeof stderr_arg, "--stderr=%s", stdio_pty);
                            lch[li++] = stdout_arg;
                            lch[li++] = stderr_arg;
                        }
                        lch[li++] = "--terminate-running-process";
                        lch[li++] = req->udid;
                        lch[li++] = req->bundle_id;
                        lch[li] = NULL;
                        ok = ios_run_proc_cancellable(mgr, false, lch, true, 20000, &rc, &out) && rc == 0;
                        if (!ok && installed) {
                            free(out);
                            out = NULL;
                            snprintf(stage, sizeof stage, "Installing %.96s...", disp_app);
                            ios_set_run_stage(mgr, stage);
                            const char *ins[] = { xcrun, "simctl", "install", req->udid, req->app_path, NULL };
                            if (ios_run_proc_cancellable(mgr, false, ins, true, 60000, &rc, &out) && rc == 0) {
                                did_install = true;
                                free(out);
                                out = NULL;
                                snprintf(stage, sizeof stage, "Launching %.96s...", disp_app);
                                ios_set_run_stage(mgr, stage);
                                ok = ios_run_proc_cancellable(mgr, false, lch, true, 20000, &rc, &out) &&
                                     rc == 0;
                            }
                        }
                    }
                }
            }

            if (ok && req->cache_path[0] && (req->run_swbuild || did_install || req->needs_install)) {
                ios_run_cache upd;
                memset(&upd, 0, sizeof upd);
                snprintf(upd.app_path, sizeof upd.app_path, "%s", req->app_path);
                snprintf(upd.bundle_id, sizeof upd.bundle_id, "%s", req->bundle_id);
                snprintf(upd.app_exec, sizeof upd.app_exec, "%s", req->app_exec);
                snprintf(upd.udid, sizeof upd.udid, "%s", req->udid);
                upd.ws_fp = req->ws_fp;
                upd.proj_fp = req->proj_fp;
                upd.layout_fp = req->layout_fp;
                snprintf(upd.app_sig, sizeof upd.app_sig, "%s", active_sig);
                snprintf(upd.pif_path, sizeof upd.pif_path, "%s", req->pif_path);
                snprintf(upd.req_path, sizeof upd.req_path, "%s", req->req_path);
                (void)ios_run_cache_save(req->cache_path, &upd);
            }

            if (fallback_xcodebuild && req->pif_path[0]) {
#ifdef _WIN32
                DeleteFileA(req->pif_path);
#else
                unlink(req->pif_path);
#endif
            }

            mcode_mutex_lock(&mgr->mu);
            bool shutting_down = mgr->shutdown;
            mgr->launching = false;
            mgr->building = false;
            mgr->app_run_stage[0] = '\0';
            if (!shutting_down && fallback_xcodebuild && req->workdir[0]) {
                snprintf(mgr->fallback_workdir, sizeof mgr->fallback_workdir, "%s", req->workdir);
                mgr->fallback_seq++;
                ios_wake_ui_locked(mgr);
            }
            mcode_mutex_unlock(&mgr->mu);

            if (!shutting_down && !fallback_xcodebuild) {
                if (ok) {
                    double dt = mcode_now_mono() - t0;
                    char msg[MCODE_IOS_ERR_MAX];
                    snprintf(msg, sizeof msg, "%s %.80s on Simulator (%.1fs).",
                             req->run_swbuild ? "Built & relaunched" : "Relaunched",
                             req->app_name[0] ? req->app_name : "app", dt);
                    ios_finish_app_run(mgr, true, msg, NULL);
                } else {
                    const char *detail = nerr[0] ? nerr : ((out && out[0]) ? out : NULL);
                    const char *full = (full_err && full_err[0]) ? full_err : detail;
                    ios_finish_app_run(mgr, false,
                                       detail ? detail
                                              : (req->run_swbuild ? "Incremental iOS build failed."
                                                                  : "Could not relaunch iOS app."),
                                       full);
                }
            }
            free(full_err);
        }

        free(out);
        ios_free_op(&op);

        mcode_mutex_lock(&mgr->mu);
        mgr->tool_busy = (mgr->op_count > 0);
        ios_wake_ui_locked(mgr);
        mcode_mutex_unlock(&mgr->mu);
    }
    ios_swb_stop(mgr, true);
    return NULL;
}

static bool ios_enqueue_op(mcode_ios_mgr *mgr, const ios_op *op) {
    if (!mgr || !op) return false;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || mgr->op_count >= IOS_CMD_QUEUE_CAP) {
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    int slot = (mgr->op_head + mgr->op_count) % IOS_CMD_QUEUE_CAP;
    mgr->op_q[slot] = *op;
    mgr->op_count++;
    mgr->tool_busy = true;
    mcode_cond_broadcast(&mgr->op_cond);
    mcode_mutex_unlock(&mgr->mu);
    return true;
}

mcode_ios_mgr *mcode_ios_create(void) {
    mcode_ios_mgr *mgr = (mcode_ios_mgr *)calloc(1, sizeof *mgr);
    if (!mgr) return NULL;
    mcode_mutex_init(&mgr->mu);
    mcode_mutex_init(&mgr->native_mu);
    mcode_cond_init(&mgr->cond);
    mcode_cond_init(&mgr->op_cond);
    mcode_str_init(&mgr->log_partial);
    mcode_str_init(&mgr->console_partial);
    mgr->swb_in_fd = -1;
    mgr->swb_out_fd = -1;
    mgr->console_master_fd = -1;
    mgr->console_slave_fd = -1;
    mgr->viewport_max_dim = 720;
    mgr->capture_started = mcode_thread_create(&mgr->capture_thread, ios_capture_worker, mgr);
    mgr->op_started = mcode_thread_create(&mgr->op_thread, ios_op_worker, mgr);
    return mgr;
}

void mcode_ios_set_wakeup(mcode_ios_mgr *mgr, void *native_win, const char *backend) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->wake_win = native_win;
    mgr->wake_backend = backend;
    mcode_mutex_unlock(&mgr->mu);
}

static void ios_launch_detached_shutdown(const char *xcrun,
                                         char udids[MCODE_IOS_MAX_DEVICES][MCODE_IOS_UDID_MAX],
                                         int udid_count, bool close_sim_app) {
    if (udid_count <= 0 && !close_sim_app) return;
#ifndef _WIN32
    char xcrun_buf[1024] = "";
    if (xcrun && xcrun[0]) {
        snprintf(xcrun_buf, sizeof xcrun_buf, "%s", xcrun);
    } else {
        const char *ov = getenv("MCODE_IOS_XCRUN_BIN");
        if (ov && ov[0] && ios_path_is_file(ov)) {
            snprintf(xcrun_buf, sizeof xcrun_buf, "%s", ov);
        }
#ifdef __APPLE__
        else if (ios_path_is_file("/usr/bin/xcrun")) {
            snprintf(xcrun_buf, sizeof xcrun_buf, "/usr/bin/xcrun");
        }
#endif
    }

    if (!close_sim_app && udid_count == 1 && xcrun_buf[0]) {
        const char *argv[] = { xcrun_buf, "simctl", "shutdown", udids[0], NULL };
        (void)mcode_proc_launch_detached(argv, NULL, NULL, 0);
        return;
    }

    static const char *const k_ios_stop_script =
        "xcrun=\"$1\"; quit_app=\"$2\"; shift 2\n"
        "if [ -n \"$xcrun\" ]; then\n"
        "  for u in \"$@\"; do\n"
        "    \"$xcrun\" simctl shutdown \"$u\" >/dev/null 2>&1 || true\n"
        "  done\n"
        "fi\n"
        "if [ \"$quit_app\" = \"1\" ] && [ -x /usr/bin/osascript ]; then\n"
        "  /usr/bin/osascript -e 'tell application \"Simulator\" to quit' >/dev/null 2>&1 || true\n"
        "fi\n";
    const char *argv[MCODE_IOS_MAX_DEVICES + 7];
    int ai = 0;
    argv[ai++] = "/bin/sh";
    argv[ai++] = "-c";
    argv[ai++] = k_ios_stop_script;
    argv[ai++] = "mcode-ios-stop";
    argv[ai++] = xcrun_buf;
    argv[ai++] = close_sim_app ? "1" : "0";
    for (int i = 0; i < udid_count && i < MCODE_IOS_MAX_DEVICES; ++i) {
        argv[ai++] = udids[i];
    }
    argv[ai] = NULL;
    (void)mcode_proc_launch_detached(argv, NULL, NULL, 0);
#else
    (void)xcrun;
    (void)udids;
    (void)udid_count;
    (void)close_sim_app;
#endif
}

void mcode_ios_begin_shutdown(mcode_ios_mgr *mgr) {
    if (!mgr) return;
    char xcrun[1024] = "";
    char udids[MCODE_IOS_MAX_DEVICES][MCODE_IOS_UDID_MAX];
    int udid_count = 0;
    bool close_sim_app = false;

    mcode_mutex_lock(&mgr->mu);
    mgr->shutdown = true;
    mgr->active = false;
    if (mgr->active_capture_proc) mcode_proc_kill(mgr->active_capture_proc);
    if (mgr->active_op_proc) mcode_proc_kill(mgr->active_op_proc);
    if (mgr->log_proc) mcode_proc_kill(mgr->log_proc);
    int swb_pid = mgr->swb_pid;
    snprintf(xcrun, sizeof xcrun, "%s", mgr->xcrun_path);
    udid_count = mgr->opened_udid_count;
    if (udid_count > 0) {
        memcpy(udids, mgr->opened_udids, (size_t)udid_count * sizeof udids[0]);
    }
    mgr->opened_udid_count = 0;
    close_sim_app = mgr->opened_sim_app;
    mgr->opened_sim_app = false;
    mcode_cond_broadcast(&mgr->cond);
    mcode_cond_broadcast(&mgr->op_cond);
    mcode_mutex_unlock(&mgr->mu);
#ifndef _WIN32
    if (swb_pid > 0) (void)kill(-(pid_t)swb_pid, SIGTERM);
#else
    (void)swb_pid;
#endif

    ios_launch_detached_shutdown(xcrun, udids, udid_count, close_sim_app);
}

void mcode_ios_destroy(mcode_ios_mgr *mgr) {
    if (!mgr) return;
    mcode_ios_begin_shutdown(mgr);
    if (mgr->capture_started) mcode_thread_join(mgr->capture_thread);
    if (mgr->op_started) mcode_thread_join(mgr->op_thread);
    if (mgr->console_started) mcode_thread_join(mgr->console_thread);
#ifndef _WIN32
    if (mgr->console_master_fd >= 0) close(mgr->console_master_fd);
    if (mgr->console_slave_fd >= 0) close(mgr->console_slave_fd);
#endif
    ios_disconnect_native(mgr);
    for (int i = 0; i < IOS_CMD_QUEUE_CAP; ++i) ios_free_op(&mgr->op_q[i]);
    free(mgr->app_run_error_log);
    free(mgr->frame_rgba);
    free(mgr->log_ring);
    mcode_str_free(&mgr->log_partial);
    mcode_str_free(&mgr->console_partial);
    mcode_cond_destroy(&mgr->op_cond);
    mcode_cond_destroy(&mgr->cond);
    mcode_mutex_destroy(&mgr->native_mu);
    mcode_mutex_destroy(&mgr->mu);
    free(mgr);
}

void mcode_ios_set_active(mcode_ios_mgr *mgr, bool active) {
    if (!mgr) return;
    bool paused_now = false;
    mcode_mutex_lock(&mgr->mu);
    if (mgr->active != active) {
        mgr->active = active;
        mgr->log_dirty = true;
        if (active) mgr->refresh_requested = true;
        mcode_cond_broadcast(&mgr->cond);
    }
    paused_now = mgr->paused || !mgr->active;
    mcode_mutex_unlock(&mgr->mu);

    mcode_mutex_lock(&mgr->native_mu);
    if (mgr->native_stream) mcode_ios_native_set_paused(mgr->native_stream, paused_now);
    mcode_mutex_unlock(&mgr->native_mu);
}

void mcode_ios_set_paused(mcode_ios_mgr *mgr, bool paused) {
    if (!mgr) return;
    bool paused_now = false;
    mcode_mutex_lock(&mgr->mu);
    mgr->paused = paused;
    paused_now = mgr->paused || !mgr->active;
    mcode_cond_broadcast(&mgr->cond);
    mcode_mutex_unlock(&mgr->mu);

    mcode_mutex_lock(&mgr->native_mu);
    if (mgr->native_stream) mcode_ios_native_set_paused(mgr->native_stream, paused_now);
    mcode_mutex_unlock(&mgr->native_mu);
}

void mcode_ios_set_viewport_hint(mcode_ios_mgr *mgr, int px_w, int px_h) {
    if (!mgr) return;
    int m = px_w > px_h ? px_w : px_h;
    if (m < 360) m = 360;
    if (m > 1080) m = 1080;
    mcode_mutex_lock(&mgr->mu);
    bool changed = abs(m - mgr->viewport_max_dim) >= 32;
    if (changed) mgr->viewport_max_dim = m;
    mcode_mutex_unlock(&mgr->mu);
    if (changed) {
        mcode_mutex_lock(&mgr->native_mu);
        if (mgr->native_stream) mcode_ios_native_set_max_dim(mgr->native_stream, m);
        mcode_mutex_unlock(&mgr->native_mu);
    }
}

void mcode_ios_touch_down(mcode_ios_mgr *mgr, float nx, float ny) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->native_mu);
    if (mgr->native_stream) mcode_ios_native_touch(mgr->native_stream, nx, ny, 0);
    mcode_mutex_unlock(&mgr->native_mu);
}

void mcode_ios_touch_move(mcode_ios_mgr *mgr, float nx, float ny) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->native_mu);
    if (mgr->native_stream) mcode_ios_native_touch(mgr->native_stream, nx, ny, 1);
    mcode_mutex_unlock(&mgr->native_mu);
}

void mcode_ios_touch_up(mcode_ios_mgr *mgr, float nx, float ny) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->native_mu);
    if (mgr->native_stream) mcode_ios_native_touch(mgr->native_stream, nx, ny, 2);
    mcode_mutex_unlock(&mgr->native_mu);
}

void mcode_ios_press_home(mcode_ios_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->native_mu);
    if (mgr->native_stream) mcode_ios_native_button(mgr->native_stream, 0);
    mcode_mutex_unlock(&mgr->native_mu);
}

void mcode_ios_press_lock(mcode_ios_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->native_mu);
    if (mgr->native_stream) mcode_ios_native_button(mgr->native_stream, 1);
    mcode_mutex_unlock(&mgr->native_mu);
}

void mcode_ios_send_key(mcode_ios_mgr *mgr, uint32_t hid_usage, bool shift) {
    if (!mgr || hid_usage == 0) return;
    mcode_mutex_lock(&mgr->native_mu);
    if (mgr->native_stream) mcode_ios_native_key(mgr->native_stream, hid_usage, shift);
    mcode_mutex_unlock(&mgr->native_mu);
}

void mcode_ios_send_text(mcode_ios_mgr *mgr, const char *utf8) {
    if (!mgr || !utf8 || !utf8[0]) return;
    mcode_mutex_lock(&mgr->native_mu);
    if (mgr->native_stream) {
        for (const unsigned char *p = (const unsigned char *)utf8; *p; ++p) {
            uint32_t u = 0;
            bool sh = false;
            if (mcode_ios_ascii_to_hid(*p, &u, &sh)) {
                mcode_ios_native_key(mgr->native_stream, u, sh);
            }
        }
    }
    mcode_mutex_unlock(&mgr->native_mu);
}

void mcode_ios_refresh(mcode_ios_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->refresh_requested = true;
    mcode_cond_broadcast(&mgr->cond);
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_ios_select_device(mcode_ios_mgr *mgr, const char *udid) {
    if (!mgr || !udid || !udid[0]) return;
    mcode_mutex_lock(&mgr->mu);
    if (strcmp(mgr->selected_udid, udid) != 0) {
        snprintf(mgr->selected_udid, sizeof mgr->selected_udid, "%s", udid);
        mgr->device_switched = true;
        mgr->has_frame = false;
        mgr->frame_hash = 0;
        mgr->frame_gen++;
        mgr->appearance = MCODE_IOS_APPEARANCE_UNKNOWN;
        mgr->appearance_queried_udid[0] = '\0';
        mgr->connected = false;
        for (int i = 0; i < mgr->device_count; ++i) {
            if (strcmp(mgr->devices[i].udid, udid) == 0) {
                mgr->connected = (mgr->devices[i].state == MCODE_IOS_DEV_BOOTED);
                break;
            }
        }
        mcode_cond_broadcast(&mgr->cond);
    }
    mcode_mutex_unlock(&mgr->mu);
}

bool mcode_ios_boot_device(mcode_ios_mgr *mgr, const char *udid) {
    if (!mgr || !udid || !udid[0]) return false;
    ios_op op;
    memset(&op, 0, sizeof op);
    op.kind = IOS_OP_BOOT;
    snprintf(op.udid, sizeof op.udid, "%s", udid);

    mcode_mutex_lock(&mgr->mu);
    if (strcmp(mgr->selected_udid, udid) != 0) {
        snprintf(mgr->selected_udid, sizeof mgr->selected_udid, "%s", udid);
        mgr->device_switched = true;
        mgr->connected = false;
        mgr->has_frame = false;
        mgr->frame_hash = 0;
        mgr->frame_gen++;
        mgr->appearance = MCODE_IOS_APPEARANCE_UNKNOWN;
        mgr->appearance_queried_udid[0] = '\0';
    }
    mgr->booting = true;
    mgr->booting_name[0] = '\0';
    if (strcmp(mgr->stopping_udid, udid) == 0) {
        mgr->stopping = false;
        mgr->stopping_udid[0] = '\0';
    }
    for (int i = 0; i < mgr->device_count; ++i) {
        if (strcmp(mgr->devices[i].udid, udid) == 0) {
            snprintf(mgr->booting_name, sizeof mgr->booting_name, "%s", mgr->devices[i].name);
            mgr->connected = (mgr->devices[i].state == MCODE_IOS_DEV_BOOTED);
            break;
        }
    }
    mcode_mutex_unlock(&mgr->mu);
    return ios_enqueue_op(mgr, &op);
}

static void ios_add_unique_udid(char udids[MCODE_IOS_MAX_DEVICES][MCODE_IOS_UDID_MAX],
                                int *count, const char *udid) {
    if (!udids || !count || !udid || !udid[0] || *count >= MCODE_IOS_MAX_DEVICES) return;
    for (int i = 0; i < *count; ++i) {
        if (strcmp(udids[i], udid) == 0) return;
    }
    snprintf(udids[*count], MCODE_IOS_UDID_MAX, "%s", udid);
    (*count)++;
}

static bool ios_device_is_active_locked(const mcode_ios_mgr *mgr, const char *udid) {
    if (!mgr || !udid || !udid[0]) return false;
    for (int i = 0; i < mgr->device_count; ++i) {
        if (strcmp(mgr->devices[i].udid, udid) == 0) {
            return mgr->devices[i].state == MCODE_IOS_DEV_BOOTED ||
                   mgr->devices[i].state == MCODE_IOS_DEV_BOOTING;
        }
    }
    return false;
}

static bool ios_enqueue_shutdown_locked(mcode_ios_mgr *mgr, const char *udid,
                                        bool overwrite_stopping) {
    if (!mgr || !udid || !udid[0] || mgr->shutdown) return false;
    if ((mgr->stopping && strcmp(mgr->stopping_udid, udid) == 0) ||
        ios_has_pending_op_locked(mgr, IOS_OP_SHUTDOWN, udid)) {
        return false;
    }
    if (mgr->op_count >= IOS_CMD_QUEUE_CAP) return false;
    ios_op op;
    memset(&op, 0, sizeof op);
    op.kind = IOS_OP_SHUTDOWN;
    snprintf(op.udid, sizeof op.udid, "%s", udid);
    int slot = (mgr->op_head + mgr->op_count) % IOS_CMD_QUEUE_CAP;
    mgr->op_q[slot] = op;
    mgr->op_count++;
    mgr->tool_busy = true;
    if (!mgr->stopping || overwrite_stopping) {
        mgr->stopping = true;
        snprintf(mgr->stopping_udid, sizeof mgr->stopping_udid, "%s", udid);
    }
    return true;
}

bool mcode_ios_shutdown_device(mcode_ios_mgr *mgr, const char *udid) {
    if (!mgr || !udid || !udid[0]) return false;
    mcode_mutex_lock(&mgr->mu);
    bool enqueued = ios_enqueue_shutdown_locked(mgr, udid, true);
    if (enqueued) {
        mcode_cond_broadcast(&mgr->op_cond);
        ios_wake_ui_locked(mgr);
    }
    mcode_mutex_unlock(&mgr->mu);
    return enqueued;
}

void mcode_ios_stop_simulators(mcode_ios_mgr *mgr) {
    if (!mgr) return;
    char udids[MCODE_IOS_MAX_DEVICES][MCODE_IOS_UDID_MAX];
    int udid_count = 0;
    bool changed = false;

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown) {
        mcode_mutex_unlock(&mgr->mu);
        return;
    }

    if (mgr->selected_udid[0] &&
        (mgr->connected || ios_device_is_active_locked(mgr, mgr->selected_udid))) {
        ios_add_unique_udid(udids, &udid_count, mgr->selected_udid);
    }
    if (mgr->active_boot_udid[0]) {
        ios_add_unique_udid(udids, &udid_count, mgr->active_boot_udid);
        mgr->cancel_boot = true;
        if (mgr->active_op_proc) mcode_proc_kill(mgr->active_op_proc);
        changed = true;
    }

    /* Drop any queued-but-unstarted boot ops so closing the tab won't boot them afterwards. */
    int kept = 0;
    for (int qi = 0; qi < mgr->op_count; ++qi) {
        int src = (mgr->op_head + qi) % IOS_CMD_QUEUE_CAP;
        if (mgr->op_q[src].kind == IOS_OP_BOOT) {
            ios_free_op(&mgr->op_q[src]);
            changed = true;
            continue;
        }
        int dst = (mgr->op_head + kept) % IOS_CMD_QUEUE_CAP;
        if (dst != src) {
            mgr->op_q[dst] = mgr->op_q[src];
            memset(&mgr->op_q[src], 0, sizeof mgr->op_q[src]);
        }
        kept++;
    }
    mgr->op_count = kept;

    for (int i = 0; i < mgr->opened_udid_count; ++i) {
        ios_add_unique_udid(udids, &udid_count, mgr->opened_udids[i]);
    }

    if (mgr->booting) {
        mgr->booting = false;
        mgr->booting_name[0] = '\0';
        changed = true;
    }

    for (int i = 0; i < udid_count; ++i) {
        if (ios_enqueue_shutdown_locked(mgr, udids[i], false)) {
            changed = true;
        }
    }

    if (changed) {
        mgr->tool_busy = (mgr->op_count > 0 || mgr->active_op_proc != NULL);
        mcode_cond_broadcast(&mgr->op_cond);
        mcode_cond_broadcast(&mgr->cond);
        ios_wake_ui_locked(mgr);
    }
    mcode_mutex_unlock(&mgr->mu);
}

bool mcode_ios_toggle_appearance(mcode_ios_mgr *mgr) {
    if (!mgr) return false;
    ios_op op;
    memset(&op, 0, sizeof op);
    op.kind = IOS_OP_TOGGLE_APPEARANCE;
    mcode_mutex_lock(&mgr->mu);
    snprintf(op.udid, sizeof op.udid, "%s", mgr->selected_udid);
    mcode_mutex_unlock(&mgr->mu);
    if (!op.udid[0]) return false;
    return ios_enqueue_op(mgr, &op);
}

bool mcode_ios_open_simulator_app(mcode_ios_mgr *mgr) {
    if (!mgr) return false;
    ios_op op;
    memset(&op, 0, sizeof op);
    op.kind = IOS_OP_OPEN_SIM_APP;
    return ios_enqueue_op(mgr, &op);
}

bool mcode_ios_open_url(mcode_ios_mgr *mgr, const char *url) {
    if (!mgr || !url || !url[0]) return false;
    ios_op op;
    memset(&op, 0, sizeof op);
    op.kind = IOS_OP_OPEN_URL;
    mcode_mutex_lock(&mgr->mu);
    snprintf(op.udid, sizeof op.udid, "%s", mgr->selected_udid);
    mcode_mutex_unlock(&mgr->mu);
    if (!op.udid[0]) return false;
    snprintf(op.arg, sizeof op.arg, "%s", url);
    return ios_enqueue_op(mgr, &op);
}

bool mcode_ios_install_app(mcode_ios_mgr *mgr, const char *app_path) {
    if (!mgr || !app_path || !app_path[0]) return false;
    ios_op op;
    memset(&op, 0, sizeof op);
    op.kind = IOS_OP_INSTALL_APP;
    mcode_mutex_lock(&mgr->mu);
    snprintf(op.udid, sizeof op.udid, "%s", mgr->selected_udid);
    mcode_mutex_unlock(&mgr->mu);
    if (!op.udid[0]) return false;
    snprintf(op.arg, sizeof op.arg, "%s", app_path);
    return ios_enqueue_op(mgr, &op);
}

bool mcode_ios_try_fast_relaunch(mcode_ios_mgr *mgr, const char *root, const char *udid) {
    if (!mgr) return false;
    char dev_dir[1024] = "";
    mcode_mutex_lock(&mgr->mu);
    if (mgr->dev_dir_resolved) snprintf(dev_dir, sizeof dev_dir, "%s", mgr->dev_dir);
    mcode_mutex_unlock(&mgr->mu);

    ios_xcode_target target;
    ios_run_cache cache;
    char cpath[MCODE_PATH_MAX] = "";
    char cur_sig[224] = "";
    uint64_t cur_ws_fp = 0, cur_proj_fp = 0, cur_layout_fp = 0;
    bool needs_install = true;
    bool use_swb = false;
    if (!ios_check_fast_relaunch_ex(root, udid, true, dev_dir,
                                    &target, &cache, cpath, sizeof cpath,
                                    cur_sig, sizeof cur_sig,
                                    &cur_ws_fp, &cur_proj_fp, &cur_layout_fp,
                                    &needs_install, &use_swb)) {
        return false;
    }

    ios_relaunch_req *req = (ios_relaunch_req *)calloc(1, sizeof *req);
    if (!req) return false;
    snprintf(req->udid, sizeof req->udid, "%s", udid);
    snprintf(req->workdir, sizeof req->workdir, "%s", root);
    snprintf(req->app_path, sizeof req->app_path, "%s", cache.app_path);
    snprintf(req->bundle_id, sizeof req->bundle_id, "%s", cache.bundle_id);
    snprintf(req->app_exec, sizeof req->app_exec, "%s", cache.app_exec);
    snprintf(req->app_name, sizeof req->app_name, "%s", target.app_name);
    snprintf(req->cache_path, sizeof req->cache_path, "%s", cpath);
    snprintf(req->pif_path, sizeof req->pif_path, "%s", cache.pif_path);
    snprintf(req->req_path, sizeof req->req_path, "%s", cache.req_path);
    req->ws_fp = cur_ws_fp;
    req->proj_fp = cur_proj_fp;
    req->layout_fp = cur_layout_fp ? cur_layout_fp : cache.layout_fp;
    /* For SWB incremental builds, keep the pre-build cached app_sig so we detect whether the
     * build actually modified the .app bundle; for unchanged relaunches, store cur_sig. */
    snprintf(req->app_sig, sizeof req->app_sig, "%s", use_swb ? cache.app_sig : cur_sig);
    req->needs_install = use_swb ? false : needs_install;
    req->run_swbuild = use_swb;

    ios_op op;
    memset(&op, 0, sizeof op);
    op.kind = IOS_OP_FAST_RELAUNCH;
    snprintf(op.udid, sizeof op.udid, "%s", udid);
    op.relaunch = req;

    mcode_mutex_lock(&mgr->mu);
    if (mgr->shutdown || mgr->launching || mgr->op_count >= IOS_CMD_QUEUE_CAP) {
        mcode_mutex_unlock(&mgr->mu);
        free(req);
        return false;
    }
    int slot = (mgr->op_head + mgr->op_count) % IOS_CMD_QUEUE_CAP;
    mgr->op_q[slot] = op;
    mgr->op_count++;
    mgr->tool_busy = true;
    mgr->launching = true;
    mgr->building = use_swb;
    free(mgr->app_run_error_log);
    mgr->app_run_error_log = NULL;
    snprintf(mgr->app_run_stage, sizeof mgr->app_run_stage, "%s %.96s...",
             use_swb ? "Building" : "Launching",
             req->app_name[0] ? req->app_name : "iOS app");
    mcode_cond_broadcast(&mgr->op_cond);
    ios_wake_ui_locked(mgr);
    mcode_mutex_unlock(&mgr->mu);
    return true;
}

char *mcode_ios_copy_run_error_log(mcode_ios_mgr *mgr) {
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

bool mcode_ios_add_media(mcode_ios_mgr *mgr, const char *const *paths, int count) {
    if (!mgr || !paths || count <= 0) return false;
    if (count > IOS_MEDIA_MAX_BATCH) count = IOS_MEDIA_MAX_BATCH;
    ios_op op;
    memset(&op, 0, sizeof op);
    op.kind = IOS_OP_ADD_MEDIA;
    mcode_mutex_lock(&mgr->mu);
    snprintf(op.udid, sizeof op.udid, "%s", mgr->selected_udid);
    mcode_mutex_unlock(&mgr->mu);
    if (!op.udid[0]) return false;
    op.media_paths = (char **)calloc((size_t)count, sizeof *op.media_paths);
    if (!op.media_paths) return false;
    for (int i = 0; i < count; ++i) {
        if (!paths[i] || !paths[i][0]) continue;
        op.media_paths[op.media_count] = strdup(paths[i]);
        if (op.media_paths[op.media_count]) op.media_count++;
    }
    if (op.media_count == 0 || !ios_enqueue_op(mgr, &op)) {
        ios_free_op(&op);
        return false;
    }
    return true;
}

void mcode_ios_clear_error(mcode_ios_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->error[0] = '\0';
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_ios_set_log_enabled(mcode_ios_mgr *mgr, bool enabled) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->log_enabled = enabled;
    mcode_cond_broadcast(&mgr->cond);
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_ios_set_log_paused(mcode_ios_mgr *mgr, bool paused) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->log_paused = paused;
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_ios_set_log_app(mcode_ios_mgr *mgr, const char *process_name, const char *bundle_id) {
    if (!mgr) return;
    char clean_proc[128] = "";
    char clean_bid[256] = "";
    (void)ios_sanitize_pred_val(process_name, clean_proc, sizeof clean_proc);
    (void)ios_sanitize_pred_val(bundle_id, clean_bid, sizeof clean_bid);

    mcode_mutex_lock(&mgr->mu);
    bool changed = (strcmp(mgr->log_app_name, clean_proc) != 0 ||
                    strcmp(mgr->log_bundle_id, clean_bid) != 0);
    if (changed) {
        snprintf(mgr->log_app_name, sizeof mgr->log_app_name, "%s", clean_proc);
        snprintf(mgr->log_bundle_id, sizeof mgr->log_bundle_id, "%s", clean_bid);
        mgr->log_head = 0;
        mgr->log_count = 0;
        mgr->log_gen++;
        mgr->log_dirty = true;
        mgr->log_restart_after = 0.0;
        mcode_cond_broadcast(&mgr->cond);
        ios_wake_ui_locked(mgr);
    }
    mcode_mutex_unlock(&mgr->mu);
}

void mcode_ios_clear_log(mcode_ios_mgr *mgr) {
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    mgr->log_head = 0;
    mgr->log_count = 0;
    mgr->log_gen++;
    mcode_mutex_unlock(&mgr->mu);
}

int mcode_ios_copy_log(mcode_ios_mgr *mgr, mcode_ios_log_entry *out,
                       int max_out, uint64_t *out_gen) {
    if (!mgr || !out || max_out <= 0) return 0;
    mcode_mutex_lock(&mgr->mu);
    int n = mgr->log_count;
    if (n > max_out) n = max_out;
    if (mgr->log_ring && n > 0) {
        int start = mgr->log_count - n;
        for (int i = 0; i < n; ++i) {
            int idx = (mgr->log_head + start + i) % MCODE_IOS_LOG_CAP;
            out[i] = mgr->log_ring[idx];
        }
    }
    if (out_gen) *out_gen = mgr->log_gen;
    mcode_mutex_unlock(&mgr->mu);
    return n;
}

void mcode_ios_get_snapshot(mcode_ios_mgr *mgr, mcode_ios_snapshot *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!mgr) return;
    mcode_mutex_lock(&mgr->mu);
    out->has_simctl = mgr->has_simctl;
    snprintf(out->xcrun_path, sizeof out->xcrun_path, "%s", mgr->xcrun_path);
    out->device_count = mgr->device_count;
    if (mgr->device_count > 0) {
        memcpy(out->devices, mgr->devices, (size_t)mgr->device_count * sizeof out->devices[0]);
    }
    snprintf(out->selected_udid, sizeof out->selected_udid, "%s", mgr->selected_udid);
    out->refreshing = mgr->refreshing;
    out->booting = mgr->booting;
    snprintf(out->booting_name, sizeof out->booting_name, "%s", mgr->booting_name);
    out->launching = mgr->launching;
    out->building = mgr->building;
    out->stopping = mgr->stopping;
    snprintf(out->stopping_udid, sizeof out->stopping_udid, "%s", mgr->stopping_udid);
    out->paused = mgr->paused;
    out->connected = mgr->connected;
    out->using_native = mgr->using_native;
    out->has_hid = mgr->has_hid;
    out->has_frame = mgr->has_frame;
    out->device_w = mgr->device_w;
    out->device_h = mgr->device_h;
    out->frame_w = mgr->frame_w;
    out->frame_h = mgr->frame_h;
    out->frame_gen = mgr->frame_gen;
    out->discover_gen = mgr->discover_gen;
    out->fps = mgr->fps;
    out->appearance = mgr->appearance;
    snprintf(out->error, sizeof out->error, "%s", mgr->error);
    out->tool_busy = mgr->tool_busy;
    snprintf(out->status_msg, sizeof out->status_msg, "%s", mgr->status_msg);
    out->status_ok = mgr->status_ok;
    out->status_seq = mgr->status_seq;
    snprintf(out->app_run_stage, sizeof out->app_run_stage, "%s", mgr->app_run_stage);
    snprintf(out->app_run_status, sizeof out->app_run_status, "%s", mgr->app_run_status);
    out->app_run_status_ok = mgr->app_run_status_ok;
    out->app_run_status_seq = mgr->app_run_status_seq;
    snprintf(out->fallback_workdir, sizeof out->fallback_workdir, "%s", mgr->fallback_workdir);
    out->fallback_seq = mgr->fallback_seq;
    out->log_enabled = mgr->log_enabled;
    out->log_paused = mgr->log_paused;
    out->log_running = (mgr->log_proc != NULL);
    out->log_count = mgr->log_count;
    out->log_gen = mgr->log_gen;
    snprintf(out->log_app_name, sizeof out->log_app_name, "%s", mgr->log_app_name);
    snprintf(out->log_bundle_id, sizeof out->log_bundle_id, "%s", mgr->log_bundle_id);
    mcode_mutex_unlock(&mgr->mu);
}

bool mcode_ios_copy_frame(mcode_ios_mgr *mgr, uint64_t known_gen,
                          unsigned char **out_rgba, int *out_w, int *out_h,
                          int *out_device_w, int *out_device_h, uint64_t *out_gen) {
    if (out_rgba) *out_rgba = NULL;
    if (!mgr) return false;
    mcode_mutex_lock(&mgr->mu);
    if (!mgr->has_frame || !mgr->frame_rgba || mgr->frame_gen == known_gen ||
        mgr->frame_w <= 0 || mgr->frame_h <= 0) {
        if (out_gen) *out_gen = mgr->frame_gen;
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    size_t bytes = (size_t)mgr->frame_w * (size_t)mgr->frame_h * 4;
    unsigned char *copy = (unsigned char *)malloc(bytes);
    if (!copy) {
        mcode_mutex_unlock(&mgr->mu);
        return false;
    }
    memcpy(copy, mgr->frame_rgba, bytes);
    if (out_rgba) *out_rgba = copy;
    else free(copy);
    if (out_w) *out_w = mgr->frame_w;
    if (out_h) *out_h = mgr->frame_h;
    if (out_device_w) *out_device_w = mgr->device_w;
    if (out_device_h) *out_device_h = mgr->device_h;
    if (out_gen) *out_gen = mgr->frame_gen;
    mcode_mutex_unlock(&mgr->mu);
    return true;
}
