#include "mcode_ui_internal.h"
#include "platform.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_WIN32)
#include <direct.h>
#include <windows.h>
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#else
#include <dirent.h>
#include <unistd.h>
#endif

enum {
    MCODE_IMAGE_MAX_BYTES = 64 * 1024 * 1024,
    MCODE_REMOTE_IMAGE_MAX_BYTES = 20 * 1024 * 1024,
    MCODE_REMOTE_SLOTS = 48,
    MCODE_REMOTE_MAX_WORKERS = 4,
};

typedef enum {
    RFETCH_EMPTY = 0,
    RFETCH_PENDING,
    RFETCH_FETCHING,
    RFETCH_DONE,
    RFETCH_FAILED,
} rfetch_state;

typedef struct {
    rfetch_state state;
    char url[MCODE_PATH_MAX];
    char cache_path[MCODE_PATH_MAX];
} rfetch_slot;

struct mcode_remote_image_loader {
    mcode_mutex mu;
    int refcount;
    int active_workers;
    int next_recycle;
    bool shutting_down;
    bool completed_flag;
    rfetch_slot slots[MCODE_REMOTE_SLOTS];
};

typedef struct {
    rfetch_state state;
    char key[MCODE_PATH_MAX + 128];
    mcode_remote_ws_ref ws;
    char remote_path[MCODE_PATH_MAX];
    char git_ref[16];
    char cache_path[MCODE_PATH_MAX];
    char req_id[32];
    int64_t remote_size, remote_mtime_sec, remote_mtime_nsec;
    bool has_remote_stat, has_cached_file;
    int next_chunk, chunk_count;
    size_t received_bytes;
    double state_mono;
} wimg_slot;

struct mcode_worker_image_loader {
    int next_recycle;
    bool completed_flag;
    wimg_slot slots[MCODE_REMOTE_SLOTS];
};

static const double MCODE_IMAGE_STAT_INTERVAL_SEC = 1.0;

