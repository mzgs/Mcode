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
#include <yyjson.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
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
} ios_op_kind;

typedef struct {
    ios_op_kind kind;
    char udid[MCODE_IOS_UDID_MAX];
    char arg[1024];
    char **media_paths;
    int media_count;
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

    mcode_proc *active_capture_proc;
    mcode_proc *active_op_proc;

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
    mcode_proc *log_proc;
    mcode_str log_partial;
    mcode_ios_log_entry *log_ring;
    int log_head;
    int log_count;
    uint64_t log_next_seq;
    uint64_t log_gen;
    double log_last_wake;
    double log_restart_after;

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
        strncmp(line, "Timestamp", 9) == 0) {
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

bool mcode_ios_build_run_cmd(const char *root, mcode_ios_project_kind kind,
                             const char *udid, char *out, size_t cap) {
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
        if (!root || !root[0]) return false;
        size_t rlen = ios_trim_root_len(root);
        char name[256] = "";
        const char *flag = "-workspace";
        bool in_ios_sub = false;
        char container_dir[2048] = "";
        if (ios_find_xcode_container(root, ".xcworkspace", name, sizeof name)) {
            flag = "-workspace";
            snprintf(container_dir, sizeof container_dir, "%.*s", (int)rlen, root);
        } else if (ios_find_xcode_container(root, ".xcodeproj", name, sizeof name)) {
            flag = "-project";
            snprintf(container_dir, sizeof container_dir, "%.*s", (int)rlen, root);
        } else {
            char sub[2048];
            if (ios_join_rel(root, rlen, "ios", sub, sizeof sub) && ios_path_is_dir(sub)) {
                in_ios_sub = true;
                if (ios_find_xcode_container(sub, ".xcworkspace", name, sizeof name)) {
                    flag = "-workspace";
                    snprintf(container_dir, sizeof container_dir, "%s", sub);
                } else if (ios_find_xcode_container(sub, ".xcodeproj", name, sizeof name)) {
                    flag = "-project";
                    snprintf(container_dir, sizeof container_dir, "%s", sub);
                }
            }
        }
        if (!name[0]) return false;
        char stem[256];
        snprintf(stem, sizeof stem, "%s", name);
        char *dot = strrchr(stem, '.');
        if (dot) *dot = '\0';

        char scheme[256];
        snprintf(scheme, sizeof scheme, "%s", stem);
        char container_full[2304];
        if (snprintf(container_full, sizeof container_full, "%s/%s", container_dir, name) > 0) {
            if (!ios_find_shared_scheme_in(container_full, stem, scheme, sizeof scheme) &&
                strcmp(flag, "-workspace") == 0) {
                char sib_proj[256] = "";
                if (ios_find_xcode_container(container_dir, ".xcodeproj", sib_proj, sizeof sib_proj) &&
                    snprintf(container_full, sizeof container_full, "%s/%s",
                             container_dir, sib_proj) > 0) {
                    (void)ios_find_shared_scheme_in(container_full, stem, scheme, sizeof scheme);
                }
            }
        }

        char container_rel[320];
        if (in_ios_sub) snprintf(container_rel, sizeof container_rel, "ios/%s", name);
        else snprintf(container_rel, sizeof container_rel, "%s", name);

        mcode_str cmd;
        mcode_str_init(&cmd);
        if (has_udid) {
            /* Run in /bin/sh so zsh/bash/fish all execute identically, and pass container/scheme
             * as positional args so spaces/quotes are never re-parsed. */
            mcode_str_append_cstr(&cmd,
                "/bin/sh -c '"
                "set -e; u=\"$4\"; "
                "set -- xcodebuild \"$1\" \"$2\" -scheme \"$3\" -destination \"platform=iOS Simulator,id=$u\"; "
                "\"$@\" build; "
                "a=$(\"$@\" -showBuildSettings 2>/dev/null | awk -F\" = \" "
                    "\"/^Build settings/{p=\\\"\\\"}"
                    "/^ *FULL_PRODUCT_NAME = /{p=\\$2}"
                    "/^ *TARGET_BUILD_DIR = /&&p~/\\.app\\$/{print \\$2\\\"/\\\"p;exit}\"); "
                "[ -d \"$a\" ] || { echo \"Built .app not found\" >&2; exit 1; }; "
                "b=$(/usr/libexec/PlistBuddy -c \"Print :CFBundleIdentifier\" \"$a/Info.plist\"); "
                "[ -n \"$b\" ] || { echo \"Bundle ID not found\" >&2; exit 1; }; "
                "xcrun simctl bootstatus \"$u\" -b; "
                "xcrun simctl install \"$u\" \"$a\"; "
                "(xcrun simctl terminate \"$u\" \"$b\" 2>/dev/null || true); "
                "xcrun simctl launch \"$u\" \"$b\""
                "' _ ");
            mcode_str_append_cstr(&cmd, flag);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, container_rel);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, scheme);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, udid);
        } else {
            mcode_str_append_cstr(&cmd, "xcodebuild ");
            mcode_str_append_cstr(&cmd, flag);
            mcode_str_append_cstr(&cmd, " ");
            ios_append_sh_quoted(&cmd, container_rel);
            mcode_str_append_cstr(&cmd, " -scheme ");
            ios_append_sh_quoted(&cmd, scheme);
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
    else mgr->active_op_proc = proc;
    mcode_mutex_unlock(&mgr->mu);

    bool timed_out = false;
    bool cancelled = false;
    double deadline = timeout_ms > 0 ? (mcode_now_mono() + (double)timeout_ms * 1e-3) : 0.0;
    mcode_mutex_lock(&ctx.mu);
    while (!ctx.done) {
        mcode_mutex_lock(&mgr->mu);
        cancelled = mgr->shutdown;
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

static bool ios_has_pending_boot_locked(const mcode_ios_mgr *mgr, const char *udid) {
    if (!mgr || !udid || !udid[0]) return false;
    for (int i = 0; i < mgr->op_count; ++i) {
        int slot = (mgr->op_head + i) % IOS_CMD_QUEUE_CAP;
        if (mgr->op_q[slot].kind == IOS_OP_BOOT &&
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

static void ios_push_log_line_locked(mcode_ios_mgr *mgr, const char *line) {
    if (!mgr || !mgr->log_ring || !line || !line[0]) return;
    mcode_ios_log_entry ent;
    if (!mcode_ios_parse_log_line(line, &ent)) return;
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
    mcode_mutex_lock(&mgr->mu);
    bool have = (mgr->log_proc != NULL);
    bool exited = mgr->log_exited;
    bool same = (udid && strcmp(mgr->log_udid, udid) == 0);
    bool can_restart = (mcode_now_mono() >= mgr->log_restart_after);
    bool need_stop = have && (!want_run || !same || exited);
    bool need_start = want_run && xcrun && xcrun[0] && udid && udid[0] &&
                      (!have || need_stop) && (!exited || can_restart);
    if (need_start && !mgr->log_ring) {
        mgr->log_ring = (mcode_ios_log_entry *)calloc(MCODE_IOS_LOG_CAP, sizeof *mgr->log_ring);
    }
    mcode_mutex_unlock(&mgr->mu);

    if (need_stop) ios_stop_log_stream(mgr);
    if (!need_start) return;

    const char *argv[] = {
        xcrun, "simctl", "spawn", udid, "log", "stream",
        "--style", "compact", "--level", "debug", NULL
    };
    mcode_proc_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.argv = argv;
    desc.on_bytes = ios_log_on_bytes;
    desc.on_exit = ios_log_on_exit;
    desc.user = mgr;
    mcode_proc *proc = mcode_proc_spawn(&desc);
    if (proc) {
        mcode_mutex_lock(&mgr->mu);
        if (mgr->shutdown || !mgr->log_enabled) {
            mcode_mutex_unlock(&mgr->mu);
            mcode_proc_kill(proc);
            mcode_proc_destroy_timeout(proc, 100);
            return;
        }
        mgr->log_proc = proc;
        snprintf(mgr->log_udid, sizeof mgr->log_udid, "%s", udid);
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
            if (ios_has_pending_boot_locked(mgr, u)) continue;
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

static void ios_resolve_dev_dir(mcode_ios_mgr *mgr) {
    if (!mgr || mgr->dev_dir_resolved) return;
    mgr->dev_dir_resolved = true;
    const char *env_dd = getenv("DEVELOPER_DIR");
    if (env_dd && env_dd[0]) {
        snprintf(mgr->dev_dir, sizeof mgr->dev_dir, "%s", env_dd);
        return;
    }
#ifdef __APPLE__
    const char *ov = getenv("MCODE_IOS_XCRUN_BIN");
    if (!ov || !ov[0]) {
        const char *argv[] = { "/usr/bin/xcode-select", "-p", NULL };
        int rc = -1;
        char *out = NULL;
        if (ios_run_proc_cancellable(mgr, true, argv, false, 3000, &rc, &out) && rc == 0 && out) {
            size_t len = strlen(out);
            while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r' ||
                               out[len - 1] == ' ' || out[len - 1] == '\t')) {
                out[--len] = '\0';
            }
            if (len > 0) snprintf(mgr->dev_dir, sizeof mgr->dev_dir, "%s", out);
        }
        free(out);
    }
#endif
    if (!mgr->dev_dir[0]) {
        snprintf(mgr->dev_dir, sizeof mgr->dev_dir, "/Applications/Xcode.app/Contents/Developer");
    }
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

    ios_resolve_dev_dir(mgr);
    mcode_mutex_lock(&mgr->mu);
    int max_dim = mgr->viewport_max_dim > 0 ? mgr->viewport_max_dim : 720;
    bool stopping = mgr->shutdown;
    mcode_mutex_unlock(&mgr->mu);
    if (stopping) return false;

    mcode_ios_native *nat = mcode_ios_native_connect(mgr->dev_dir, udid, max_dim,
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
        while (!mgr->shutdown && !mgr->active && !mgr->refresh_requested) {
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
        if (!mgr->shutdown && !mgr->refresh_requested) {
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
}

static void ios_set_status(mcode_ios_mgr *mgr, bool ok, const char *msg) {
    mcode_mutex_lock(&mgr->mu);
    mgr->status_ok = ok;
    snprintf(mgr->status_msg, sizeof mgr->status_msg, "%s", msg ? msg : "");
    mgr->status_seq++;
    if (!ok && msg && msg[0]) snprintf(mgr->error, sizeof mgr->error, "%s", msg);
    ios_wake_ui_locked(mgr);
    mcode_mutex_unlock(&mgr->mu);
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

        if (op.kind == IOS_OP_BOOT && xcrun[0] && op.udid[0]) {
            mcode_mutex_lock(&mgr->mu);
            bool abort_now = mgr->shutdown;
            if (!abort_now) ios_track_opened_udid_locked(mgr, op.udid);
            mcode_mutex_unlock(&mgr->mu);

            if (!abort_now) {
                const char *argv[] = { xcrun, "simctl", "boot", op.udid, NULL };
                bool ran = ios_run_proc_cancellable(mgr, false, argv, true, 60000, &rc, &out);
                bool already_booted = (out && strstr(out, "Unable to boot device in current state: Booted") != NULL);
                ok = ran && (rc == 0 || already_booted);
                mcode_mutex_lock(&mgr->mu);
                bool shutting_down = mgr->shutdown;
                if (already_booted || (!ok && !shutting_down)) {
                    ios_untrack_opened_udid_locked(mgr, op.udid);
                }
                if (!ok) {
                    mgr->booting = false;
                    mgr->booting_name[0] = '\0';
                }
                mgr->refresh_requested = true;
                mcode_cond_broadcast(&mgr->cond);
                mcode_mutex_unlock(&mgr->mu);
                if (!shutting_down) {
                    ios_set_status(mgr, ok, ok ? "Simulator booted."
                                               : ((out && out[0]) ? out : "Could not boot iOS Simulator."));
                }
            }
        } else if (op.kind == IOS_OP_SHUTDOWN && xcrun[0] && op.udid[0]) {
            const char *argv[] = { xcrun, "simctl", "shutdown", op.udid, NULL };
            ok = ios_run_proc_cancellable(mgr, false, argv, true, 30000, &rc, &out) && rc == 0;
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
        }

        free(out);
        ios_free_op(&op);

        mcode_mutex_lock(&mgr->mu);
        mgr->tool_busy = (mgr->op_count > 0);
        ios_wake_ui_locked(mgr);
        mcode_mutex_unlock(&mgr->mu);
    }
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

    ios_launch_detached_shutdown(xcrun, udids, udid_count, close_sim_app);
}

void mcode_ios_destroy(mcode_ios_mgr *mgr) {
    if (!mgr) return;
    mcode_ios_begin_shutdown(mgr);
    if (mgr->capture_started) mcode_thread_join(mgr->capture_thread);
    if (mgr->op_started) mcode_thread_join(mgr->op_thread);
    ios_disconnect_native(mgr);
    for (int i = 0; i < IOS_CMD_QUEUE_CAP; ++i) ios_free_op(&mgr->op_q[i]);
    free(mgr->frame_rgba);
    free(mgr->log_ring);
    mcode_str_free(&mgr->log_partial);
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

bool mcode_ios_shutdown_device(mcode_ios_mgr *mgr, const char *udid) {
    if (!mgr || !udid || !udid[0]) return false;
    ios_op op;
    memset(&op, 0, sizeof op);
    op.kind = IOS_OP_SHUTDOWN;
    snprintf(op.udid, sizeof op.udid, "%s", udid);
    if (!ios_enqueue_op(mgr, &op)) return false;
    mcode_mutex_lock(&mgr->mu);
    mgr->stopping = true;
    snprintf(mgr->stopping_udid, sizeof mgr->stopping_udid, "%s", udid);
    ios_wake_ui_locked(mgr);
    mcode_mutex_unlock(&mgr->mu);
    return true;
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
    out->log_enabled = mgr->log_enabled;
    out->log_paused = mgr->log_paused;
    out->log_running = (mgr->log_proc != NULL);
    out->log_count = mgr->log_count;
    out->log_gen = mgr->log_gen;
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
