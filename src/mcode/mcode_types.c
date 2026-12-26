#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_types.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __APPLE__
#include <mach/mach_time.h>
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>
#else
#include <unistd.h>
#endif

void mcode_str_init(mcode_str *s) {
    if (!s) return;
    s->data = NULL;
    s->len = 0;
    s->cap = 0;
}

void mcode_str_free(mcode_str *s) {
    if (!s) return;
    free(s->data);
    s->data = NULL;
    s->len = 0;
    s->cap = 0;
}

void mcode_str_clear(mcode_str *s) {
    if (!s) return;
    s->len = 0;
    if (s->data) s->data[0] = '\0';
}

bool mcode_str_append(mcode_str *s, const char *data, size_t n) {
    if (!s) return false;
    if (!data || n == 0) return true;
    size_t needed = s->len + n + 1;
    if (needed > s->cap) {
        size_t new_cap = s->cap ? s->cap : 128;
        while (new_cap < needed) new_cap *= 2;
        char *buf = realloc(s->data, new_cap);
        if (!buf) return false;
        s->data = buf;
        s->cap = new_cap;
    }
    memcpy(s->data + s->len, data, n);
    s->len += n;
    s->data[s->len] = '\0';
    return true;
}

bool mcode_str_append_cstr(mcode_str *s, const char *cstr) {
    if (!cstr) return true;
    return mcode_str_append(s, cstr, strlen(cstr));
}

bool mcode_str_set(mcode_str *s, const char *cstr) {
    mcode_str_clear(s);
    return mcode_str_append_cstr(s, cstr);
}

char *mcode_str_reserve(mcode_str *s, size_t min_cap) {
    if (!s || min_cap == 0) return NULL;
    if (s->cap < min_cap) {
        size_t new_cap = s->cap ? s->cap : 128;
        while (new_cap < min_cap) {
            if (new_cap > ((size_t)-1) / 2) {
                new_cap = min_cap;
                break;
            }
            new_cap *= 2;
        }
        char *buf = realloc(s->data, new_cap);
        if (!buf) return NULL;
        if (!s->data) {
            buf[0] = '\0';
            s->len = 0;
        }
        s->data = buf;
        s->cap = new_cap;
    }
    return s->data;
}

void mcode_str_sync_len(mcode_str *s) {
    if (!s) return;
    s->len = s->data ? strlen(s->data) : 0;
}

const char *mcode_str_cstr(const mcode_str *s) {
    return (s && s->data) ? s->data : "";
}