static bool starts_with_icase(const char *s, const char *prefix) {
    while (*prefix) {
        if (!*s || tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
        ++s;
        ++prefix;
    }
    return true;
}

static bool path_exists_on_disk(const char *path) {
    if (!path || !path[0]) return false;
    struct stat st;
    return stat(path, &st) == 0;
}

static bool is_line_range_token(const char *s) {
    if (!s || !isdigit((unsigned char)s[0])) return false;
    bool saw_dash = false;
    for (const char *p = s; *p; ++p) {
        if (isdigit((unsigned char)*p)) continue;
        if (*p == '-' && !saw_dash && isdigit((unsigned char)p[1])) {
            saw_dash = true;
            continue;
        }
        return false;
    }
    return true;
}

static void strip_line_col_suffix(char *path) {
    if (!path || !path[0]) return;
    for (int pass = 0; pass < 2; ++pass) {
        const char *slash = strrchr(path, '/');
        const char *bslash = strrchr(path, '\\');
        const char *sep = (bslash && (!slash || bslash > slash)) ? bslash : slash;
        char *colon = strrchr(path, ':');
        if (!colon) break;
        if (sep && colon < sep) break;
        /* Preserve Windows drive letter prefix like "C:" */
        if (colon == path + 1 && isalpha((unsigned char)path[0])) break;
        if (!is_line_range_token(colon + 1)) break;
        *colon = '\0';
    }
}

static const char *path_basename(const char *path) {
    if (!path || !path[0]) return "";
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    const char *sep = (bslash && (!slash || bslash > slash)) ? bslash : slash;
    return (sep && sep[1]) ? sep + 1 : path;
}

bool mcode_image_is_http_url(const char *s) {
    if (!s) return false;
    while (*s == ' ' || *s == '\t') ++s;
    return starts_with_icase(s, "http://") || starts_with_icase(s, "https://");
}

static bool ext_is_icase(const char *ext, size_t n, const char *lit) {
    return strlen(lit) == n && starts_with_icase(ext, lit);
}

static bool extract_path_ext(const char *path, const char **out_ext, size_t *out_len) {
    if (!path || !path[0]) return false;
    size_t len = 0;
    while (path[len] && path[len] != '?' && path[len] != '#') ++len;
    while (len > 0 && isspace((unsigned char)path[len - 1])) --len;
    if (len < 3) return false;

    const char *dot = NULL;
    for (size_t i = len; i > 0; --i) {
        char ch = path[i - 1];
        if (ch == '/' || ch == '\\') break;
        if (ch == '.') {
            dot = path + (i - 1);
            break;
        }
    }
    if (!dot || dot == path || dot[-1] == '/' || dot[-1] == '\\') return false;
    const char *ext = dot + 1;
    size_t ext_len = (size_t)((path + len) - ext);
    if (ext_len == 0) return false;
    *out_ext = ext;
    *out_len = ext_len;
    return true;
}

bool mcode_image_has_supported_ext(const char *path) {
    const char *ext = NULL;
    size_t ext_len = 0;
    if (!extract_path_ext(path, &ext, &ext_len)) return false;
    return ext_is_icase(ext, ext_len, "png") || ext_is_icase(ext, ext_len, "jpg") ||
           ext_is_icase(ext, ext_len, "jpeg") || ext_is_icase(ext, ext_len, "webp") ||
           ext_is_icase(ext, ext_len, "gif") || ext_is_icase(ext, ext_len, "bmp") ||
           ext_is_icase(ext, ext_len, "tif") || ext_is_icase(ext, ext_len, "tiff") ||
           ext_is_icase(ext, ext_len, "heic") || ext_is_icase(ext, ext_len, "heif") ||
           ext_is_icase(ext, ext_len, "avif") || ext_is_icase(ext, ext_len, "ico");
}

bool mcode_media_has_external_ext(const char *path) {
    const char *ext = NULL;
    size_t ext_len = 0;
    if (!extract_path_ext(path, &ext, &ext_len)) return false;
    /* Deliberately exclude .ts/.mts (TypeScript) even though MPEG-TS reuses them. */
    static const char *const k_exts[] = {
        "mp4", "m4v", "mov", "mkv", "webm", "avi", "wmv", "flv", "ogv", "mpeg", "mpg", "3gp",
        "mp3", "wav", "m4a", "aac", "flac", "ogg", "opus", "aiff", "aif", "wma",
        "pdf",
    };
    for (size_t i = 0; i < sizeof(k_exts) / sizeof(k_exts[0]); ++i) {
        if (ext_is_icase(ext, ext_len, k_exts[i])) return true;
    }
    return false;
}

bool mcode_ui_resolve_local_path(const char *raw_link, const char *workdir,
                                 bool strip_line_suffix,
                                 char *out_path, size_t out_cap) {
    if (out_path && out_cap > 0) out_path[0] = '\0';
    if (!raw_link || !out_path || out_cap == 0) return false;

    char path[MCODE_PATH_MAX] = "";
    if (!mcode_image_parse_path_candidate(raw_link, path, sizeof path)) return false;

    /* Expand leading ~/ or resolve relative paths against workdir before stripping suffixes. */
    size_t suffix_base = 0;
    if (path[0] == '~' && (path[1] == '/' || path[1] == '\\' || path[1] == '\0')) {
        const char *home = getenv("HOME");
#ifdef _WIN32
        if (!home || !home[0]) home = getenv("USERPROFILE");
#endif
        if (home && home[0]) {
            snprintf(out_path, out_cap, "%s%s", home, path + 1);
            suffix_base = strlen(home);
        } else {
            snprintf(out_path, out_cap, "%s", path);
        }
    } else {
        bool is_abs = (path[0] == '/' || path[0] == '\\' ||
                       (isalpha((unsigned char)path[0]) && path[1] == ':' &&
                        (path[2] == '/' || path[2] == '\\')));
        if (!is_abs && workdir && workdir[0]) {
            size_t wlen = strlen(workdir);
            while (wlen > 1 && (workdir[wlen - 1] == '/' || workdir[wlen - 1] == '\\')) {
                --wlen;
            }
            const char *rel = path;
            if (rel[0] == '.' && (rel[1] == '/' || rel[1] == '\\')) rel += 2;
            snprintf(out_path, out_cap, "%.*s/%s", (int)wlen, workdir, rel);
            suffix_base = wlen + 1;
        } else {
            snprintf(out_path, out_cap, "%s", path);
        }
    }

    size_t out_len = strlen(out_path);
    if (suffix_base > out_len) suffix_base = out_len;

    /* Strip #fragment, ?query, and optionally :line[:col] when literal path does not exist. */
    if (!path_exists_on_disk(out_path)) {
        char *hash = strchr(out_path + suffix_base, '#');
        if (hash) *hash = '\0';
        if (!path_exists_on_disk(out_path)) {
            char *q = strchr(out_path + suffix_base, '?');
            if (q) *q = '\0';
        }
        if (strip_line_suffix && !path_exists_on_disk(out_path)) {
            strip_line_col_suffix(out_path);
        }
    }

    return path_exists_on_disk(out_path);
}

static bool stat_image_file(const char *path, int64_t *out_size,
                            int64_t *out_msec, int64_t *out_mnsec) {
    if (out_size) *out_size = 0;
    if (out_msec) *out_msec = 0;
    if (out_mnsec) *out_mnsec = 0;
    if (!path || !path[0]) return false;

    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (!S_ISREG(st.st_mode)) return false;
    if (st.st_size <= 0 || st.st_size > MCODE_IMAGE_MAX_BYTES) return false;

    if (out_size) *out_size = (int64_t)st.st_size;
#if defined(__APPLE__)
    if (out_msec) *out_msec = (int64_t)st.st_mtimespec.tv_sec;
    if (out_mnsec) *out_mnsec = (int64_t)st.st_mtimespec.tv_nsec;
#elif defined(_WIN32)
    if (out_msec) *out_msec = (int64_t)st.st_mtime;
    if (out_mnsec) *out_mnsec = 0;
#else
    if (out_msec) *out_msec = (int64_t)st.st_mtim.tv_sec;
    if (out_mnsec) *out_mnsec = (int64_t)st.st_mtim.tv_nsec;
#endif
    return true;
}

static void cache_retire_texture(mcode_image_cache *cache, cui_ctx *ui, cui_texture tex) {
    if (!tex) return;
    if (!cache) {
        if (ui) cui_image_destroy(ui, tex);
        return;
    }
    if (cache->retired_count >= cache->retired_cap) {
        int ncap = cache->retired_cap > 0 ? cache->retired_cap * 2 : 16;
        cui_texture *grown = realloc(cache->retired_tex, (size_t)ncap * sizeof *grown);
        if (!grown) {
            if (ui) cui_image_destroy(ui, tex);
            return;
        }
        cache->retired_tex = grown;
        cache->retired_cap = ncap;
    }
    cache->retired_tex[cache->retired_count++] = tex;
}

void mcode_ui_images_begin_frame(mcode_app *app, cui_ctx *ui) {
    if (!app || !ui) return;
    mcode_image_cache *cache = &app->image_cache;
    uint64_t frame = cui_frame_count(ui);
    if (cache->retired_count == 0) {
        cache->retired_flushed_frame = frame;
        return;
    }
    if (frame == cache->retired_flushed_frame) return;
    for (int i = 0; i < cache->retired_count; ++i) {
        cui_image_destroy(ui, cache->retired_tex[i]);
    }
    cache->retired_count = 0;
    cache->retired_flushed_frame = frame;
}

/* Bounds-check PNG/JPEG dimensions before falling back to stb_image via
 * cui_image_load(), which otherwise decodes arbitrary decompression bombs. */
static bool probe_png_jpeg_dims_safe(const char *path) {
    enum { MAX_DIM = 8192, MAX_PIXELS = 33554432 }; /* 32 MP cap (~128 MB RGBA) */
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    unsigned char hdr[24];
    size_t n = fread(hdr, 1, sizeof hdr, fp);
    if (n >= 24 && memcmp(hdr, "\x89PNG\r\n\x1a\n", 8) == 0 &&
        memcmp(hdr + 12, "IHDR", 4) == 0) {
        uint32_t w = ((uint32_t)hdr[16] << 24) | ((uint32_t)hdr[17] << 16) |
                     ((uint32_t)hdr[18] << 8) | (uint32_t)hdr[19];
        uint32_t h = ((uint32_t)hdr[20] << 24) | ((uint32_t)hdr[21] << 16) |
                     ((uint32_t)hdr[22] << 8) | (uint32_t)hdr[23];
        fclose(fp);
        return w > 0 && h > 0 && w <= MAX_DIM && h <= MAX_DIM &&
               (uint64_t)w * (uint64_t)h <= MAX_PIXELS;
    }
    if (n >= 2 && hdr[0] == 0xFF && hdr[1] == 0xD8) {
        if (fseek(fp, 2, SEEK_SET) != 0) { fclose(fp); return false; }
        for (int iter = 0; iter < 512; ++iter) {
            int b = fgetc(fp);
            while (b != EOF && b != 0xFF) b = fgetc(fp);
            while (b == 0xFF) b = fgetc(fp);
            if (b == EOF || b == 0xD9 || b == 0xDA) break;
            if (b == 0x01 || (b >= 0xD0 && b <= 0xD7)) continue;
            int hi = fgetc(fp), lo = fgetc(fp);
            if (hi == EOF || lo == EOF) break;
            int seg_len = (hi << 8) | lo;
            if (seg_len < 2) break;
            bool is_sof = ((b >= 0xC0 && b <= 0xC3) || (b >= 0xC5 && b <= 0xC7) ||
                           (b >= 0xC9 && b <= 0xCB) || (b >= 0xCD && b <= 0xCF));
            if (is_sof) {
                unsigned char sof[5];
                if (seg_len < 7 || fread(sof, 1, 5, fp) != 5) break;
                uint32_t h = ((uint32_t)sof[1] << 8) | (uint32_t)sof[2];
                uint32_t w = ((uint32_t)sof[3] << 8) | (uint32_t)sof[4];
                fclose(fp);
                return w > 0 && h > 0 && w <= MAX_DIM && h <= MAX_DIM &&
                       (uint64_t)w * (uint64_t)h <= MAX_PIXELS;
            }
            if (fseek(fp, seg_len - 2, SEEK_CUR) != 0) break;
        }
    }
    fclose(fp);
    return false;
}

static void cache_entry_load(mcode_image_cache *cache, mcode_image_cache_entry *e, cui_ctx *ui,
                             const char *abs_path, int64_t fsz, int64_t msec, int64_t mnsec,
                             double now) {
    if (e->tex) {
        cache_retire_texture(cache, ui, e->tex);
        e->tex = 0;
    }
    e->width = 0;
    e->height = 0;
    e->file_size = fsz;
    e->mtime_sec = msec;
    e->mtime_nsec = mnsec;
    e->checked_mono = now;

    int w = 0, h = 0;
    unsigned char *rgba = NULL;
    cui_texture tex = 0;
    if (app_image_decode_file_rgba(abs_path, 4096, &rgba, &w, &h)) {
        tex = cui_image_create(ui, w, h, rgba);
        free(rgba);
    } else if (probe_png_jpeg_dims_safe(abs_path)) {
        tex = cui_image_load(ui, abs_path, &w, &h);
    }
    if (tex && w > 0 && h > 0) {
        e->tex = tex;
        e->width = w;
        e->height = h;
        e->failed = false;
    } else {
        if (tex) cui_image_destroy(ui, tex);
        e->failed = true;
    }
}

static void rloader_release(mcode_remote_image_loader *L) {
    if (!L) return;
    mcode_mutex_lock(&L->mu);
    bool drop = (--L->refcount <= 0);
    mcode_mutex_unlock(&L->mu);
    if (drop) {
        mcode_mutex_destroy(&L->mu);
        free(L);
    }
}

static bool rloader_should_abort(void *user) {
    mcode_remote_image_loader *L = (mcode_remote_image_loader *)user;
    mcode_mutex_lock(&L->mu);
    bool stop = L->shutting_down;
    mcode_mutex_unlock(&L->mu);
    return stop;
}

static void *rloader_worker(void *arg) {
    mcode_remote_image_loader *L = (mcode_remote_image_loader *)arg;
    for (;;) {
        int idx = -1;
        char url[MCODE_PATH_MAX] = "", dst[MCODE_PATH_MAX] = "";
        mcode_mutex_lock(&L->mu);
        if (!L->shutting_down) {
            for (int i = 0; i < MCODE_REMOTE_SLOTS; ++i) {
                if (L->slots[i].state == RFETCH_PENDING) {
                    idx = i;
                    L->slots[i].state = RFETCH_FETCHING;
                    snprintf(url, sizeof url, "%s", L->slots[i].url);
                    snprintf(dst, sizeof dst, "%s", L->slots[i].cache_path);
                    break;
                }
            }
        }
        if (idx < 0) {
            if (L->active_workers > 0) L->active_workers--;
            mcode_mutex_unlock(&L->mu);
            break;
        }
        mcode_mutex_unlock(&L->mu);

        char tmp[MCODE_PATH_MAX + 32];
        snprintf(tmp, sizeof tmp, "%s.tmp.%d", dst, idx);
        bool ok = app_http_download_file(url, tmp, MCODE_REMOTE_IMAGE_MAX_BYTES,
                                         rloader_should_abort, L);
        if (ok) {
#ifdef _WIN32
            ok = MoveFileExA(tmp, dst, MOVEFILE_REPLACE_EXISTING) != 0;
#else
            ok = (rename(tmp, dst) == 0);
#endif
            if (!ok) (void)remove(tmp);
        }

        mcode_mutex_lock(&L->mu);
        L->slots[idx].state = ok ? RFETCH_DONE : RFETCH_FAILED;
        L->completed_flag = true;
        mcode_mutex_unlock(&L->mu);
    }
    rloader_release(L);
    return NULL;
}

typedef struct {
    char path[MCODE_PATH_MAX];
    int64_t size;
    int64_t mtime;
} cache_prune_item;

static int cmp_prune_oldest(const void *va, const void *vb) {
    const cache_prune_item *a = (const cache_prune_item *)va;
    const cache_prune_item *b = (const cache_prune_item *)vb;
    if (a->mtime != b->mtime) return (a->mtime < b->mtime) ? -1 : 1;
    return strcmp(a->path, b->path);
}

int mcode_images_prune_dir(const char *dir, size_t max_bytes, int64_t max_age_sec) {
    if (!dir || !dir[0]) return 0;
    int cap = 64, count = 0;
    cache_prune_item *items = calloc((size_t)cap, sizeof *items);
    if (!items) return 0;

    int removed = 0;
    int64_t now_epoch = mcode_now_epoch();
    size_t total_bytes = 0;

#ifdef _WIN32
    char pattern[MCODE_PATH_MAX + 8];
    snprintf(pattern, sizeof pattern, "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.cFileName[0] == '.' || (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            const char *name = fd.cFileName;
#else
    struct stat dir_st;
    if (lstat(dir, &dir_st) != 0 || !S_ISDIR(dir_st.st_mode)) {
        free(items);
        return 0;
    }
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            const char *name = ent->d_name;
#endif
            char full[MCODE_PATH_MAX];
            int n = snprintf(full, sizeof full, "%s/%s", dir, name);
            if (n <= 0 || (size_t)n >= sizeof full) continue;
            struct stat st;
#ifdef _WIN32
            if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
#else
            if (lstat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
#endif
            int64_t mt = (int64_t)st.st_mtime;
            if (max_age_sec > 0 && now_epoch > mt && (now_epoch - mt) > max_age_sec) {
                if (remove(full) == 0) ++removed;
                continue;
            }
            if (count >= cap) {
                int ncap = cap * 2;
                cache_prune_item *grown = realloc(items, (size_t)ncap * sizeof *grown);
                if (!grown) break;
                items = grown;
                cap = ncap;
            }
            snprintf(items[count].path, sizeof items[count].path, "%s", full);
            items[count].size = (int64_t)st.st_size;
            items[count].mtime = mt;
            if (st.st_size > 0) total_bytes += (size_t)st.st_size;
            ++count;
#ifdef _WIN32
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
        }
        closedir(d);
    }
#endif

    if (max_bytes > 0 && total_bytes > max_bytes && count > 0) {
        qsort(items, (size_t)count, sizeof items[0], cmp_prune_oldest);
        for (int i = 0; i < count && total_bytes > max_bytes; ++i) {
            if (remove(items[i].path) == 0) {
                ++removed;
                size_t sz = items[i].size > 0 ? (size_t)items[i].size : 0;
                total_bytes = (sz >= total_bytes) ? 0 : (total_bytes - sz);
            }
        }
    }
    free(items);
    return removed;
}

static void resolve_cache_subdir(mcode_app *app, const char *subdir, char *out, size_t cap) {
    char base[MCODE_PATH_MAX] = "";
    const char *sp = (app && app->chrome) ? app->chrome->cli.settings_path : NULL;
    if (app_settings_dir(base, sizeof base, sp, true) && base[0]) {
        snprintf(out, cap, "%s/%s", base, subdir);
    } else {
#ifdef _WIN32
        const char *tmp = getenv("TEMP");
        if (!tmp || !tmp[0]) tmp = getenv("TMP");
        snprintf(out, cap, "%s/mcode-%s", (tmp && tmp[0]) ? tmp : ".", subdir);
#else
        const char *tmp = getenv("TMPDIR");
        snprintf(out, cap, "%s/mcode-%lu-%s",
                 (tmp && tmp[0]) ? tmp : "/tmp", (unsigned long)getuid(), subdir);
#endif
    }
#ifdef _WIN32
    (void)_mkdir(out);
#else
    struct stat st;
    if (lstat(out, &st) == 0) {
        if (!S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
            out[0] = '\0';
            return;
        }
    } else {
        (void)mkdir(out, 0700);
    }
#endif
}

void mcode_ui_images_prune_cache(mcode_app *app) {
    if (!app) return;
    char dir[MCODE_PATH_MAX] = "";
    resolve_cache_subdir(app, "remote_images", dir, sizeof dir);
    /* Cap remote image cache at 100 MiB and 30 days */
    if (dir[0]) (void)mcode_images_prune_dir(dir, 100u * 1024u * 1024u, 30LL * 24LL * 3600LL);
    char pasted_dir[MCODE_PATH_MAX] = "";
    resolve_cache_subdir(app, "pasted_images", pasted_dir, sizeof pasted_dir);
    if (pasted_dir[0]) (void)mcode_images_prune_dir(pasted_dir, 100u * 1024u * 1024u, 90LL * 24LL * 3600LL);
    /* Also prune extracted before/after image diff cache (50 MiB, 7 days). */
    char diff_dir[MCODE_PATH_MAX] = "";
    if (app->state_path[0]) {
        char base[MCODE_PATH_MAX];
        snprintf(base, sizeof base, "%s", app->state_path);
        char *sl = strrchr(base, '/');
#ifdef _WIN32
        char *bs = strrchr(base, '\\');
        if (bs && (!sl || bs > sl)) sl = bs;
#endif
        if (sl) { *sl = '\0'; snprintf(diff_dir, sizeof diff_dir, "%s/cache/diff-img", base); }
    }
    if (diff_dir[0]) (void)mcode_images_prune_dir(diff_dir, 50u * 1024u * 1024u, 7LL * 24LL * 3600LL);
}

bool mcode_ui_paste_clipboard_image(mcode_app *app, char *out_path, size_t out_cap) {
    if (out_path && out_cap > 0) out_path[0] = '\0';
    if (!app || !out_path || out_cap == 0) return false;
    char dir[MCODE_PATH_MAX] = "";
    resolve_cache_subdir(app, "pasted_images", dir, sizeof dir);
    char id[MCODE_ID_MAX];
    mcode_gen_id(id, sizeof id, "paste");
    char dst[MCODE_PATH_MAX];
    int n = snprintf(dst, sizeof dst, "%s/%s.png", dir, id);
    if (n <= 0 || (size_t)n >= sizeof dst) return false;
    if (!app_clipboard_save_image(dst)) return false;
    snprintf(out_path, out_cap, "%s", dst);
    return true;
}

static void remote_cache_path(mcode_app *app, const char *url, char *out, size_t cap) {
    if (!app->image_cache.remote_cache_dir[0]) {
        resolve_cache_subdir(app, "remote_images",
                             app->image_cache.remote_cache_dir,
                             sizeof app->image_cache.remote_cache_dir);
    }
    uint64_t h1 = 14695981039346656037ULL, h2 = 1099511628211ULL ^ 0x9e3779b97f4a7c15ULL;
    for (const unsigned char *p = (const unsigned char *)url; *p; ++p) {
        h1 = (h1 ^ *p) * 1099511628211ULL;
        h2 = (h2 ^ (*p + (h1 >> 32))) * 0xbf58476d1ce4e5b9ULL;
    }
    snprintf(out, cap, "%s/%016llx%016llx.imgcache",
             app->image_cache.remote_cache_dir, (unsigned long long)h1, (unsigned long long)h2);
}

bool mcode_ui_resolve_remote_image(mcode_app *app, const char *url,
                                   char *out_path, size_t out_cap, bool *out_loading) {
    if (out_path && out_cap > 0) out_path[0] = '\0';
    if (out_loading) *out_loading = false;
    if (!app || !url) return false;
    while (*url == ' ' || *url == '\t') ++url;
    if (!mcode_image_is_http_url(url) || strlen(url) >= MCODE_PATH_MAX) return false;

    char cpath[MCODE_PATH_MAX] = "";
    remote_cache_path(app, url, cpath, sizeof cpath);
    if (!cpath[0]) return false;
    if (path_exists_on_disk(cpath)) {
        if (out_path && out_cap > 0) snprintf(out_path, out_cap, "%s", cpath);
        return true;
    }

    mcode_remote_image_loader *L = app->image_cache.remote_loader;
    if (!L) {
        L = calloc(1, sizeof *L);
        if (!L) return false;
        mcode_mutex_init(&L->mu);
        L->refcount = 1;
        app->image_cache.remote_loader = L;
    }

    bool ready = false, loading = false;
    mcode_mutex_lock(&L->mu);
    int found = -1, empty = -1, reusable = -1;
    for (int i = 0; i < MCODE_REMOTE_SLOTS; ++i) {
        int idx = (L->next_recycle + i) % MCODE_REMOTE_SLOTS;
        if (L->slots[idx].state == RFETCH_EMPTY) {
            if (empty < 0) empty = idx;
        } else if (strcmp(L->slots[idx].url, url) == 0) {
            found = idx;
            break;
        } else if ((L->slots[idx].state == RFETCH_DONE || L->slots[idx].state == RFETCH_FAILED) &&
                   reusable < 0) {
            reusable = idx;
        }
    }
    if (empty < 0) empty = reusable;
    int enqueue_idx = -1;
    if (found >= 0) {
        rfetch_state st = L->slots[found].state;
        if (st == RFETCH_DONE) {
            if (path_exists_on_disk(cpath)) ready = true;
            else if (!L->shutting_down) enqueue_idx = found;
        } else if (st == RFETCH_PENDING || st == RFETCH_FETCHING) {
            loading = true;
        }
    } else if (!L->shutting_down && empty >= 0) {
        enqueue_idx = empty;
        L->next_recycle = (empty + 1) % MCODE_REMOTE_SLOTS;
    }
    if (enqueue_idx >= 0) {
        rfetch_slot *s = &L->slots[enqueue_idx];
        s->state = RFETCH_PENDING;
        snprintf(s->url, sizeof s->url, "%s", url);
        snprintf(s->cache_path, sizeof s->cache_path, "%s", cpath);
        loading = true;
        if (L->active_workers < MCODE_REMOTE_MAX_WORKERS) {
            L->refcount++;
            L->active_workers++;
            if (!mcode_thread_create(NULL, rloader_worker, L)) {
                L->active_workers--;
                L->refcount--;
                if (L->active_workers == 0) {
                    s->state = RFETCH_FAILED;
                    loading = false;
                }
            }
        }
    }
    mcode_mutex_unlock(&L->mu);

    if (ready && out_path && out_cap > 0) snprintf(out_path, out_cap, "%s", cpath);
    if (out_loading) *out_loading = loading;
    return ready;
}

static bool worker_image_ready(const mcode_app *app, const char *worker_id) {
    const mcode_remote_worker *w = (app && app->remote && worker_id && worker_id[0])
        ? mcode_remote_find_worker(app->remote, worker_id) : NULL;
    return w && w->online && w->state_synced && w->supports_image_rpc;
}

static const char *safe_image_ext(const char *path) {
    if (!path || !path[0]) return ".imgcache";
    size_t len = 0;
    while (path[len] && path[len] != '?' && path[len] != '#') ++len;
    while (len > 0 && isspace((unsigned char)path[len - 1])) --len;
    const char *dot = NULL;
    for (size_t i = len; i > 0; --i) {
        if (path[i - 1] == '/' || path[i - 1] == '\\') break;
        if (path[i - 1] == '.') { dot = path + i - 1; break; }
    }
    if (!dot) return ".imgcache";
    static const char *const k_ext[] = {
        ".png",".jpg",".jpeg",".webp",".gif",".bmp",".tif",".tiff",".heic",".heif",".avif",".ico"
    };
    size_t elen = (size_t)((path + len) - (dot + 1));
    for (size_t i = 0; i < sizeof k_ext / sizeof k_ext[0]; ++i) {
        if (ext_is_icase(dot + 1, elen, k_ext[i] + 1)) return k_ext[i];
    }
    return ".imgcache";
}

static bool worker_image_key(const mcode_remote_ws_ref *ws, const char *parsed,
                             const char *git_ref, char *out, size_t cap) {
    bool has_ref = (git_ref && git_ref[0] != '\0');
    bool is_abs = (parsed[0] == '/' || parsed[0] == '\\' ||
                   (parsed[0] == '~' && (parsed[1] == '/' || parsed[1] == '\\' || !parsed[1])) ||
                   (isalpha((unsigned char)parsed[0]) && parsed[1] == ':' &&
                    (parsed[2] == '/' || parsed[2] == '\\')));
    int n = (has_ref || !is_abs)
        ? snprintf(out, cap, "w:%s|%s|%s|%s|%s",
                   ws->worker_id, ws->project_id, ws->thread_id, has_ref ? git_ref : "", parsed)
        : snprintf(out, cap, "w:%s||||%s", ws->worker_id, parsed);
    return n > 0 && (size_t)n < cap;
}

static void worker_invalidate_tex(mcode_app *app, const char *abs_path) {
    if (!app || !abs_path || !app->image_cache.entries) return;
    for (int i = 0; i < app->image_cache.entry_cap; ++i) {
        mcode_image_cache_entry *e = &app->image_cache.entries[i];
        if (e->occupied && strcmp(e->path, abs_path) == 0) {
            e->checked_mono = 0.0;
            e->last_used_frame = 0;
            e->file_size = -1;
            break;
        }
    }
}

static void worker_send_slot(mcode_app *app, wimg_slot *s, double now) {
    bool cond = s->has_cached_file && s->has_remote_stat && !s->git_ref[0];
    if (mcode_remote_fs_read_image(app->remote, &s->ws, s->remote_path,
                                   s->git_ref[0] ? s->git_ref : NULL,
                                   cond, s->remote_size, s->remote_mtime_sec, s->remote_mtime_nsec,
                                   s->req_id, sizeof s->req_id)) {
        s->state = RFETCH_FETCHING;
        s->next_chunk = 0;
        s->chunk_count = 0;
        s->received_bytes = 0;
    } else {
        s->state = s->has_cached_file ? RFETCH_DONE : RFETCH_FAILED;
        s->req_id[0] = '\0';
    }
    s->state_mono = now;
}

bool mcode_ui_resolve_worker_image(mcode_app *app, const mcode_remote_ws_ref *ws,
                                   const char *raw_path, const char *git_ref,
                                   char *out_path, size_t out_cap, bool *out_loading) {
    if (out_path && out_cap > 0) out_path[0] = '\0';
    if (out_loading) *out_loading = false;
    if (!app || !ws || !ws->worker_id[0] || !raw_path || !raw_path[0]) return false;

    char parsed[MCODE_PATH_MAX] = "";
    if (!mcode_image_parse_path_candidate(raw_path, parsed, sizeof parsed)) return false;

    char key[MCODE_PATH_MAX + 128];
    if (!worker_image_key(ws, parsed, git_ref, key, sizeof key)) return false;

    char cpath[MCODE_PATH_MAX] = "";
    remote_cache_path(app, key, cpath, sizeof cpath);
    if (!cpath[0]) return false;
    /* Swap ".imgcache" for safe image extension so Open Externally uses the OS image viewer. */
    char *dot = strrchr(cpath, '.');
    if (dot) snprintf(dot, sizeof cpath - (size_t)(dot - cpath), "%s", safe_image_ext(parsed));

    bool has_ref = (git_ref && git_ref[0] != '\0');
    bool ready = worker_image_ready(app, ws->worker_id);
    double now = mcode_now_mono();

    mcode_worker_image_loader *W = app->image_cache.worker_loader;
    if (!W) {
        W = calloc(1, sizeof *W);
        if (!W) return false;
        app->image_cache.worker_loader = W;
    }

    int found = -1, empty = -1, reusable = -1;
    for (int i = 0; i < MCODE_REMOTE_SLOTS; ++i) {
        int idx = (W->next_recycle + i) % MCODE_REMOTE_SLOTS;
        wimg_slot *s = &W->slots[idx];
        if (s->state == RFETCH_EMPTY) { if (empty < 0) empty = idx; }
        else if (strcmp(s->key, key) == 0) { found = idx; break; }
        else if (s->state != RFETCH_FETCHING && reusable < 0) { reusable = idx; }
    }

    if (found >= 0) {
        wimg_slot *s = &W->slots[found];
        if (s->has_cached_file && !path_exists_on_disk(s->cache_path)) {
            s->has_cached_file = false;
            s->has_remote_stat = false;
        }
        if (s->state != RFETCH_FETCHING && ready) {
            bool revalidate = (!s->has_cached_file && s->state == RFETCH_DONE) ||
                              (s->state == RFETCH_DONE && !has_ref && now - s->state_mono >= 15.0) ||
                              (s->state == RFETCH_FAILED && now - s->state_mono >= 8.0);
            if (revalidate) { s->ws = *ws; worker_send_slot(app, s, now); }
        }
        if (s->has_cached_file) {
            if (out_path && out_cap > 0) snprintf(out_path, out_cap, "%s", s->cache_path);
            return true;
        }
        if (out_loading) *out_loading = (s->state == RFETCH_FETCHING);
        return false;
    }

    bool disk_hit = !has_ref && path_exists_on_disk(cpath);
    if (!disk_hit && !ready) return false;
    int slot = (empty >= 0) ? empty : reusable;
    if (slot < 0) {
        if (disk_hit && out_path && out_cap > 0) snprintf(out_path, out_cap, "%s", cpath);
        return disk_hit;
    }

    wimg_slot *s = &W->slots[slot];
    memset(s, 0, sizeof *s);
    W->next_recycle = (slot + 1) % MCODE_REMOTE_SLOTS;
    snprintf(s->key, sizeof s->key, "%s", key);
    s->ws = *ws;
    snprintf(s->remote_path, sizeof s->remote_path, "%s", parsed);
    if (has_ref) snprintf(s->git_ref, sizeof s->git_ref, "%s", git_ref);
    snprintf(s->cache_path, sizeof s->cache_path, "%s", cpath);
    s->has_cached_file = disk_hit;
    s->state = RFETCH_DONE;
    s->state_mono = now;
    if (ready) worker_send_slot(app, s, now);

    if (s->has_cached_file) {
        if (out_path && out_cap > 0) snprintf(out_path, out_cap, "%s", s->cache_path);
        return true;
    }
    if (out_loading) *out_loading = (s->state == RFETCH_FETCHING);
    return false;
}

bool mcode_ui_resolve_thread_image(mcode_app *app, cui_ctx *ui, const mcode_thread *thread,
                                   const char *raw, bool require_ext,
                                   char *out_path, size_t out_cap, bool *out_loading,
                                   char *out_label, size_t label_cap) {
    if (out_path && out_cap > 0) out_path[0] = '\0';
    if (out_loading) *out_loading = false;
    if (!app || !ui || !raw || !raw[0]) return false;

    bool loading = false;
    bool ready = false;
    if (mcode_image_is_http_url(raw)) {
        if (!require_ext || mcode_image_has_supported_ext(raw)) {
            ready = mcode_ui_resolve_remote_image(app, raw, out_path, out_cap, &loading);
        }
    } else if (thread && mcode_thread_is_remote(thread)) {
        char parsed[MCODE_PATH_MAX] = "";
        if (mcode_image_parse_path_candidate(raw, parsed, sizeof parsed) &&
            (!require_ext || mcode_image_has_supported_ext(parsed))) {
            mcode_remote_ws_ref ws;
            memset(&ws, 0, sizeof ws);
            snprintf(ws.worker_id, sizeof ws.worker_id, "%s", thread->remote_worker_id);
            const mcode_project *rp = mcode_store_find_project(&app->store, thread->project_id);
            if (rp && rp->remote_project_id[0]) {
                snprintf(ws.project_id, sizeof ws.project_id, "%s", rp->remote_project_id);
            }
            if (!thread->is_draft && thread->remote_thread_id[0]) {
                snprintf(ws.thread_id, sizeof ws.thread_id, "%s", thread->remote_thread_id);
            }
            ready = mcode_ui_resolve_worker_image(app, &ws, parsed, NULL, out_path, out_cap, &loading);
            if ((ready || loading) && out_label && label_cap > 0 && !out_label[0]) {
                snprintf(out_label, label_cap, "%s", mcode_image_display_label(parsed, NULL));
            }
        }
    } else if (!require_ext || mcode_image_has_supported_ext(raw)) {
        const char *wd = (thread && thread->workdir[0]) ? thread->workdir : NULL;
        ready = mcode_ui_resolve_local_path(raw, wd, false, out_path, out_cap);
    }

    if (loading) {
        cui_request_wakeup(ui, 0.05f);
        if (out_loading) *out_loading = true;
        return false;
    }
    return ready && mcode_ui_image_get(app, ui, out_path) != NULL;
}

void mcode_ui_worker_image_handle_event(mcode_app *app, const mcode_remote_ws_event *ev) {
    mcode_worker_image_loader *W = app ? app->image_cache.worker_loader : NULL;
    if (!W || !ev || ev->kind != MCODE_REM_WS_IMAGE_READ || !ev->req_id[0]) return;
    wimg_slot *s = NULL;
    for (int i = 0; i < MCODE_REMOTE_SLOTS; ++i) {
        if (W->slots[i].state == RFETCH_FETCHING && strcmp(W->slots[i].req_id, ev->req_id) == 0) {
            s = &W->slots[i];
            break;
        }
    }
    if (!s) return;

    char tmp[MCODE_PATH_MAX + 16];
    snprintf(tmp, sizeof tmp, "%s.tmp", s->cache_path);
    double now = mcode_now_mono();

    if (!ev->ok) {
        (void)remove(tmp);
        if (s->has_cached_file && !s->git_ref[0]) {
            (void)remove(s->cache_path);
            s->has_cached_file = false;
            s->has_remote_stat = false;
            worker_invalidate_tex(app, s->cache_path);
        }
        s->state = RFETCH_FAILED;
        s->req_id[0] = '\0';
        s->state_mono = now;
        W->completed_flag = true;
        return;
    }
    if (ev->not_modified) {
        s->state = RFETCH_DONE;
        s->req_id[0] = '\0';
        s->state_mono = now;
        s->remote_size = ev->file_size;
        s->remote_mtime_sec = ev->mtime_sec;
        s->remote_mtime_nsec = ev->mtime_nsec;
        s->has_remote_stat = (ev->mtime_sec != 0 || ev->mtime_nsec != 0);
        return;
    }
    if (ev->chunk_count < 1 || ev->chunk_count > 32 || ev->chunk_index != s->next_chunk ||
        (ev->chunk_index > 0 && ev->chunk_count != s->chunk_count) ||
        ev->text_len > (size_t)MCODE_REMOTE_IMAGE_MAX_BYTES ||
        s->received_bytes + ev->text_len > (size_t)MCODE_REMOTE_IMAGE_MAX_BYTES) {
        goto fail;
    }
    if (ev->chunk_index == 0) s->chunk_count = ev->chunk_count;
    FILE *fp = fopen(tmp, ev->chunk_index == 0 ? "wb" : "ab");
    bool ok = fp != NULL &&
              (ev->text_len == 0 || (ev->text && fwrite(ev->text, 1, ev->text_len, fp) == ev->text_len));
    if (fp && fclose(fp) != 0) ok = false;
    if (!ok) goto fail;

    s->received_bytes += ev->text_len;
    s->state_mono = now;
    if (++s->next_chunk < s->chunk_count) return;

#ifdef _WIN32
    ok = MoveFileExA(tmp, s->cache_path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    ok = (rename(tmp, s->cache_path) == 0);
#endif
    if (!ok) goto fail;
    s->has_cached_file = true;
    s->state = RFETCH_DONE;
    s->req_id[0] = '\0';
    s->remote_size = ev->file_size;
    s->remote_mtime_sec = ev->mtime_sec;
    s->remote_mtime_nsec = ev->mtime_nsec;
    s->has_remote_stat = (ev->mtime_sec != 0 || ev->mtime_nsec != 0);
    worker_invalidate_tex(app, s->cache_path);
    W->completed_flag = true;
    return;

fail:
    (void)remove(tmp);
    s->state = s->has_cached_file ? RFETCH_DONE : RFETCH_FAILED;
    s->req_id[0] = '\0';
    s->state_mono = now;
    W->completed_flag = true;
}

bool mcode_ui_worker_image_handle_error(mcode_app *app, const char *req_id) {
    mcode_worker_image_loader *W = app ? app->image_cache.worker_loader : NULL;
    if (!W || !req_id || !req_id[0]) return false;
    for (int i = 0; i < MCODE_REMOTE_SLOTS; ++i) {
        wimg_slot *s = &W->slots[i];
        if (s->state == RFETCH_FETCHING && strcmp(s->req_id, req_id) == 0) {
            char tmp[MCODE_PATH_MAX + 16];
            snprintf(tmp, sizeof tmp, "%s.tmp", s->cache_path);
            (void)remove(tmp);
            s->state = s->has_cached_file ? RFETCH_DONE : RFETCH_EMPTY;
            s->req_id[0] = '\0';
            W->completed_flag = true;
            return true;
        }
    }
    return false;
}

void mcode_ui_worker_image_invalidate(mcode_app *app, const mcode_remote_ws_ref *ws,
                                      const char *raw_path, const char *git_ref) {
    mcode_worker_image_loader *W = app ? app->image_cache.worker_loader : NULL;
    char parsed[MCODE_PATH_MAX] = "", key[MCODE_PATH_MAX + 128];
    if (!W || !ws || !raw_path || !mcode_image_parse_path_candidate(raw_path, parsed, sizeof parsed) ||
        !worker_image_key(ws, parsed, git_ref, key, sizeof key)) return;
    for (int i = 0; i < MCODE_REMOTE_SLOTS; ++i) {
        wimg_slot *s = &W->slots[i];
        if (s->state != RFETCH_EMPTY && strcmp(s->key, key) == 0) {
            if (s->state == RFETCH_FETCHING) {
                char tmp[MCODE_PATH_MAX + 16];
                snprintf(tmp, sizeof tmp, "%s.tmp", s->cache_path);
                (void)remove(tmp);
            }
            s->req_id[0] = '\0';
            s->has_remote_stat = false;
            s->state_mono = 0.0;
            if (git_ref && git_ref[0]) { s->has_cached_file = false; s->state = RFETCH_EMPTY; }
            else s->state = s->has_cached_file ? RFETCH_DONE : RFETCH_EMPTY;
            break;
        }
    }
}

void mcode_ui_worker_image_retry_failed(mcode_app *app, const char *worker_id) {
    mcode_worker_image_loader *W = app ? app->image_cache.worker_loader : NULL;
    if (!W) return;
    for (int i = 0; i < MCODE_REMOTE_SLOTS; ++i) {
        if (W->slots[i].state == RFETCH_FAILED &&
            (!worker_id || !worker_id[0] || strcmp(W->slots[i].ws.worker_id, worker_id) == 0)) {
            W->slots[i].state_mono = 0.0;
        }
    }
}

bool mcode_ui_worker_image_lookup_cache(const mcode_app *app, const char *cache_path,
                                        mcode_remote_ws_ref *out_ws,
                                        char *out_remote_path, size_t out_cap) {
    const mcode_worker_image_loader *W = app ? app->image_cache.worker_loader : NULL;
    if (!W || !cache_path || !cache_path[0]) return false;
    for (int i = 0; i < MCODE_REMOTE_SLOTS; ++i) {
        const wimg_slot *s = &W->slots[i];
        if (s->state != RFETCH_EMPTY && strcmp(s->cache_path, cache_path) == 0) {
            if (out_ws) *out_ws = s->ws;
            if (out_remote_path && out_cap > 0) snprintf(out_remote_path, out_cap, "%s", s->remote_path);
            return true;
        }
    }
    return false;
}

bool mcode_ui_images_poll(mcode_app *app, bool *out_loading) {
    if (out_loading) *out_loading = false;
    if (!app) return false;
    bool updated = false, loading = false;
    if (app->image_cache.remote_loader) {
        mcode_remote_image_loader *L = app->image_cache.remote_loader;
        mcode_mutex_lock(&L->mu);
        if (L->completed_flag) { updated = true; L->completed_flag = false; }
        if (L->active_workers > 0) loading = true;
        mcode_mutex_unlock(&L->mu);
    }
    if (app->image_cache.worker_loader) {
        mcode_worker_image_loader *W = app->image_cache.worker_loader;
        double now = mcode_now_mono();
        for (int i = 0; i < MCODE_REMOTE_SLOTS; ++i) {
            wimg_slot *s = &W->slots[i];
            if (s->state != RFETCH_FETCHING) continue;
            if (!worker_image_ready(app, s->ws.worker_id) || now - s->state_mono > 20.0) {
                char tmp[MCODE_PATH_MAX + 16];
                snprintf(tmp, sizeof tmp, "%s.tmp", s->cache_path);
                (void)remove(tmp);
                s->state = s->has_cached_file ? RFETCH_DONE
                    : (!worker_image_ready(app, s->ws.worker_id) ? RFETCH_EMPTY : RFETCH_FAILED);
                s->req_id[0] = '\0';
                s->state_mono = now;
                updated = true;
            } else {
                loading = true;
            }
        }
        if (W->completed_flag) { updated = true; W->completed_flag = false; }
    }
    if (out_loading) *out_loading = loading;
    return updated;
}

void mcode_ui_images_shutdown(mcode_app *app) {
    if (!app) return;
    if (app->image_cache.remote_loader) {
        mcode_remote_image_loader *L = app->image_cache.remote_loader;
        app->image_cache.remote_loader = NULL;
        mcode_mutex_lock(&L->mu);
        L->shutting_down = true;
        mcode_mutex_unlock(&L->mu);
        rloader_release(L);
    }
    if (app->image_cache.worker_loader) {
        mcode_worker_image_loader *W = app->image_cache.worker_loader;
        for (int i = 0; i < MCODE_REMOTE_SLOTS; ++i) {
            if (W->slots[i].state == RFETCH_FETCHING && W->slots[i].cache_path[0]) {
                char tmp[MCODE_PATH_MAX + 16];
                snprintf(tmp, sizeof tmp, "%s.tmp", W->slots[i].cache_path);
                (void)remove(tmp);
            }
        }
        free(W);
        app->image_cache.worker_loader = NULL;
    }
    free(app->image_cache.entries);
    app->image_cache.entries = NULL;
    app->image_cache.entry_cap = 0;
    free(app->image_cache.retired_tex);
    app->image_cache.retired_tex = NULL;
    app->image_cache.retired_count = 0;
    app->image_cache.retired_cap = 0;
}

void mcode_ui_draw_image_loading_card(cui_ctx *ui, const char *caption, float max_w) {
    if (!ui) return;
    float w = max_w > 0.0f && max_w < 300.0f ? max_w : 300.0f;
    cui_row(ui, .width = CUI_PX(w), .pad_x = 12, .pad_y = 9, .gap = 8, .radius = 10,
            .border = 1.0f, .border_color = CUI_COLOR_BORDER,
            .bg = CUI_COLOR_SURFACE_MUTED, .align = CUI_ALIGN_CENTER, .clip = true) {
        cui_spinner(ui, 13);
        cui_text(ui, (caption && caption[0]) ? caption : "Loading image...",
                 .size = 12.0f, .color = CUI_COLOR_TEXT_SECONDARY,
                 .width = CUI_FILL, .nowrap = true);
    }
}

const mcode_image_cache_entry *mcode_ui_image_get(mcode_app *app, cui_ctx *ui,
                                                  const char *abs_path) {
    if (!app || !ui || !abs_path || !abs_path[0]) return NULL;

    mcode_ui_images_begin_frame(app, ui);

    mcode_image_cache *cache = &app->image_cache;
    if (!cache->entries) {
        cache->entries = calloc(MCODE_IMAGE_CACHE_MAX, sizeof *cache->entries);
        if (!cache->entries) return NULL;
        cache->entry_cap = MCODE_IMAGE_CACHE_MAX;
    }

    uint64_t frame = cui_frame_count(ui);
    double now = mcode_now_mono();

    int found = -1;
    int empty = -1;
    int lru = -1;
    uint64_t lru_frame = UINT64_MAX;

    for (int i = 0; i < cache->entry_cap; ++i) {
        mcode_image_cache_entry *e = &cache->entries[i];
        if (!e->occupied) {
            if (empty < 0) empty = i;
            continue;
        }
        if (strcmp(e->path, abs_path) == 0) {
            found = i;
            break;
        }
        if (e->last_used_frame != frame && e->last_used_frame < lru_frame) {
            lru_frame = e->last_used_frame;
            lru = i;
        }
    }

    if (found >= 0) {
        mcode_image_cache_entry *e = &cache->entries[found];
        bool same_frame = (e->last_used_frame == frame);
        e->last_used_frame = frame;
        if (!same_frame && now - e->checked_mono >= MCODE_IMAGE_STAT_INTERVAL_SEC) {
            int64_t fsz = 0, msec = 0, mnsec = 0;
            if (!stat_image_file(abs_path, &fsz, &msec, &mnsec)) {
                if (e->tex) {
                    cache_retire_texture(cache, ui, e->tex);
                    e->tex = 0;
                }
                e->width = 0;
                e->height = 0;
                e->file_size = 0;
                e->mtime_sec = 0;
                e->mtime_nsec = 0;
                e->failed = true;
                e->checked_mono = now;
            } else if (fsz != e->file_size || msec != e->mtime_sec || mnsec != e->mtime_nsec) {
                cache_entry_load(cache, e, ui, abs_path, fsz, msec, mnsec, now);
            } else {
                e->checked_mono = now;
            }
        }
        return (!e->failed && e->tex != 0 && e->width > 0 && e->height > 0) ? e : NULL;
    }

    int slot = empty;
    if (slot < 0) slot = lru;
    if (slot < 0) {
        /* Every slot is already referenced in this frame; grow before recycling. */
        if (cache->entry_cap < 512) {
            int ncap = cache->entry_cap * 2;
            if (ncap > 512) ncap = 512;
            mcode_image_cache_entry *grown = realloc(cache->entries, (size_t)ncap * sizeof *grown);
            if (grown) {
                memset(grown + cache->entry_cap, 0,
                       (size_t)(ncap - cache->entry_cap) * sizeof *grown);
                slot = cache->entry_cap;
                cache->entries = grown;
                cache->entry_cap = ncap;
            }
        }
        if (slot < 0) slot = 0;
    }

    mcode_image_cache_entry *e = &cache->entries[slot];
    if (e->occupied && e->tex) {
        cache_retire_texture(cache, ui, e->tex);
    }
    memset(e, 0, sizeof *e);
    e->occupied = true;
    e->last_used_frame = frame;
    snprintf(e->path, sizeof e->path, "%s", abs_path);

    int64_t fsz = 0, msec = 0, mnsec = 0;
    if (!stat_image_file(abs_path, &fsz, &msec, &mnsec)) {
        e->failed = true;
        e->checked_mono = now;
        return NULL;
    }

    cache_entry_load(cache, e, ui, abs_path, fsz, msec, mnsec, now);
    return (!e->failed && e->tex != 0 && e->width > 0 && e->height > 0) ? e : NULL;
}

const char *mcode_image_display_label(const char *abs_path, const char *caption) {
    if (caption && caption[0]) return caption;
    if (abs_path && abs_path[0]) {
        if (strstr(abs_path, "/pasted_images/paste_") != NULL ||
            strstr(abs_path, "\\pasted_images\\paste_") != NULL) {
            return "Pasted image";
        }
        const char *base = path_basename(abs_path);
        if (base && base[0]) return base;
    }
    return "Image";
}

static void open_lightbox_common(mcode_app *app, const char *display_path, const char *title) {
    const char *lbl = mcode_image_display_label(display_path, title);
    if (!lbl || !lbl[0]) lbl = "Image Preview";
    if (strlen(lbl) > 72) snprintf(app->image_lightbox_title, sizeof app->image_lightbox_title, "%.69s...", lbl);
    else snprintf(app->image_lightbox_title, sizeof app->image_lightbox_title, "%s", lbl);
    memset(&app->image_lightbox_view, 0, sizeof app->image_lightbox_view);
    app->image_lightbox_snap_frames = 2;
    app->image_lightbox_open = true;
}

void mcode_ui_open_image_lightbox(mcode_app *app, const char *abs_path, const char *title) {
    if (!app || !abs_path || !abs_path[0]) return;
    memset(&app->image_lightbox_remote, 0, sizeof app->image_lightbox_remote);
    app->image_lightbox_remote_path[0] = '\0';
    snprintf(app->image_lightbox_path, sizeof app->image_lightbox_path, "%s", abs_path);
    open_lightbox_common(app, abs_path, title);
}

void mcode_ui_open_remote_image_lightbox(mcode_app *app, const mcode_remote_ws_ref *ws,
                                         const char *remote_path, const char *title) {
    if (!app || !ws || !ws->worker_id[0] || !remote_path || !remote_path[0]) return;
    app->image_lightbox_path[0] = '\0';
    app->image_lightbox_remote = *ws;
    snprintf(app->image_lightbox_remote_path, sizeof app->image_lightbox_remote_path, "%s", remote_path);
    open_lightbox_common(app, remote_path, title);
}

bool mcode_ui_draw_image_preview_card_ex(mcode_app *app, cui_ctx *ui, const char *id,
                                         const char *abs_path, const char *caption,
                                         float max_w, float max_h, bool compact,
                                         bool *out_removed) {
    if (out_removed) *out_removed = false;
    const mcode_image_cache_entry *img = mcode_ui_image_get(app, ui, abs_path);
    if (!img) return false;

    if (max_w < 32.0f) max_w = 32.0f;
    if (max_h < 32.0f) max_h = 32.0f;

    float iw = (float)img->width;
    float ih = (float)img->height;
    float scale = 1.0f;
    if (iw > max_w) scale = max_w / iw;
    if (ih * scale > max_h) scale = max_h / ih;
    float disp_w = floorf(iw * scale);
    float disp_h = floorf(ih * scale);
    if (disp_w < 1.0f) disp_w = 1.0f;
    if (disp_h < 1.0f) disp_h = 1.0f;

    const char *label = mcode_image_display_label(abs_path, caption);

    bool dark = (cui_get_theme_mode(ui) == CUI_THEME_DARK);
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    cui_color surface = cui_color_of(ui, CUI_COLOR_SURFACE);

    const char *card_id_str = id ? id : "img-preview";
    cui_id cid = cui_make_id(ui, card_id_str);
    cui_rect r = cui_get_rect(ui, cid);
    cui_vec2 mp = cui_mouse_pos(ui);
    bool hovered = r.w > 0.0f && mp.x >= r.x && mp.x <= r.x + r.w &&
                   mp.y >= r.y && mp.y <= r.y + r.h;

    cui_color card_bg = dark
        ? cui_mix(surface, fg, hovered ? 0.06f : 0.035f)
        : cui_mix(surface, fg, hovered ? 0.04f : 0.02f);
    cui_color card_bdr = hovered
        ? cui_color_of(ui, CUI_COLOR_BORDER_STRONG)
        : cui_color_of(ui, CUI_COLOR_BORDER);

    float pad = compact ? 5.0f : 6.0f;
    float footer_w = disp_w;
    if (compact) {
        if (footer_w < 84.0f) footer_w = 84.0f;
        if (footer_w > max_w) footer_w = max_w;
    } else {
        if (footer_w < 180.0f) footer_w = 180.0f;
        if (footer_w > max_w) footer_w = max_w;
    }

    bool clicked = false;
    bool removed = false;

    if (out_removed) {
        cui_box_begin(ui, &(cui_box){
            .dir = CUI_STACK,
            .align = CUI_ALIGN_END,
            .justify = CUI_JUSTIFY_START,
        });
    }

    clicked = cui_card_begin(ui, &(cui_card_opts){
        .id = card_id_str,
        .dir = CUI_COLUMN,
        .align = CUI_ALIGN_CENTER,
        .width = CUI_PX(footer_w + 2.0f * pad),
        .pad = pad,
        .gap = compact ? 4.0f : 6.0f,
        .hoverable = true,
        .border = 1.0f,
        .border_color = card_bdr,
        .radius = compact ? 8.0f : 10.0f,
        .bg = card_bg,
    });

    cui_image(ui, img->tex,
              .width = CUI_PX(disp_w),
              .height = CUI_PX(disp_h),
              .radius = compact ? 5.0f : 7.0f);

    cui_row(ui, .width = CUI_PX(footer_w), .pad_x = 2.0f, .gap = 6.0f,
            .align = CUI_ALIGN_CENTER, .clip = true) {
        cui_text(ui, label,
                 .font = compact ? CUI_FONT_BODY : CUI_FONT_MEDIUM,
                 .size = compact ? 11.0f : 12.0f,
                 .color = CUI_COLOR_TEXT_SECONDARY,
                 .width = CUI_FILL,
                 .nowrap = true);
        if (!compact) {
            char dims[32];
            snprintf(dims, sizeof dims, "%d×%d", img->width, img->height);
            cui_text(ui, dims,
                     .font = CUI_FONT_MONO,
                     .size = 11.0f,
                     .color = CUI_COLOR_TEXT_MUTED,
                     .tabular = true,
                     .nowrap = true);
            cui_icon(ui, CUI_ICON_MAXIMIZE_2, 12.0f,
                     hovered ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_MUTED);
        }
    }

    cui_card_end(ui);

    bool rclick = cui_last_hovered(ui) && cui_mouse_clicked(ui, CUI_MOUSE_RIGHT) &&
                  !mcode_ui_any_modal_open(app);
    if (!app->file_ctx_open) {
        char tip[320];
        snprintf(tip, sizeof tip, "Click to inspect · %s (%d×%d)",
                 label, img->width, img->height);
        cui_tooltip(ui, tip);
    }
    if (rclick) {
        mcode_remote_ws_ref rws;
        char rpath[MCODE_PATH_MAX] = "";
        if (mcode_ui_worker_image_lookup_cache(app, abs_path, &rws, rpath, sizeof rpath)) {
            (void)mcode_ui_open_remote_image_context_menu(app, ui, &rws, rpath, abs_path, label);
        } else {
            (void)mcode_ui_open_chat_file_context_menu(app, ui, abs_path, NULL, 0, true, label);
        }
    }

    if (out_removed) {
        cui_push_id(ui, card_id_str);
        cui_id rm_id = cui_make_id(ui, "rm");
        cui_rect rm_r = cui_get_rect(ui, rm_id);
        bool rm_hov = rm_r.w > 0.0f && mp.x >= rm_r.x && mp.x <= rm_r.x + rm_r.w &&
                      mp.y >= rm_r.y && mp.y <= rm_r.y + rm_r.h;
        cui_color rm_bg = dark
            ? cui_alpha(cui_color_of(ui, CUI_COLOR_BACKGROUND), rm_hov ? 0.96f : 0.86f)
            : cui_alpha(surface, rm_hov ? 0.98f : 0.92f);
        cui_color rm_bdr = rm_hov
            ? cui_color_of(ui, CUI_COLOR_DANGER)
            : cui_color_of(ui, CUI_COLOR_BORDER_STRONG);
        cui_color rm_fg = rm_hov ? cui_color_of(ui, CUI_COLOR_DANGER) : fg;
        cui_box(ui, .pad_top = 4.0f, .pad_right = 4.0f) {
            removed = cui_card_begin(ui, &(cui_card_opts){
                .id = "rm",
                .dir = CUI_ROW,
                .align = CUI_ALIGN_CENTER,
                .width = CUI_PX(20.0f),
                .height = CUI_PX(20.0f),
                .pad_x = 1.0f,
                .pad_y = 1.0f,
                .hoverable = true,
                .border = 1.0f,
                .border_color = rm_bdr,
                .radius = 10.0f,
                .bg = rm_bg,
            });
            cui_box(ui, .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_FILL,
                    .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                cui_icon(ui, CUI_ICON_X, 11.0f, rm_fg);
            }
            cui_card_end(ui);
            cui_tooltip(ui, "Remove image");
        }
        cui_pop_id(ui);
        cui_box_end(ui);
    }

    if (removed && !app->file_ctx_open && !app->file_ctx_swallow_left) {
        if (out_removed) *out_removed = true;
    } else if (clicked && !app->file_ctx_open && !app->file_ctx_swallow_left) {
        mcode_ui_open_image_lightbox(app, abs_path, label);
    }
    return true;
}

bool mcode_ui_draw_image_preview_card(mcode_app *app, cui_ctx *ui, const char *id,
                                      const char *abs_path, const char *caption,
                                      float max_w, float max_h, bool compact) {
    return mcode_ui_draw_image_preview_card_ex(app, ui, id, abs_path, caption,
                                               max_w, max_h, compact, NULL);
}