void mcode_image_list_init(mcode_image_list *list) {
    if (!list) return;
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

void mcode_image_list_clear(mcode_image_list *list) {
    if (!list) return;
    for (int i = 0; i < list->count; ++i) {
        free(list->items[i]);
    }
    list->count = 0;
}

void mcode_image_list_free(mcode_image_list *list) {
    if (!list) return;
    mcode_image_list_clear(list);
    free(list->items);
    list->items = NULL;
    list->cap = 0;
}

bool mcode_image_list_add(mcode_image_list *list, const char *path) {
    if (!list || !path || !path[0]) return false;
    char norm[MCODE_PATH_MAX];
    mcode_normalize_path(norm, sizeof norm, path);
    if (!norm[0]) return false;
    for (int i = 0; i < list->count; ++i) {
        if (list->items[i] && strcmp(list->items[i], norm) == 0) {
            return true;
        }
    }
    if (list->count >= MCODE_MAX_PROMPT_IMAGES) return false;
    if (list->count >= list->cap) {
        int ncap = list->cap ? list->cap * 2 : 4;
        if (ncap > MCODE_MAX_PROMPT_IMAGES) ncap = MCODE_MAX_PROMPT_IMAGES;
        char **grown = realloc(list->items, (size_t)ncap * sizeof *grown);
        if (!grown) return false;
        list->items = grown;
        list->cap = ncap;
    }
    size_t len = strlen(norm);
    char *copy = malloc(len + 1);
    if (!copy) return false;
    memcpy(copy, norm, len + 1);
    list->items[list->count++] = copy;
    return true;
}

bool mcode_image_list_remove(mcode_image_list *list, int index) {
    if (!list || index < 0 || index >= list->count) return false;
    free(list->items[index]);
    if (index + 1 < list->count) {
        memmove(&list->items[index], &list->items[index + 1],
                (size_t)(list->count - index - 1) * sizeof list->items[0]);
    }
    list->count--;
    return true;
}

bool mcode_image_list_append_from(mcode_image_list *dst, const char *const *paths, int count) {
    if (!dst) return false;
    if (!paths || count <= 0) return true;
    bool all_ok = true;
    for (int i = 0; i < count; ++i) {
        if (paths[i] && paths[i][0]) {
            if (!mcode_image_list_add(dst, paths[i])) all_ok = false;
        }
    }
    return all_ok;
}

bool mcode_image_list_copy(mcode_image_list *dst, const mcode_image_list *src) {
    if (!dst) return false;
    if (dst == src) return true;
    mcode_image_list_clear(dst);
    if (!src || src->count <= 0) return true;
    return mcode_image_list_append_from(dst, (const char *const *)src->items, src->count);
}

double mcode_now_mono(void) {
#ifdef __APPLE__
    static mach_timebase_info_data_t tb = { 0, 0 };
    if (tb.denom == 0) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    return (double)t * ((double)tb.numer / (double)tb.denom) * 1e-9;
#elif defined(_WIN32)
    return (double)clock() / (double)CLOCKS_PER_SEC;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#endif
}

int64_t mcode_now_epoch(void) {
    return (int64_t)time(NULL);
}

void mcode_gen_id(char *out, size_t cap, const char *prefix) {
    if (!out || cap == 0) return;
#ifdef _WIN32
    static volatile LONG counter = 0;
    uint32_t seq = (uint32_t)InterlockedIncrement(&counter);
    uint64_t pid = (uint64_t)_getpid();
#else
    static uint32_t counter = 0;
    uint32_t seq = __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED);
    uint64_t pid = (uint64_t)getpid();
#endif
    uint64_t mix = ((uint64_t)time(NULL) << 20) ^ ((uint64_t)clock() << 8) ^
                   (pid << 16) ^ (uint64_t)seq;
    mix ^= mix >> 33;
    mix *= 0xff51afd7ed558ccdULL;
    mix ^= mix >> 33;
    if (prefix && prefix[0]) {
        snprintf(out, cap, "%s_%08llx", prefix, (unsigned long long)(mix & 0xffffffffULL));
    } else {
        snprintf(out, cap, "%08llx", (unsigned long long)(mix & 0xffffffffULL));
    }
}

static size_t utf8_valid_seq_len(const unsigned char *s, size_t rem) {
    if (rem == 0) return 0;
    unsigned char c0 = s[0];
    if (c0 < 0x80u) return 1;
    if (c0 >= 0xC2u && c0 <= 0xDFu) {
        return (rem >= 2 && (s[1] & 0xC0u) == 0x80u) ? 2 : 0;
    }
    if (c0 == 0xE0u) {
        return (rem >= 3 && s[1] >= 0xA0u && s[1] <= 0xBFu && (s[2] & 0xC0u) == 0x80u) ? 3 : 0;
    }
    if ((c0 >= 0xE1u && c0 <= 0xECu) || (c0 >= 0xEEu && c0 <= 0xEFu)) {
        return (rem >= 3 && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u) ? 3 : 0;
    }
    if (c0 == 0xEDu) {
        return (rem >= 3 && s[1] >= 0x80u && s[1] <= 0x9Fu && (s[2] & 0xC0u) == 0x80u) ? 3 : 0;
    }
    if (c0 == 0xF0u) {
        return (rem >= 4 && s[1] >= 0x90u && s[1] <= 0xBFu &&
                (s[2] & 0xC0u) == 0x80u && (s[3] & 0xC0u) == 0x80u) ? 4 : 0;
    }
    if (c0 >= 0xF1u && c0 <= 0xF3u) {
        return (rem >= 4 && (s[1] & 0xC0u) == 0x80u &&
                (s[2] & 0xC0u) == 0x80u && (s[3] & 0xC0u) == 0x80u) ? 4 : 0;
    }
    if (c0 == 0xF4u) {
        return (rem >= 4 && s[1] >= 0x80u && s[1] <= 0x8Fu &&
                (s[2] & 0xC0u) == 0x80u && (s[3] & 0xC0u) == 0x80u) ? 4 : 0;
    }
    return 0;
}

bool mcode_utf8_is_valid(const char *s, size_t len) {
    if (!s) return len == 0;
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0;
    while (i < len) {
        if (p[i] < 0x80u) {
            ++i;
            continue;
        }
        size_t n = utf8_valid_seq_len(p + i, len - i);
        if (n == 0) return false;
        i += n;
    }
    return true;
}

size_t mcode_utf8_truncate_len(const char *s, size_t max_bytes) {
    if (!s || max_bytes == 0) return 0;
    size_t start = max_bytes - 1;
    while (start > 0 && (max_bytes - start) < 4 && (((unsigned char)s[start] & 0xC0u) == 0x80u)) {
        --start;
    }
    unsigned char lead = (unsigned char)s[start];
    size_t need = 1;
    if (lead >= 0xC2u && lead <= 0xDFu) need = 2;
    else if (lead >= 0xE0u && lead <= 0xEFu) need = 3;
    else if (lead >= 0xF0u && lead <= 0xF4u) need = 4;
    if (need > max_bytes - start) return start;
    return max_bytes;
}

bool mcode_utf8_sanitize(mcode_str *out, const char *s, size_t len) {
    if (!out) return false;
    mcode_str_clear(out);
    if (!s || len == 0) return true;
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0;
    size_t run_start = 0;
    while (i < len) {
        if (p[i] < 0x80u) {
            ++i;
            continue;
        }
        size_t n = utf8_valid_seq_len(p + i, len - i);
        if (n > 0) {
            i += n;
            continue;
        }
        if (i > run_start && !mcode_str_append(out, s + run_start, i - run_start)) return false;
        if (!mcode_str_append(out, "\xEF\xBF\xBD", 3)) return false;
        ++i;
        run_start = i;
    }
    if (len > run_start && !mcode_str_append(out, s + run_start, len - run_start)) return false;
    return true;
}

void mcode_utf8_copy(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src || !src[0]) {
        dst[0] = '\0';
        return;
    }
    size_t max_w = cap - 1;
    size_t w = 0;
    const unsigned char *p = (const unsigned char *)src;
    while (*p && w < max_w) {
        if (*p < 0x80u) {
            dst[w++] = (char)*p++;
            continue;
        }
        size_t rem = 0;
        while (rem < 4 && p[rem] != '\0') ++rem;
        size_t n = utf8_valid_seq_len(p, rem);
        if (n > 0) {
            if (w + n > max_w) break;
            memcpy(dst + w, p, n);
            w += n;
            p += n;
        } else {
            if (w + 3 > max_w) break;
            dst[w++] = (char)0xEF;
            dst[w++] = (char)0xBF;
            dst[w++] = (char)0xBD;
            ++p;
        }
    }
    dst[w] = '\0';
}

void mcode_normalize_path(char *out, size_t cap, const char *path) {
    if (!out || cap == 0) return;
    if (!path || !path[0]) {
        out[0] = '\0';
        return;
    }
    if (out != path) {
        snprintf(out, cap, "%s", path);
    } else {
        out[cap - 1] = '\0';
    }
    size_t len = strlen(out);
    while (len > 1 && (out[len - 1] == '/' || out[len - 1] == '\\')) {
        if (len == 3 && isalpha((unsigned char)out[0]) && out[1] == ':') break;
        out[--len] = '\0';
    }
}

const char *mcode_home_dir(void) {
    const char *home = getenv("HOME");
    if (home && home[0]) return home;
#ifdef _WIN32
    home = getenv("USERPROFILE");
    if (home && home[0]) return home;
#endif
    return NULL;
}

mcode_turn *mcode_thread_add_turn(mcode_thread *thread, const char *prompt) {
    if (!thread) return NULL;
    if (thread->turn_count >= thread->turn_cap) {
        int new_cap = thread->turn_cap ? thread->turn_cap * 2 : 8;
        mcode_turn *grown = realloc(thread->turns, (size_t)new_cap * sizeof *grown);
        if (!grown) return NULL;
        thread->turns = grown;
        thread->turn_cap = new_cap;
    }
    mcode_turn *t = &thread->turns[thread->turn_count++];
    memset(t, 0, sizeof *t);
    mcode_str_init(&t->prompt);
    mcode_image_list_init(&t->prompt_images);
    mcode_str_set(&t->prompt, prompt ? prompt : "");
    t->created_at = mcode_now_epoch();
    thread->turns_loaded = true;
    thread->turns_dirty = true;
    return t;
}

mcode_block *mcode_turn_add_block(mcode_turn *turn, mcode_block_kind kind) {
    if (!turn) return NULL;
    if (turn->block_count >= turn->block_cap) {
        int new_cap = turn->block_cap ? turn->block_cap * 2 : 8;
        mcode_block *grown = realloc(turn->blocks, (size_t)new_cap * sizeof *grown);
        if (!grown) return NULL;
        turn->blocks = grown;
        turn->block_cap = new_cap;
    }
    mcode_block *b = &turn->blocks[turn->block_count++];
    memset(b, 0, sizeof *b);
    b->kind = kind;
    mcode_str_init(&b->text);
    mcode_str_init(&b->input);
    mcode_str_init(&b->output);
    mcode_image_list_init(&b->images);
    b->started_mono = mcode_now_mono();
    return b;
}

mcode_block *mcode_turn_find_tool(mcode_turn *turn, const char *tool_id) {
    if (!turn || !tool_id || !tool_id[0]) return NULL;
    for (int i = turn->block_count - 1; i >= 0; --i) {
        mcode_block *b = &turn->blocks[i];
        if (b->kind == MCODE_BLOCK_TOOL && strcmp(b->tool_id, tool_id) == 0) {
            return b;
        }
    }
    return NULL;
}

void mcode_turn_finish_reasoning(mcode_turn *turn) {
    if (!turn) return;
    double now = mcode_now_mono();
    for (int i = turn->block_count - 1; i >= 0; --i) {
        mcode_block *b = &turn->blocks[i];
        if (b->kind == MCODE_BLOCK_REASONING && b->thinking) {
            b->thinking = false;
            if (b->started_mono > 0.0) {
                b->duration_sec = (float)(now - b->started_mono);
            }
        }
    }
}

void mcode_turn_free(mcode_turn *turn) {
    if (!turn) return;
    mcode_str_free(&turn->prompt);
    mcode_image_list_free(&turn->prompt_images);
    for (int i = 0; i < turn->block_count; ++i) {
        mcode_str_free(&turn->blocks[i].text);
        mcode_str_free(&turn->blocks[i].input);
        mcode_str_free(&turn->blocks[i].output);
        mcode_image_list_free(&turn->blocks[i].images);
    }
    free(turn->blocks);
    turn->blocks = NULL;
    turn->block_count = 0;
    turn->block_cap = 0;
    free(turn->plan_steps);
    turn->plan_steps = NULL;
    turn->plan_step_count = 0;
    turn->plan_title[0] = '\0';
}

static void mcode_thread_free_runtime(mcode_thread *thread) {
    if (!thread) return;
    free(thread->diff_files);
    thread->diff_files = NULL;
    thread->diff_file_count = 0;
    mcode_str_free(&thread->pending_steer);
    mcode_image_list_free(&thread->pending_steer_images);
    mcode_str_free(&thread->composer_draft);
    mcode_image_list_free(&thread->composer_images);
    thread->steer_pending = false;
    thread->stop_requested = false;
}

void mcode_thread_free(mcode_thread *thread) {
    if (!thread) return;
    for (int i = 0; i < thread->turn_count; ++i) {
        mcode_turn_free(&thread->turns[i]);
    }
    free(thread->turns);
    thread->turns = NULL;
    thread->turn_count = 0;
    thread->turn_cap = 0;
    mcode_thread_queue_clear(thread);
    mcode_thread_free_runtime(thread);
}

bool mcode_thread_set_composer_draft(mcode_thread *thread, const char *text) {
    if (!thread) return false;
    mcode_str_clear(&thread->composer_draft);
    if (!text || !text[0]) return true;
    size_t len = strlen(text);
    size_t max_bytes = (size_t)MCODE_COMPOSER_MAX - 1;
    if (len > max_bytes) len = mcode_utf8_truncate_len(text, max_bytes);
    return mcode_str_append(&thread->composer_draft, text, len);
}

static bool queue_ensure_cap(mcode_thread *thread) {
    if (!thread) return false;
    if (thread->queued_count < thread->queued_cap) return true;
    int new_cap = thread->queued_cap ? thread->queued_cap * 2 : 4;
    mcode_queued_msg *grown = realloc(thread->queued_msgs, (size_t)new_cap * sizeof *grown);
    if (!grown) return false;
    thread->queued_msgs = grown;
    thread->queued_cap = new_cap;
    return true;
}

mcode_queued_msg *mcode_thread_queue_push_ex(mcode_thread *thread, const char *text,
                                             const char *const *images, int image_count) {
    bool has_text = (text && text[0]);
    bool has_imgs = (images && image_count > 0);
    if (!thread || (!has_text && !has_imgs)) return NULL;
    if (!queue_ensure_cap(thread)) return NULL;
    mcode_queued_msg *m = &thread->queued_msgs[thread->queued_count++];
    memset(m, 0, sizeof *m);
    mcode_gen_id(m->id, sizeof m->id, "qmsg");
    mcode_str_init(&m->text);
    mcode_image_list_init(&m->images);
    if (!mcode_str_set(&m->text, text ? text : "")) {
        mcode_str_free(&m->text);
        thread->queued_count--;
        return NULL;
    }
    if (has_imgs) {
        (void)mcode_image_list_append_from(&m->images, images, image_count);
    }
    m->created_at = mcode_now_epoch();
    return m;
}

mcode_queued_msg *mcode_thread_queue_push_front_ex(mcode_thread *thread, const char *text,
                                                   const char *const *images, int image_count) {
    bool has_text = (text && text[0]);
    bool has_imgs = (images && image_count > 0);
    if (!thread || (!has_text && !has_imgs)) return NULL;
    if (!queue_ensure_cap(thread)) return NULL;
    if (thread->queued_count > 0) {
        memmove(&thread->queued_msgs[1], &thread->queued_msgs[0],
                (size_t)thread->queued_count * sizeof thread->queued_msgs[0]);
    }
    thread->queued_count++;
    mcode_queued_msg *m = &thread->queued_msgs[0];
    memset(m, 0, sizeof *m);
    mcode_gen_id(m->id, sizeof m->id, "qmsg");
    mcode_str_init(&m->text);
    mcode_image_list_init(&m->images);
    if (!mcode_str_set(&m->text, text ? text : "")) {
        mcode_str_free(&m->text);
        if (thread->queued_count > 1) {
            memmove(&thread->queued_msgs[0], &thread->queued_msgs[1],
                    (size_t)(thread->queued_count - 1) * sizeof thread->queued_msgs[0]);
        }
        thread->queued_count--;
        return NULL;
    }
    if (has_imgs) {
        (void)mcode_image_list_append_from(&m->images, images, image_count);
    }
    m->created_at = mcode_now_epoch();
    return m;
}

bool mcode_thread_queue_pop_front_ex(mcode_thread *thread, mcode_str *out_text,
                                     mcode_image_list *out_images) {
    if (!thread || thread->queued_count <= 0) return false;
    if (out_text) {
        mcode_str_set(out_text, mcode_str_cstr(&thread->queued_msgs[0].text));
    }
    if (out_images) {
        mcode_image_list_copy(out_images, &thread->queued_msgs[0].images);
    }
    mcode_str_free(&thread->queued_msgs[0].text);
    mcode_image_list_free(&thread->queued_msgs[0].images);
    if (thread->queued_count > 1) {
        memmove(&thread->queued_msgs[0], &thread->queued_msgs[1],
                (size_t)(thread->queued_count - 1) * sizeof thread->queued_msgs[0]);
    }
    thread->queued_count--;
    return true;
}

bool mcode_thread_queue_remove(mcode_thread *thread, int index) {
    if (!thread || index < 0 || index >= thread->queued_count) return false;
    mcode_str_free(&thread->queued_msgs[index].text);
    mcode_image_list_free(&thread->queued_msgs[index].images);
    if (index + 1 < thread->queued_count) {
        memmove(&thread->queued_msgs[index], &thread->queued_msgs[index + 1],
                (size_t)(thread->queued_count - index - 1) * sizeof thread->queued_msgs[0]);
    }
    thread->queued_count--;
    return true;
}

bool mcode_thread_queue_move(mcode_thread *thread, int from_idx, int to_idx) {
    if (!thread || from_idx < 0 || from_idx >= thread->queued_count ||
        to_idx < 0 || to_idx >= thread->queued_count) {
        return false;
    }
    if (from_idx == to_idx) return true;
    mcode_queued_msg tmp = thread->queued_msgs[from_idx];
    if (from_idx < to_idx) {
        memmove(&thread->queued_msgs[from_idx], &thread->queued_msgs[from_idx + 1],
                (size_t)(to_idx - from_idx) * sizeof thread->queued_msgs[0]);
    } else {
        memmove(&thread->queued_msgs[to_idx + 1], &thread->queued_msgs[to_idx],
                (size_t)(from_idx - to_idx) * sizeof thread->queued_msgs[0]);
    }
    thread->queued_msgs[to_idx] = tmp;
    return true;
}

void mcode_thread_queue_clear(mcode_thread *thread) {
    if (!thread) return;
    for (int i = 0; i < thread->queued_count; ++i) {
        mcode_str_free(&thread->queued_msgs[i].text);
        mcode_image_list_free(&thread->queued_msgs[i].images);
    }
    free(thread->queued_msgs);
    thread->queued_msgs = NULL;
    thread->queued_count = 0;
    thread->queued_cap = 0;
}

bool mcode_snippet_slash_cmd(const char *name, char *out, size_t cap) {
    if (!out || cap < 3) return false;
    out[0] = '\0';
    if (!name || !name[0]) return false;

    const char *p = name;
    while (*p && (isspace((unsigned char)*p) || *p == '/')) ++p;
    if (!*p) return false;

    size_t w = 0;
    out[w++] = '/';
    bool prev_dash = true;
    while (*p && w + 1 < cap) {
        unsigned char c = (unsigned char)*p++;
        if (isalnum(c) || c == '_') {
            out[w++] = (char)tolower(c);
            prev_dash = false;
        } else if (c == '-' || c == ' ' || c == '\t' || c == '.' || c == ':') {
            if (!prev_dash) {
                out[w++] = '-';
                prev_dash = true;
            }
        }
    }
    while (w > 1 && out[w - 1] == '-') --w;
    out[w] = '\0';
    return w >= 2;
}
